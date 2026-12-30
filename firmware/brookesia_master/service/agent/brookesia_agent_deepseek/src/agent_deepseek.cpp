/*
 * SPDX-FileCopyrightText: 2025-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "brookesia/agent_deepseek/agent_deepseek.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <expected>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "brookesia/lib_utils/function_guard.hpp"
#include "brookesia/lib_utils/plugin.hpp"
#include "brookesia/agent_manager/manager.hpp"
#include "brookesia/agent_deepseek/macro_configs.h"
#include "brookesia/agent_device_tools/tools.hpp"
#include "brookesia/service_helper/media/audio.hpp"
#include "brookesia/service_helper/media/display.hpp"
#include "brookesia/service_manager/service/manager.hpp"
#include "deepseek_client.hpp"
#include "miku_kws.hpp"
#include "miku_wake_cue.hpp"

namespace esp_brookesia::agent {
namespace {

constexpr const char *TAG = "DeepSeek";

// 12 seconds of 16 kHz mono 16-bit PCM.
constexpr size_t RECORD_MAX_BYTES = 12 * 16000 * 2;
/* The AFE output on this board is much quieter than the raw microphone:
 * a normal "Hi Miku" can peak around RMS 100-150 while the KWS still scores
 * it above 0.9, and a soft command can sit around RMS 60-100. The old
 * 300/200 VAD gate rejected those turns as "No speech" immediately after a
 * successful wake, and a 100/80 gate still refused soft commands. Keep the
 * onset below the quiet-speech range and leave hysteresis above the room
 * floor (~40-50) so the silence timer closes an utterance reliably. */
constexpr uint32_t SPEECH_RMS_THRESHOLD = 72;
constexpr uint32_t SILENCE_RMS_THRESHOLD = 55;
/* A natural pause after "Hi Miku" is often 1 s or more. 800 ms closed the
 * first utterance before the command arrived, so the ASR only saw the wake
 * word and the command was spoken while the board was busy uploading. */
constexpr uint32_t SILENCE_MS = 700;
/* 300 ms rejects one-frame noise blips and TTS tails without cutting off a
 * short command ("几点"). The old 200 ms threshold let a single noise blip
 * become an ASR upload. */
constexpr uint32_t MIN_SPEECH_MS = 300;
constexpr uint32_t MAX_RECORD_MS = 8000;
/* The speaker tail / codec pop when the follow-up microphone opens can be
 * louder than SPEECH_RMS_THRESHOLD for one 20 ms frame.  That used to mark
 * speech as started, then close the configured follow-up window after only
 * 800 ms of silence, so the user's second sentence was never recorded. Ignore
 * VAD onsets for the first 300 ms of a follow-up window. A wake-triggered
 * window starts right after the local wake cue. wait_for_audio_playback_drained
 * only waits for the decoder queue, not the speaker/I2S tail, so keep the mic
 * muted for the cue duration plus hardware latency before opening the turn. */
constexpr uint32_t VAD_ONSET_GUARD_MS = 300;
constexpr uint32_t WAKE_ONSET_GUARD_MS = 220;
/* The local Miku cue ("はい", 360 ms) plus decoder/I2S latency and speaker
 * tail. With this settle the voice cue has finished before recording starts,
 * so its echo is never fed to VAD. The old path started recording ~40 ms
 * after the wake event and the cue echo became a 120-180 ms "speech" blip;
 * after the silence threshold was lowered, its 55-80 RMS decay tail could
 * even exceed MIN_SPEECH_MS and upload the cue itself to ASR. */
constexpr uint32_t CUE_PLAYBACK_SETTLE_MS = 560;
/* Hard cap for a hands-free session. The configured follow-up timeout handles
 * normal silence, but room noise / a noisy ASR transcript can otherwise keep opening
 * new turns forever. After this much time without a new valid user command,
 * the agent drops back to the local wake word. */
constexpr uint64_t SESSION_IDLE_TIMEOUT_US = 60ULL * 1000ULL * 1000ULL;
/* If the encoder stream stops while a turn is open, the worker would wait
 * forever for a VAD decision that can never arrive. Recover to wake-word
 * standby instead of leaving the UI stuck in "listening". */
constexpr uint64_t ENCODER_STALL_TIMEOUT_US = 1500ULL * 1000ULL;
/* Do not let the spotter fire on the speaker tail or room echo immediately
 * after a reply. */
constexpr uint64_t KWS_SUPPRESS_AFTER_TURN_US = 1000ULL * 1000ULL;
constexpr size_t MIN_PCM_BYTES = 16000 * 2 / 4; // 250 ms
constexpr size_t PRE_ROLL_BYTES = 16000 * 2 / 5; // 200 ms before speech
/* Four seconds of standby audio kept in PSRAM. The KWS fires after its
 * window was copied and the CNN pass has run, so by the time the agent sees
 * the detection the newest 1.2 s may no longer include the wake word. The
 * extra history lets seed_preroll() recover the analysed wake window plus
 * everything spoken while inference was running. */
constexpr size_t PREROLL_RING_BYTES = 4 * 16000 * 2;
/* Include the last 1.2 s before the cue (the wake word and a little context)
 * in the command upload so the PC ASR can verify that "Hi Miku" was actually
 * spoken. Without this, unrelated Chinese speech that happens to score around
 * 0.9 on the local spotter opened a turn and the assistant answered a random
 * transcript. */
constexpr uint32_t PREROLL_MS = 1200;
/* After a local wake, give the speaker a moment to start the command before
 * the normal silence timeout can close the turn. The pre-roll already marks
 * speech as started, so this grace runs on top of the seeded wake word. */
constexpr uint32_t WAKE_COMMAND_GRACE_MS = 900;
/* The custom model measured 0.977 TPR / 0.019 FPR at 0.8. The live stream
 * often produces 0.75-0.84 for a real "Hi Miku" when the speaker is a little
 * farther away, so keep the local threshold permissive. The local spotter is
 * the authoritative gate; a rare false wake only costs one short ASR turn. */
constexpr float KWS_WAKE_THRESHOLD = 0.45f;

/* TLS handshake + cJSON + TTS playback share this stack. */
constexpr size_t WORKER_STACK = 24 * 1024;
constexpr UBaseType_t WORKER_PRIORITY = 5;
/* Let the speaker tail drain before reopening the microphone. The decoder
 * queue is drained explicitly in play_tts_pipelined(); this only covers the
 * last codec/I2S buffer. 600 ms also keeps the follow-up window from
 * recording the speaker's own tail as a "command". */
constexpr uint32_t TTS_TAIL_MS = 350;

/* A Wi-Fi blip can make esp-tls fail before the request reaches the PC. The
 * command audio is still in pcm_buffer_, so wait for the link to come back
 * and retry instead of ending the conversation. The task is USB-powered, so
 * the delay is acceptable; the session idle timeout still bounds it. */
constexpr int NETWORK_RETRY_COUNT = 10;
constexpr uint32_t NETWORK_RETRY_DELAY_MS = 2000;

std::vector<uint8_t> make_wake_cue_pcm()
{
    static_assert(
        miku_wake_cue::kSampleRate == 16000 && miku_wake_cue::kSampleCount > 0,
        "wake cue must be 16 kHz mono PCM"
    );
    const auto *bytes = reinterpret_cast<const uint8_t *>(miku_wake_cue::kPcm);
    return std::vector<uint8_t>(
        bytes, bytes + (miku_wake_cue::kSampleCount * sizeof(int16_t))
    );
}

uint32_t frame_rms(const uint8_t *data, size_t size)
{
    const auto *samples = reinterpret_cast<const int16_t *>(data);
    const size_t count = size / sizeof(int16_t);
    if (count == 0) {
        return 0;
    }
    int64_t sum = 0;
    for (size_t i = 0; i < count; i++) {
        const int32_t sample = samples[i];
        sum += sample * sample;
    }
    return static_cast<uint32_t>(std::sqrt(static_cast<double>(sum) / static_cast<double>(count)));
}

std::string to_lower_ascii(std::string text)
{
    for (auto &ch : text) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return text;
}

bool contains_any(const std::string &text, std::initializer_list<const char *> needles)
{
    for (const auto *needle : needles) {
        if (text.find(needle) != std::string::npos) {
            return true;
        }
    }
    return false;
}

bool is_connect_failure(const std::string &error)
{
    return (error.find("ESP_ERR_HTTP_CONNECT") != std::string::npos) ||
           (error.find("Host is unreachable") != std::string::npos);
}

/* Whisper often keeps the wake phrase at the start of the command. Strip the
 * common spellings so the model never receives "Hi Miku" as the user's
 * question and the session can end cleanly when only the wake word was
 * captured. */
std::string strip_wake_word(std::string text)
{
    static constexpr const char *kPrefixes[] = {
        "hi miku", "hi, miku", "hey miku", "hey, miku",
        "hi mike", "hi, mike", "hi mick", "hi, mick", "hi mic", "hi, mic",
        "hi migu", "hi, migu", "hi miko", "hi, miko",
        "hey miko", "hey, miko",
        /* Whisper sometimes hears the English wake word as a phonetic
         * near-miss ("Hannik", "Haniku"). Treat those as the wake phrase too,
         * otherwise a real local KWS wake is rejected after ASR. */
        "hannik", "hannik,", "hanik", "hanik,", "haniku", "haniku,",
        "hi niku", "hi, niku", "hai miku", "hai, miku", "high miku", "high, miku",
        /* Whisper without the wake prompt hears the clipped "Hi Miku" as
         * "Hi Amigo"; the PC agent normalizes it, keep the board alias too. */
        "hi amigo", "hi, amigo", "high amigo", "high, amigo",
        /* Whisper mixes the Chinese "嗨" with Latin "Miku" when the speaker
         * says "Hi Miku" with Chinese intonation. Strip that whole prefix,
         * not just the bare "Miku", so the model sees only the command. */
        "嗨, miku", "嗨 miku", "嗨,miku", "嗨miku", "嗨，miku", "嗨， miku",
        /* Japanese decoder spelling of the English wake word. */
        "はにくー", "はにく", "ハニクー", "ハニク",
        /* Whisper frequently transliterates "Miku" as one of these in
         * Chinese speech. Keeping them here makes the wake word strip work
         * even when the PC ASR normalization is not available. */
        "咪咕", "咪古", "米谷", "米古", "米库", "咪库", "米酷",
        "密库", "密窟", "米窟", "咪窟",
        "嗨米库", "嗨，米库", "嗨 米库", "嗨,米库", "嗨, 米库",
        "嗨米酷", "嗨，米酷", "嗨 米酷", "嗨,米酷", "嗨, 米酷",
        "嗨米咕", "嗨，米咕", "嗨 米咕", "嗨,米咕", "嗨, 米咕",
        "嗨米古", "嗨，米古", "嗨 米古", "嗨,米古", "嗨, 米古",
        "嗨密库", "嗨，密库", "嗨 密库", "嗨,密库", "嗨, 密库",
        "嗨密窟", "嗨，密窟", "嗨 密窟", "嗨,密窟", "嗨, 密窟",
        /* Whisper's Japanese decoder writes the English wake word as katakana
         * when the utterance is Japanese. */
        "ハイ、ミク", "ハイミク", "はい、ミク", "はいミク",
        "はい、みく", "はいみく", "はい、miku", "はいmiku",
        "ハイ、miku", "ハイmiku",
        "ハイ、みく", "ハイみく",
        "ハイ、ミコ", "ハイミコ", "はい、ミコ", "はいミコ",
        "はい、みこ", "はいみこ", "ハイ、みこ", "ハイみこ",
        "ヘイ、ミク", "ヘイミク", "ねえ、ミク", "ねえミク",
        /* Bare forms: the local KWS + pre-roll verification already accepted
         * this turn, so a leading "Miku" is the wake word even when Whisper
         * dropped the "Hi"/"嗨". */
        "miku", "mike", "mick", "migu", "miko", "ミク", "みく", "ミコ", "みこ",
        "咪咕", "咪古", "米谷", "米古", "米库", "咪库", "米酷",
        "密库", "密窟", "米窟",
    };
    std::string result = std::move(text);
    for (;;) {
        const size_t begin = result.find_first_not_of(" \t\r\n");
        if (begin == std::string::npos) {
            return std::string();
        }
        if (begin > 0) {
            result.erase(0, begin);
        }
        const auto lower = to_lower_ascii(result);
        bool stripped = false;
        for (const auto *prefix : kPrefixes) {
            const size_t length = std::strlen(prefix);
            if (lower.compare(0, length, prefix) != 0) {
                continue;
            }
            size_t cut = length;
            static constexpr const char *kSeparators[] = {
                " ", "\t", ",", ".", "!", "?", "，", "。", "！", "？", "、", "：", ":",
            };
            bool removed = true;
            while (removed && (cut < result.size())) {
                removed = false;
                for (const auto *separator : kSeparators) {
                    const size_t separator_length = std::strlen(separator);
                    if (result.compare(cut, separator_length, separator) == 0) {
                        cut += separator_length;
                        removed = true;
                        break;
                    }
                }
            }
            result.erase(0, cut);
            stripped = true;
            break;
        }
        if (!stripped) {
            return result;
        }
    }
}

/* Normalize ASR text for wake-phrase matching: lowercase ASCII and drop
 * spaces, ASCII punctuation and CJK/fullwidth punctuation. Whisper alternates
 * between "Hi, Miku", "嗨,米库。" and "はい、ミク。". */
std::string normalize_wake_text(const std::string &text)
{
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size();) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        if (c < 0x80) {
            if (std::isalnum(c) != 0) {
                out.push_back(static_cast<char>(std::tolower(c)));
            }
            i++;
            continue;
        }
        size_t length = 1;
        uint32_t codepoint = c;
        if ((c & 0xE0) == 0xC0) {
            codepoint = c & 0x1F;
            length = 2;
        } else if ((c & 0xF0) == 0xE0) {
            codepoint = c & 0x0F;
            length = 3;
        } else if ((c & 0xF8) == 0xF0) {
            codepoint = c & 0x07;
            length = 4;
        }
        bool valid = (i + length <= text.size());
        for (size_t k = 1; valid && (k < length); k++) {
            const unsigned char cc = static_cast<unsigned char>(text[i + k]);
            if ((cc & 0xC0) != 0x80) {
                valid = false;
            } else {
                codepoint = (codepoint << 6) | (cc & 0x3F);
            }
        }
        if (!valid) {
            out.push_back(text[i++]);
            continue;
        }
        const bool punctuation = ((codepoint >= 0x2000) && (codepoint <= 0x206F)) ||
                                 ((codepoint >= 0x3000) && (codepoint <= 0x303F)) ||
                                 ((codepoint >= 0xFE30) && (codepoint <= 0xFE4F)) ||
                                 ((codepoint >= 0xFF01) && (codepoint <= 0xFF0F)) ||
                                 ((codepoint >= 0xFF1A) && (codepoint <= 0xFF20)) ||
                                 ((codepoint >= 0xFF3B) && (codepoint <= 0xFF40)) ||
                                 ((codepoint >= 0xFF5B) && (codepoint <= 0xFF65));
        if (!punctuation) {
            out.append(text, i, length);
        }
        i += length;
    }
    return out;
}

/* A bare "Miku" mention in background media is not enough to wake. Require
 * the full wake phrase (or a Whisper phonetic near-miss of it). Used on the
 * pre-roll ASR transcript before the command turn may continue, and when a
 * follow-up window contains only the wake word. */
bool has_strong_wake_word(const std::string &text)
{
    const auto normalized = normalize_wake_text(text);
    static constexpr const char *kMarkers[] = {
        "hi miku", "hi, miku", "hey miku", "hey, miku",
        "hi mike", "hi, mike", "hi mick", "hi, mick", "hi mic", "hi, mic",
        "hi migu", "hi, migu", "hi miko", "hi, miko",
        "hey miko", "hey, miko",
        "hannik", "hanik", "haniku", "hi niku",
        "hai miku", "hai, miku", "high miku", "high, miku",
        "hi amigo", "hi, amigo", "high amigo", "high, amigo",
        /* Chinese speech sometimes comes back with 嗨 + transliterated Miku. */
        "嗨, miku", "嗨 miku", "嗨,miku", "嗨miku", "嗨，miku", "嗨， miku",
        "はにく", "はにくー", "ハニク", "ハニクー",
        "嗨米库", "嗨，米库", "嗨,米库", "嗨 米库",
        "嗨米酷", "嗨，米酷", "嗨,米酷", "嗨 米酷",
        "嗨米咕", "嗨，米咕", "嗨,米咕", "嗨 米咕",
        "嗨米古", "嗨，米古", "嗨,米古", "嗨 米古",
        "嗨密库", "嗨密酷", "嗨密窟", "嗨米窟",
        "嗨咪库", "嗨咪咕", "嗨咪古",
        /* Japanese katakana/hiragana transcription of "Hi Miku". */
        "ハイ、ミク", "ハイミク", "ハイ、みく", "ハイみく",
        "ハイ、ミコ", "ハイミコ", "ハイ、みこ", "ハイみこ",
        "はい、ミク", "はいミク", "はい、みく", "はいみく",
        "はい、ミコ", "はいミコ", "はい、みこ", "はいみこ",
        "ヘイ、ミク", "ヘイミク", "ねえ、ミク", "ねえミク",
        "ヘイ、ミコ", "ヘイミコ", "ねえ、ミコ", "ねえミコ",
    };
    for (const auto *marker : kMarkers) {
        const auto needle = normalize_wake_text(marker);
        if (!needle.empty() && (normalized.find(needle) != std::string::npos)) {
            return true;
        }
    }
    return false;
}

size_t utf8_length(const std::string &text)
{
    size_t count = 0;
    for (unsigned char ch : text) {
        if ((ch & 0xC0) != 0x80) {
            count++;
        }
    }
    return count;
}

bool parse_percent(const std::string &text, int &value)
{
    /* Arabic digits first; Whisper normally returns these for numbers. */
    for (size_t i = 0; i < text.size();) {
        if ((text[i] >= '0') && (text[i] <= '9')) {
            int parsed = 0;
            size_t j = i;
            while ((j < text.size()) && (text[j] >= '0') && (text[j] <= '9')) {
                parsed = parsed * 10 + (text[j] - '0');
                j++;
                if (parsed > 1000) {
                    break;
                }
            }
            if ((parsed >= 0) && (parsed <= 100)) {
                value = parsed;
                return true;
            }
            i = j;
        } else {
            i++;
        }
    }

    struct Digit {
        const char *text;
        int value;
    };
    static constexpr Digit kDigits[] = {
        {"零", 0}, {"一", 1}, {"二", 2}, {"两", 2}, {"三", 3}, {"四", 4},
        {"五", 5}, {"六", 6}, {"七", 7}, {"八", 8}, {"九", 9},
    };

    /* "百分之五十" means 50, not 100.  Parse only the part after 百分之. */
    const auto percent_pos = text.find("百分之");
    const std::string numeral_text = (percent_pos != std::string::npos)
                                     ? text.substr(percent_pos + std::strlen("百分之"))
                                     : text;

    if (numeral_text.find("百") != std::string::npos) {
        value = 100;
        return true;
    }
    const auto ten = numeral_text.find("十");
    if (ten != std::string::npos) {
        int tens = 1;
        int ones = 0;
        for (const auto &digit : kDigits) {
            const auto len = std::strlen(digit.text);
            const auto pos = numeral_text.rfind(digit.text, ten);
            if ((pos != std::string::npos) && (pos + len == ten)) {
                tens = digit.value;
                break;
            }
        }
        const auto ten_len = std::strlen("十");
        for (const auto &digit : kDigits) {
            const auto len = std::strlen(digit.text);
            if ((ten + ten_len + len <= numeral_text.size()) &&
                    (numeral_text.compare(ten + ten_len, len, digit.text) == 0)) {
                ones = digit.value;
                break;
            }
        }
        const int parsed = tens * 10 + ones;
        if ((parsed >= 0) && (parsed <= 100)) {
            value = parsed;
            return true;
        }
    }
    for (const auto &digit : kDigits) {
        if (numeral_text.find(digit.text) != std::string::npos) {
            value = digit.value;
            return true;
        }
    }
    return false;
}

bool contains_kana(const std::string &text)
{
    for (size_t i = 0; i + 2 < text.size();) {
        const auto first = static_cast<unsigned char>(text[i]);
        if ((first & 0xF0) == 0xE0) {
            const auto second = static_cast<unsigned char>(text[i + 1]);
            const auto third = static_cast<unsigned char>(text[i + 2]);
            if (((second & 0xC0) == 0x80) && ((third & 0xC0) == 0x80)) {
                const uint32_t codepoint =
                    ((first & 0x0F) << 12) | ((second & 0x3F) << 6) | (third & 0x3F);
                if ((codepoint >= 0x3040) && (codepoint <= 0x30FF)) {
                    return true;
                }
            }
            i += 3;
        } else if ((first & 0xE0) == 0xC0) {
            i += 2;
        } else if ((first & 0xF8) == 0xF0) {
            i += 4;
        } else {
            i++;
        }
    }
    return false;
}

bool is_ascii_english(const std::string &text)
{
    bool has_letter = false;
    for (const unsigned char ch : text) {
        if (ch >= 0x80) {
            return false;
        }
        if (((ch >= 'A') && (ch <= 'Z')) || ((ch >= 'a') && (ch <= 'z'))) {
            has_letter = true;
        }
    }
    return has_letter;
}

bool is_exit_command(const std::string &text)
{
    const auto lower = to_lower_ascii(text);
    /* "退出应用" is an app command, not a request to stop the voice session. */
    if (contains_any(lower, {"应用", "程序", "app"}) && (lower.find("退出") != std::string::npos)) {
        return false;
    }
    static const char *kPhrases[] = {
        "退出", "结束", "再见", "拜拜", "不用了", "别听了",
        "停止监听", "关闭助手", "关闭对话", "退出对话",
        /* Whisper often returns Traditional Chinese even when the speaker
         * uses Simplified. Match both scripts so "再見" actually exits. */
        "結束", "再見", "別聽了", "停止監聽", "關閉助手", "關閉對話", "退出對話",
        /* Explicit conversational endings. Keep these full phrases; bare
         * "好了" / "可以了" are too easy to confuse with device commands such
         * as "好了，播放音乐". Avoid "没事了" because it is common in normal
         * conversation and would end a turn accidentally. */
        "不聊了", "不用聊了", "先这样", "就这样吧", "结束吧",
        "先這樣", "就這樣吧", "結束吧", "可以结束了", "可以結束了",
        /* Japanese ways to end the session. Avoid bare "大丈夫" / "いい",
         * which are also normal answers to a question. */
        "さようなら", "さよなら", "バイバイ", "またね",
        "もういいです", "もういいよ", "もう大丈夫", "もう終わり",
        "終了して", "会話を終了", "聞かなくていい",
        "exit", "quit", "goodbye", "bye", "stop listening", "that's all",
        "i'm done", "i am done", "we're done", "nothing else", "never mind",
    };
    for (const auto *phrase : kPhrases) {
        if (lower.find(phrase) != std::string::npos) {
            return true;
        }
    }
    /* Bare "关闭" / "停止" / "stop" are common exit commands, but they also
     * appear in device commands such as "关闭屏幕" or "停止播放". */
    if ((lower.find("关闭") != std::string::npos) &&
            !contains_any(lower, {"屏幕", "音乐", "视频", "应用", "程序", "灯", "蓝牙", "wifi", "wi-fi", "音量", "亮度"})) {
        return true;
    }
    if ((lower.find("停止") != std::string::npos) &&
            !contains_any(lower, {"播放", "音乐", "视频", "录音", "计时", "闹钟"})) {
        return true;
    }
    if ((lower.find("stop") != std::string::npos) &&
            !contains_any(lower, {"music", "play", "video", "timer", "alarm"})) {
        return true;
    }
    return false;
}

} // namespace

Deepseek::~Deepseek() = default;

std::string Deepseek::get_component_version()
{
    return make_version(
               BROOKESIA_AGENT_DEEPSEEK_VER_MAJOR, BROOKESIA_AGENT_DEEPSEEK_VER_MINOR,
               BROOKESIA_AGENT_DEEPSEEK_VER_PATCH
           );
}

bool Deepseek::on_init()
{
    ESP_LOGI(
        TAG, "Version: %u.%u.%u", BROOKESIA_AGENT_DEEPSEEK_VER_MAJOR,
        BROOKESIA_AGENT_DEEPSEEK_VER_MINOR, BROOKESIA_AGENT_DEEPSEEK_VER_PATCH
    );

    /* The board is a thin shell: ASR, chat and TTS all run on the PC agent. */
    ESP_LOGI(TAG, "Voice output is rendered by the PC agent (/v1/tts)");

    return true;
}

bool Deepseek::on_activate()
{
    auto &info = data_info_;
    ESP_LOGI(
        TAG, "Activate with model=%s base_url=%s", info.model.c_str(), info.base_url.c_str()
    );

    if (!validate_info(info)) {
        return false;
    }
    if (!ensure_worker()) {
        ESP_LOGE(TAG, "Failed to create agent worker");
        return false;
    }

    if (pcm_buffer_ == nullptr) {
        pcm_buffer_ = static_cast<uint8_t *>(
                          heap_caps_malloc(RECORD_MAX_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
                      );
        if (pcm_buffer_ == nullptr) {
            ESP_LOGE(TAG, "Failed to allocate PCM buffer");
            return false;
        }
    }
    if (preroll_ring_ == nullptr) {
        preroll_ring_ = static_cast<uint8_t *>(
                            heap_caps_malloc(PREROLL_RING_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
                        );
        if (preroll_ring_ == nullptr) {
            ESP_LOGE(TAG, "Failed to allocate pre-roll buffer");
            return false;
        }
    }

    auto client = std::make_shared<deepseek::Client>(
                      info.base_url.empty() ? "https://api.deepseek.com" : info.base_url,
                      info.api_key, info.model.empty() ? "deepseek-flash" : info.model
                  );
    {
        std::lock_guard lock(client_mutex_);
        client_ = std::move(client);
    }

    trigger_general_event(GeneralEvent::Activated);

    return true;
}

bool Deepseek::on_startup()
{
    if (!ensure_worker()) {
        return false;
    }
    if (miku_kws_ == nullptr) {
        miku_kws_ = std::make_unique<MikuKws>();
    }
    if (!miku_kws_->start()) {
        ESP_LOGE(TAG, "Failed to start local Hi Miku keyword spotter");
        return false;
    }
    miku_kws_->reset();
    interrupt_ = false;
    reset_interrupted_speaking();
    /* The microphone stays on only for the local Hi Miku spotter. No PCM is
     * recorded or uploaded until a local wake word opens one command turn. */
    conversation_active_ = false;
    awaiting_wake_ = true;
    wake_prompted_ = false;
    follow_up_turn_ = false;
    follow_up_from_command_ = false;
    local_kws_turn_ = false;
    last_user_activity_us_ = esp_timer_get_time();
    kws_suppress_until_us_ = 0;
    running_ = true;
    /* The C6 companion can miss beacons in modem sleep. At runtime this showed
     * up as reason=200 BEACON_TIMEOUT while the AI voice session was active,
     * followed by an ASR failure when Wi-Fi was still reconnecting. The board
     * is USB-powered, so trade a little idle power for a stable link. */
    if (esp_wifi_set_ps(WIFI_PS_NONE) == ESP_OK) {
        ESP_LOGI(TAG, "Wi-Fi power save disabled for stable ASR");
    }
    {
        std::lock_guard<std::mutex> lock(preroll_mutex_);
        preroll_write_pos_ = 0;
        preroll_total_ = 0;
        preroll_end_us_ = 0;
    }

    /* A previous session may have left terminal events set. `Stopped` in
     * particular makes Base::is_listening_disabled() true, which would leave
     * the agent permanently deaf even though the encoder is running. */
    clear_general_action(GeneralAction::Stop);
    clear_general_action(GeneralAction::Sleep);
    clear_general_event(GeneralEvent::Stopped);
    /* This clears the inverted "Slept" bit, i.e. it puts the agent in the
     * Awake state. Do not call clear_general_event(Awake): its inverted bit
     * representation would set the agent back to Slept. */
    clear_general_event(GeneralEvent::Slept);

    trigger_general_event(GeneralEvent::Started);
    ESP_LOGI(TAG, "Started, waiting for local wake word");

    return true;
}

void Deepseek::on_shutdown()
{
    running_ = false;
    recording_ = false;
    interrupt_ = true;
    conversation_active_ = false;
    awaiting_wake_ = true;
    wake_prompted_ = false;
    follow_up_turn_ = false;
    follow_up_from_command_ = false;
    local_kws_turn_ = false;
    wake_asr_verified_ = false;
    wake_verify_pending_ = false;

    if (miku_kws_ != nullptr) {
        miku_kws_->stop();
    }

    playback_stop_ = true;
    event_generation_++;
    if (event_queue_ != nullptr) {
        xQueueReset(event_queue_);
    }
    {
        auto client = get_client();
        if (client) {
            client->cancel();
        }
    }
    (void)set_listening(false);
    (void)set_speaking(false);

    ESP_LOGI(TAG, "Shutdown");
}

bool Deepseek::on_sleep()
{
    recording_ = false;
    interrupt_ = true;
    conversation_active_ = false;
    awaiting_wake_ = true;
    wake_prompted_ = false;
    follow_up_turn_ = false;
    follow_up_from_command_ = false;
    local_kws_turn_ = false;
    wake_asr_verified_ = false;
    wake_verify_pending_ = false;
    if (miku_kws_ != nullptr) {
        miku_kws_->stop();
    }
    playback_stop_ = true;
    event_generation_++;
    if (event_queue_ != nullptr) {
        xQueueReset(event_queue_);
    }
    {
        auto client = get_client();
        if (client) {
            client->cancel();
        }
    }
    (void)set_listening(false);
    trigger_general_event(GeneralEvent::Slept);
    return true;
}

bool Deepseek::on_wakeup()
{
    trigger_general_event(GeneralEvent::Awake);
    if (running_.load()) {
        reset_interrupted_speaking();
        if (miku_kws_ != nullptr) {
            (void)miku_kws_->start();
            miku_kws_->reset();
        }
        /* UI WakeUp/resume only re-arms the local Hi Miku spotter. It must not
         * fabricate an active command turn: no recording or KWS candidate
         * exists yet. A real command turn starts only after the local spotter
         * detects and verifies "Hi Miku". */
        recording_ = false;
        conversation_active_ = false;
        awaiting_wake_ = true;
        wake_prompted_ = false;
        follow_up_turn_ = false;
        follow_up_from_command_ = false;
        local_kws_turn_ = false;
        wake_asr_verified_ = false;
        wake_verify_pending_ = false;
        wake_detected_us_ = 0;
        last_user_activity_us_ = esp_timer_get_time();
        (void)set_listening(false);
        {
            /* Do not let stale audio from the previous session become the
             * pre-roll of the first wake after resume. */
            std::lock_guard<std::mutex> lock(preroll_mutex_);
            preroll_write_pos_ = 0;
            preroll_total_ = 0;
            preroll_end_us_ = 0;
        }
    }
    return true;
}

bool Deepseek::on_interrupt_speaking()
{
    /* Called for both playback interruption and the on-screen stop button.
     * Cancel the whole turn, not just the audio: close a listening window and
     * drop any in-flight ASR/chat request when the user presses stop. */
    interrupt_ = true;
    playback_stop_ = true;
    recording_ = false;
    conversation_active_ = false;
    awaiting_wake_ = true;
    wake_prompted_ = false;
    follow_up_turn_ = false;
    follow_up_from_command_ = false;
    local_kws_turn_ = false;
    wake_asr_verified_ = false;
    wake_verify_pending_ = false;
    kws_suppress_until_us_ = esp_timer_get_time() + KWS_SUPPRESS_AFTER_TURN_US;
    if (miku_kws_ != nullptr) {
        miku_kws_->reset();
    }
    /* Drop events queued by the turn that is being cancelled. Without this a
     * queued WakeStart can call begin_recording() after stop and reopen the
     * microphone. */
    event_generation_++;
    if (event_queue_ != nullptr) {
        xQueueReset(event_queue_);
    }
    {
        auto client = get_client();
        if (client) {
            client->cancel();
        }
    }
    (void)set_listening(false);
    (void)set_speaking(false);
    {
        std::lock_guard<std::mutex> lock(preroll_mutex_);
        preroll_write_pos_ = 0;
        preroll_total_ = 0;
        preroll_end_us_ = 0;
    }
    return true;
}

void Deepseek::on_afe_event(service::dataflow::AudioAfeEvent event)
{
    if (!running_.load() || (event_queue_ == nullptr)) {
        return;
    }

    Event ev{};
    switch (event) {
    case service::dataflow::AudioAfeEvent::WakeStart:
        /* A new wake word also cancels any reply that is being synthesized or
         * is still waiting for the previous ASR/chat request to finish. */
        if (!recording_.load()) {
            interrupt_ = true;
        }
        ev.type = EventType::WakeStart;
        break;
    case service::dataflow::AudioAfeEvent::WakeEnd:
        ev.type = EventType::WakeEnd;
        break;
    default:
        return;
    }
    ev.generation = event_generation_.load();
    (void)xQueueSend(event_queue_, &ev, 0);
    if ((ev.type == EventType::WakeStart) && interrupt_.load()) {
        auto client = get_client();
        if (client) {
            client->cancel();
        }
    }
}

bool Deepseek::on_encoder_data_ready(const uint8_t *data, size_t data_size)
{
    if (!running_.load() || (data == nullptr) || (data_size < sizeof(int16_t))) {
        return true;
    }

    const uint64_t encoder_us = esp_timer_get_time();
    last_encoder_us_.store(encoder_us);

    /* Keep the last four seconds of standby audio. The spotter only fires after
     * the wake word, so without this ring the recording would start too late
     * and the VAD would see only silence (the "listening then immediately
     * standby" symptom). Do not update during recording or playback. */
    if ((preroll_ring_ != nullptr) && !recording_.load() && !is_speaking()) {
        const uint8_t *src = data;
        size_t len = data_size;
        if (len > PREROLL_RING_BYTES) {
            src += len - PREROLL_RING_BYTES;
            len = PREROLL_RING_BYTES;
        }
        std::lock_guard<std::mutex> lock(preroll_mutex_);
        const size_t first = std::min(len, PREROLL_RING_BYTES - preroll_write_pos_);
        memcpy(preroll_ring_ + preroll_write_pos_, src, first);
        if (first < len) {
            memcpy(preroll_ring_, src + first, len - first);
        }
        preroll_write_pos_ = (preroll_write_pos_ + len) % PREROLL_RING_BYTES;
        preroll_total_ = std::min(preroll_total_ + len, PREROLL_RING_BYTES);
        preroll_end_us_ = encoder_us;
    }

    /* The local Hi Miku spotter consumes the AFE's direct 16 kHz stream while
     * no command turn is active. It never uploads audio; only a detection
     * opens a recording and reaches the PC. Do not run it during TTS: the AFE
     * pipeline has no AEC reference, so the assistant's own voice (especially
     * a reply that contains "Hi Miku") would retrigger the detector. The
     * on-screen stop button is used to interrupt playback. */
    const bool normal_wake = awaiting_wake_.load() && !is_speaking() && !recording_.load() &&
                             !worker_busy_.load() &&
                             (esp_timer_get_time() >= kws_suppress_until_us_.load());
    if ((miku_kws_ != nullptr) && normal_wake) {
        const uint32_t detection_generation = event_generation_.load();
        miku_kws_->set_threshold(KWS_WAKE_THRESHOLD);
        miku_kws_->feed(data, data_size);
        if (miku_kws_->take_detection() && awaiting_wake_.exchange(false)) {
            /* The generation check rejects a detection that raced with a stop
             * or a new turn. Do not also test interrupt_ here: a stop leaves
             * that flag set until the next recording, so checking it made the
             * local wake word permanently deaf after the on-screen stop
             * button was pressed once. */
            if (detection_generation != event_generation_.load()) {
                ESP_LOGI(TAG, "Dropped stale local wake detection");
                awaiting_wake_ = true;
                miku_kws_->reset();
                return true;
            }
            wake_detected_us_ = esp_timer_get_time();
            last_wake_score_.store(miku_kws_->last_score(), std::memory_order_relaxed);
            wake_window_end_us_.store(miku_kws_->detection_window_end_us(),
                                      std::memory_order_relaxed);
            local_kws_turn_ = true;
            Event ev{};
            ev.type = EventType::WakeStart;
            ev.generation = detection_generation;
            if (xQueueSend(event_queue_, &ev, 0) != pdTRUE) {
                local_kws_turn_ = false;
                awaiting_wake_ = true;
                ESP_LOGW(TAG, "Wake event queue full");
            } else {
                ESP_LOGI(TAG, "Local Hi Miku detection queued");
            }
        }
    }

    if (!recording_.load()) {
        return true;
    }

    const size_t copy_size = std::min(data_size, RECORD_MAX_BYTES - pcm_length_);
    if (copy_size > 0) {
        memcpy(pcm_buffer_ + pcm_length_, data, copy_size);
        pcm_length_ += copy_size;
    }

    const uint32_t frame_ms = static_cast<uint32_t>(data_size / sizeof(int16_t) * 1000 / 16000);
    record_ms_ += frame_ms;

    const uint32_t rms = frame_rms(data, data_size);
    if (rms > max_rms_) {
        max_rms_ = rms;
    }
    const bool wake_grace = local_kws_turn_.load() && !follow_up_turn_.load() &&
                            (record_ms_ < (wake_preroll_seed_ms_ + WAKE_COMMAND_GRACE_MS));
    const uint32_t onset_guard_ms =
        follow_up_turn_.load() ? VAD_ONSET_GUARD_MS : WAKE_ONSET_GUARD_MS;
    const bool vad_onset_guard = !speech_started_ && (record_ms_ < onset_guard_ms);
    if (!speech_started_ && (rms >= SPEECH_RMS_THRESHOLD) && vad_onset_guard) {
        if (!onset_guard_logged_) {
            onset_guard_logged_ = true;
            ESP_LOGI(
                TAG, "Ignoring early post-wake sound during onset guard: rms=%u at %u ms",
                static_cast<unsigned>(rms), static_cast<unsigned>(record_ms_)
            );
        }
    }
    if (!speech_started_ && (rms >= SPEECH_RMS_THRESHOLD) && !vad_onset_guard) {
        const size_t frame_start = (pcm_length_ >= copy_size) ? (pcm_length_ - copy_size) : 0;
        pcm_start_ = (frame_start > PRE_ROLL_BYTES) ? (frame_start - PRE_ROLL_BYTES) : 0;
        /* Do not refresh last_user_activity_us_ on every VAD onset: short
         * room/TTS blips were resetting the 60 s session idle timer, so a
         * command-origin follow-up reopened the microphone forever. The
         * timestamp is refreshed after a non-empty transcript and when a
         * wake starts; genuinely abandoned sessions then time out. */
        /* Do not show the listening state for the unverified local KWS
         * candidate. It is enabled only after pre-roll ASR confirms the
         * wake phrase; background-speech false hits then stay invisible. */
        if (!is_listening() && !wake_verify_pending_.load()) {
            (void)set_listening(true);
        }
        ESP_LOGI(TAG, "Speech detected: rms=%u", static_cast<unsigned>(rms));
        speech_started_ = true;
        speech_ms_ += frame_ms;
        silence_ms_ = 0;
    } else if (speech_started_ && (rms >= SILENCE_RMS_THRESHOLD)) {
        /* Count quiet-but-voiced frames as speech once the onset was detected.
         * Previously frames between SILENCE_RMS_THRESHOLD and
         * SPEECH_RMS_THRESHOLD updated neither timer, so a soft command could
         * be discarded as a "short VAD blip" after the buffer had been filled
         * for well over a second. */
        speech_ms_ += frame_ms;
        silence_ms_ = 0;
    } else if (speech_started_) {
        /* The pre-roll already contains the wake word, so the silence timer
         * would otherwise start immediately after the wake detection. Hold it
         * off for a short grace period so a natural pause before the command
         * does not upload "Hi Miku" alone. */
        if (!wake_grace) {
            silence_ms_ += frame_ms;
        }
    }

    const size_t available_pcm = pcm_length_ - pcm_start_;
    /* Keep the capture open while the pre-roll ASR verification request is in
     * flight. The seeded wake word already counts as speech, so the normal
     * silence timeout would otherwise finalize/stop recording before a slow
     * network verification returns and could miss a command spoken during
     * that window. */
    const bool verification_hold = wake_verify_pending_.load();
    const bool end_of_speech =
        !verification_hold && speech_started_ && (silence_ms_ >= SILENCE_MS);
    /* A one-frame click is not an utterance.  Do not tear down the follow-up
     * window for it; discard the blip and keep the microphone open until the
     * configured no-speech timeout. */
    if (end_of_speech && (speech_ms_ < MIN_SPEECH_MS)) {
        ESP_LOGI(TAG, "Ignoring short VAD blip (%u ms); continue listening",
                 static_cast<unsigned>(speech_ms_));
        speech_started_ = false;
        speech_ms_ = 0;
        silence_ms_ = 0;
        max_rms_ = 0;
        pcm_length_ = 0;
        pcm_start_ = 0;
        (void)set_listening(false);
        return true;
    }
    /* After a local wake word, close the turn if the user does not start
     * speaking. The agent then returns to the local Hi Miku spotter. */
    const bool idle_timeout = !verification_hold && !speech_started_ && !awaiting_wake_.load() &&
                              (record_ms_ >= follow_up_timeout_ms_.load(std::memory_order_relaxed));
    /* MAX_RECORD_MS limits an actual utterance. It must not shorten the
     * no-speech follow-up window, otherwise the session ends after 12 s
     * instead of the configured wait. */
    const bool record_timeout = !verification_hold && speech_started_ && (record_ms_ >= MAX_RECORD_MS);
    const bool timed_out = record_timeout || idle_timeout;
    const bool buffer_full = (pcm_length_ >= RECORD_MAX_BYTES);
    if (!end_of_speech && !timed_out && !buffer_full) {
        return true;
    }

    recording_ = false;

    Event ev{};
    ev.generation = event_generation_.load();
    if (speech_started_ && (speech_ms_ >= MIN_SPEECH_MS) && (available_pcm >= MIN_PCM_BYTES)) {
        ev.type = EventType::UtteranceReady;
    } else {
        ev.type = EventType::CancelRecording;
    }
    (void)xQueueSend(event_queue_, &ev, 0);

    return true;
}

bool Deepseek::set_info(const boost::json::object &info)
{
    DeepseekInfo new_info;
    if (!BROOKESIA_DESCRIBE_FROM_JSON(info, new_info)) {
        ESP_LOGE(TAG, "Failed to deserialize DeepSeek info");
        return false;
    }

    const auto current = BROOKESIA_DESCRIBE_JSON_SERIALIZE(data_info_);
    const auto next = BROOKESIA_DESCRIBE_JSON_SERIALIZE(new_info);
    if (current == next) {
        ESP_LOGI(TAG, "Info is the same, skip setting");
        return true;
    }

    if (!validate_info(new_info)) {
        return false;
    }

    data_info_ = std::move(new_info);
    follow_up_timeout_ms_.store(data_info_.follow_up_timeout_ms, std::memory_order_relaxed);
    ESP_LOGI(TAG, "Follow-up timeout: %u ms", static_cast<unsigned>(data_info_.follow_up_timeout_ms));
    return true;
}

bool Deepseek::reset_data()
{
    data_info_ = DeepseekInfo{};
    follow_up_timeout_ms_.store(data_info_.follow_up_timeout_ms, std::memory_order_relaxed);
    ESP_LOGI(TAG, "Reset all data");
    return true;
}

bool Deepseek::validate_info(DeepseekInfo &info)
{
    if (info.model.empty()) {
        ESP_LOGE(TAG, "Model is empty");
        return false;
    }
    if (info.api_key.empty()) {
        ESP_LOGE(TAG, "API key is empty");
        return false;
    }
    if (info.base_url.empty()) {
        info.base_url = "https://api.deepseek.com";
    }
    /* The UI accepts 3-30 s. Clamp here as well so a stale or hand-written
     * config cannot produce a zero-length microphone window. */
    if ((info.follow_up_timeout_ms < 3000) || (info.follow_up_timeout_ms > 30000)) {
        info.follow_up_timeout_ms = 6000;
    }
    return true;
}

bool Deepseek::ensure_worker()
{
    if (event_queue_ == nullptr) {
        event_queue_ = xQueueCreate(8, sizeof(Event));
        if (event_queue_ == nullptr) {
            return false;
        }
    }
    if (worker_task_ == nullptr) {
        if (xTaskCreate(worker_task, "deepseek_agent", WORKER_STACK, this, WORKER_PRIORITY, &worker_task_) != pdPASS) {
            worker_task_ = nullptr;
            return false;
        }
    }
    return true;
}

void Deepseek::worker_task(void *arg)
{
    static_cast<Deepseek *>(arg)->worker_loop();
    vTaskDelete(nullptr);
}

void Deepseek::worker_loop()
{
    for (;;) {
        Event event{};
        if (xQueueReceive(event_queue_, &event, pdMS_TO_TICKS(1000)) != pdTRUE) {
            /* Safety net for a stalled encoder: if no audio frame arrived for
             * 1.5 s while a turn is open, cancel the turn and return to the
             * local wake word. This covers the "listening forever" symptom
             * without touching the audio task from the worker. */
            const uint64_t last_encoder_us = last_encoder_us_.load();
            if (running_.load() && recording_.load() && (last_encoder_us != 0) &&
                    (esp_timer_get_time() - last_encoder_us >= ENCODER_STALL_TIMEOUT_US)) {
                ESP_LOGW(TAG, "Encoder stalled while recording; returning to wake word");
                recording_ = false;
                conversation_active_ = false;
                awaiting_wake_ = true;
                wake_prompted_ = false;
                follow_up_turn_ = false;
                follow_up_from_command_ = false;
                local_kws_turn_ = false;
                kws_suppress_until_us_ = esp_timer_get_time() + KWS_SUPPRESS_AFTER_TURN_US;
                if (miku_kws_ != nullptr) {
                    miku_kws_->reset();
                }
                /* Clear terminal flags that make Base skip encoder data even
                 * though the agent is running. */
                clear_general_action(GeneralAction::Stop);
                clear_general_event(GeneralEvent::Stopped);
                clear_general_event(GeneralEvent::Slept);
                (void)set_listening(false);
                continue;
            }
            /* Backstop for a noisy room: the configured follow-up timeout
             * normally closes the session, but repeated noise-triggered ASR turns can
             * keep it open. After one minute without a real user command,
             * drop back to the local wake word. Do not fire while the reply
             * is being synthesized/played. */
            if (running_.load() && conversation_active_.load() && !is_speaking() && !worker_busy_.load() &&
                    (esp_timer_get_time() - last_user_activity_us_.load() >= SESSION_IDLE_TIMEOUT_US)) {
                ESP_LOGI(TAG, "Session idle for 60 s; returning to wake word");
                end_conversation("");
            }
            continue;
        }
        if (!running_.load()) {
            continue;
        }
        if (event.generation != event_generation_.load()) {
            continue;
        }

        switch (event.type) {
        case EventType::WakeStart:
            if ((event.generation == event_generation_.load()) &&
                    !recording_.load() && !worker_busy_.load()) {
                awaiting_wake_ = false;
                conversation_active_ = true;
                wake_prompted_ = false;
                follow_up_turn_ = false;
                follow_up_from_command_ = false;
                local_kws_turn_ = true;
                last_user_activity_us_ = esp_timer_get_time();
                worker_busy_ = true;

                /* Every local KWS detection is only a candidate: unrelated
                 * speech and media can score higher than a real "Hi Miku", so
                 * never play the cue or show listening until the silent
                 * pre-roll ASR check confirms the full wake phrase. This keeps
                 * false wakes completely silent and out of the turn loop. */
                wake_verify_pending_ = true;
                begin_recording();

                const size_t wake_bytes = wake_preroll_seed_bytes_;
                auto client = get_client();
                if (client) {
                    client->clear_cancel();
                }
                /* Stop/sleep may have raced begin_recording(). Their callback
                 * bumped event_generation_ before cancelling the client, so
                 * abort this candidate without discarding a newer wake event. */
                if (!running_.load() || (event.generation != event_generation_.load())) {
                    recording_ = false;
                    interrupt_ = true;
                    worker_busy_ = false;
                    ESP_LOGI(TAG, "Wake candidate cancelled before verification");
                    break;
                }
                std::string wake_text;
                std::string wake_error;
                bool request_ok = false;
                const uint64_t verify_start_us = esp_timer_get_time();
                if ((client != nullptr) && (wake_bytes >= MIN_PCM_BYTES)) {
                    request_ok = client->transcribe(
                                     pcm_buffer_, wake_bytes, wake_text, wake_error, true
                                 );
                } else if (client == nullptr) {
                    wake_error = "DeepSeek client unavailable";
                } else {
                    wake_error = "not enough pre-roll audio";
                }
                const uint32_t verify_ms =
                    static_cast<uint32_t>((esp_timer_get_time() - verify_start_us) / 1000);
                const bool verified = request_ok && has_strong_wake_word(wake_text);
                if (interrupt_.load() || !running_.load() ||
                        (event.generation != event_generation_.load())) {
                    /* Stop/sleep already reset the standby state and may have
                     * queued a newer WakeStart after the generation bump. Do
                     * not reset the queue here or that new wake would be lost. */
                    ESP_LOGI(TAG, "Wake verification cancelled");
                    wake_verify_pending_ = false;
                    wake_asr_verified_ = false;
                    recording_ = false;
                    worker_busy_ = false;
                    interrupt_ = true;
                    break;
                }
                if (!verified) {
                    if (!request_ok) {
                        ESP_LOGW(
                            TAG,
                            "Local wake verification failed (%s); ignoring candidate "
                            "(score=%d/1000 preroll=%u ms)",
                            wake_error.c_str(),
                            static_cast<int>(last_wake_score_.load() * 1000.0f),
                            static_cast<unsigned>(wake_bytes / 32)
                        );
                    } else {
                        ESP_LOGI(
                            TAG,
                            "Ignoring local KWS candidate without verified wake word "
                            "(score=%d/1000 preroll=%u ms len=%u)",
                            static_cast<int>(last_wake_score_.load() * 1000.0f),
                            static_cast<unsigned>(wake_bytes / 32),
                            static_cast<unsigned>(utf8_length(wake_text))
                        );
                    }
                    discard_wake_candidate();
                    break;
                }
                ESP_LOGI(
                    TAG, "Local Hi Miku verified by ASR (score=%d/1000); recording command",
                    static_cast<int>(last_wake_score_.load() * 1000.0f)
                );
                /* If the verified wake clip contained only the wake phrase and
                 * no new speech arrived after it, skip the second full-ASR
                 * round trip. Waiting for ASR on the same wake word took ~2.5 s
                 * more and made users think nothing had happened.
                 *
                 * Verification is now fast enough to finish while a normal
                 * speaker is just starting the command, so give the turn a
                 * short grace period before deciding it was wake-only. Without
                 * this, the cue/recording reset could cut off the first words. */
                const bool verify_wake_only = strip_wake_word(wake_text).empty();
                constexpr size_t FRAME_BYTES = 320 * sizeof(int16_t);
                auto command_started_after_seed = [&]() -> bool {
                    const size_t end = pcm_length_;
                    size_t speech_frames = 0;
                    for (size_t offset = wake_preroll_seed_bytes_;
                            offset + FRAME_BYTES <= end; offset += FRAME_BYTES) {
                        if (frame_rms(pcm_buffer_ + offset, FRAME_BYTES) >= SPEECH_RMS_THRESHOLD) {
                            speech_frames++;
                            if (speech_frames >= 10) {
                                return true;
                            }
                        }
                    }
                    return false;
                };
                bool command_after_verify = false;
                if (verify_wake_only) {
                    command_after_verify = command_started_after_seed();
                    if (!command_after_verify) {
                        constexpr int64_t COMMAND_START_GRACE_US = 320 * 1000;
                        const int64_t grace_deadline_us = esp_timer_get_time() + COMMAND_START_GRACE_US;
                        while (running_.load() && recording_.load() && !interrupt_.load() &&
                                (event.generation == event_generation_.load()) &&
                                (esp_timer_get_time() < grace_deadline_us)) {
                            vTaskDelay(pdMS_TO_TICKS(20));
                            if (command_started_after_seed()) {
                                command_after_verify = true;
                                break;
                            }
                        }
                        if (interrupt_.load() || !running_.load() ||
                                (event.generation != event_generation_.load())) {
                            ESP_LOGI(TAG, "Wake command grace cancelled");
                            wake_verify_pending_ = false;
                            wake_asr_verified_ = false;
                            recording_ = false;
                            worker_busy_ = false;
                            interrupt_ = true;
                            break;
                        }
                    }
                }
                wake_verify_pending_ = false;
                wake_asr_verified_ = true;
                ESP_LOGI(
                    TAG, "Wake verify: wake_only=%d command_after=%d pcm_len=%u asr_ms=%u",
                    verify_wake_only ? 1 : 0, command_after_verify ? 1 : 0,
                    static_cast<unsigned>(pcm_length_), static_cast<unsigned>(verify_ms)
                );
                if (verify_wake_only && !command_after_verify) {
                    acknowledge_wake_only();
                    break;
                }
                if (recording_.load() && conversation_active_.load() && !awaiting_wake_.load()) {
                    (void)set_listening(true);
                }
                last_user_activity_us_ = esp_timer_get_time();
                worker_busy_ = false;
            }
            break;
        case EventType::WakeEnd:
            if (recording_.load()) {
                finalize_recording();
            }
            break;
        case EventType::UtteranceReady:
            /* Ignore a stale event queued while a wake verification request
             * was in flight and the candidate was then discarded. */
            if (!conversation_active_.load() || awaiting_wake_.load()) {
                break;
            }
            process_utterance();
            break;
        case EventType::CancelRecording:
            if (!conversation_active_.load() || awaiting_wake_.load()) {
                break;
            }
            /* A turn whose wake phrase was already verified on the pre-roll
             * must not vanish silently just because the user only said
             * "Hi Miku" and waited (or spoke too softly for the VAD). Treat
             * it like the wake-only branch in process_utterance: acknowledge
             * after verification and open one follow-up command window. */
            if (local_kws_turn_.load() && wake_asr_verified_.load()) {
                ESP_LOGI(TAG, "Verified wake with no command; acknowledging and listening");
                wake_asr_verified_ = false;
                wake_verify_pending_ = false;
                (void)set_agent_speaking_text("我在听");
                play_wake_cue();
                if (interrupt_.load()) {
                    end_conversation("");
                    break;
                }
                local_kws_turn_ = false;
                conversation_active_ = true;
                awaiting_wake_ = false;
                follow_up_turn_ = true;
                follow_up_from_command_ = false;
                worker_busy_ = false;
                begin_recording();
                break;
            }
            /* No usable speech in this window. One follow-up window is allowed
             * after a reply; if it is empty, return to the local spotter. Do
             * not reopen the microphone silently: that made the board look
             * like it was listening without a wake word. */
            (void)set_listening(false);
            conversation_active_ = false;
            awaiting_wake_ = true;
            follow_up_turn_ = false;
            follow_up_from_command_ = false;
            local_kws_turn_ = false;
            wake_prompted_ = false;
            kws_suppress_until_us_ = esp_timer_get_time() + KWS_SUPPRESS_AFTER_TURN_US;
            if (miku_kws_ != nullptr) {
                miku_kws_->reset();
            }
            if (!recording_.load()) {
                ESP_LOGI(TAG, "No speech; waiting for local wake word");
            }
            break;
        }
    }
}

void Deepseek::acknowledge_wake_only()
{
    /* Verified wake without a command: acknowledge immediately with the
     * local cue and status text, then open one follow-up command window
     * without uploading the same wake word to ASR a second time. */
    recording_ = false;
    wake_verify_pending_ = false;
    wake_asr_verified_ = false;
    local_kws_turn_ = false;
    wake_prompted_ = false;
    follow_up_turn_ = true;
    follow_up_from_command_ = false;
    conversation_active_ = true;
    awaiting_wake_ = false;
    worker_busy_ = false;
    /* Drop any UtteranceReady/CancelRecording queued while the wake
     * verification request was in flight. */
    event_generation_++;
    if (event_queue_ != nullptr) {
        xQueueReset(event_queue_);
    }
    (void)set_listening(false);
    (void)set_agent_speaking_text("我在听");
    play_wake_cue();
    if (interrupt_.load() || !running_.load()) {
        end_conversation("");
        return;
    }
    ESP_LOGI(TAG, "Wake-only acknowledged; listening for the command");
    begin_recording();
}

void Deepseek::play_wake_cue()
{
    if (!running_.load() || interrupt_.load()) {
        return;
    }
    /* Local audible feedback for a verified wake-only turn. The pre-generated
     * Miku "はい" cue is compiled into the app, so it does not depend on
     * Wi-Fi or the PC TTS service. */
    reset_interrupted_speaking();
    (void)set_listening(false);
    const auto pcm = make_wake_cue_pcm();
    if (pcm.empty()) {
        return;
    }
    if (!set_speaking(true)) {
        return;
    }
    const bool fed = feed_audio_decoder_data(pcm.data(), pcm.size());
    if (fed) {
        (void)wait_for_audio_playback_drained(1000);
        /* is_stream_drained() only reports the decoder queue as empty once
         * the chunk has been handed to HAL; the 360 ms "はい" voice still has
         * to be played by the speaker. Keep speaking=true (so the mic frames
         * do not enter the pre-roll ring) and wait out the actual cue + tail
         * before opening the command turn. */
        vTaskDelay(pdMS_TO_TICKS(CUE_PLAYBACK_SETTLE_MS));
    }
    (void)set_speaking(false);
    /* is_speaking() was true for the whole cue and settle period, so no cue
     * echo entered the ring. */
    ESP_LOGD(TAG, "Wake cue played (fed=%d)", fed ? 1 : 0);
}

void Deepseek::begin_recording()
{
    pcm_length_ = 0;
    pcm_start_ = 0;
    record_ms_ = 0;
    speech_ms_ = 0;
    silence_ms_ = 0;
    max_rms_ = 0;
    preroll_speech_frames_ = 0;
    wake_preroll_seed_ms_ = 0;
    wake_preroll_seed_bytes_ = 0;
    speech_started_ = false;
    onset_guard_logged_ = false;
    wake_asr_verified_ = false;
    interrupt_ = false;
    playback_stop_ = false;
    first_audio_us_ = 0;
    last_encoder_us_.store(esp_timer_get_time());
    if (miku_kws_ != nullptr) {
        miku_kws_->set_threshold(KWS_WAKE_THRESHOLD);
    }
    /* A previous stop leaves Base::is_speaking_disabled() set; clear it so the
     * reply of this new turn can be played. */
    reset_interrupted_speaking();
    /* Only the wake-triggered turn gets the pre-roll. Follow-up/re-listen
     * windows must not replay the previous utterance or the TTS tail. */
    if (!follow_up_turn_.load()) {
        seed_preroll();
        /* A local KWS turn is only a candidate until its pre-roll passes ASR.
         * Keep the UI on 待唤醒 during the silent capture/verification. */
        if (!wake_verify_pending_.load()) {
            (void)set_listening(true);
        }
    } else {
        /* The follow-up microphone is open, but do not show "聆听中" until
         * the VAD actually hears a voice. Showing it for every idle 6 s
         * follow-up window made the top-right status alternate between
         * "待唤醒" and "聆听中" even when nobody was speaking. */
        (void)set_listening(false);
    }
    recording_ = true;

    ESP_LOGI(TAG, "Recording started (listening=%d)", is_listening());
}

void Deepseek::seed_preroll()
{
    if ((preroll_ring_ == nullptr) || (pcm_buffer_ == nullptr)) {
        return;
    }

    constexpr size_t max_verify_bytes = static_cast<size_t>(PREROLL_MS) * 16000 / 1000 * sizeof(int16_t);
    /* The CNN pass takes ~850 ms after detection_window_end_us; the wake word
     * continues during that time. Do not slice a fixed 1.2 s ending at the
     * current time: that covers only 350 ms before the analysed window end and
     * can chop the first syllable when the wake started early in the window.
     * Also keep 2.0 s BEFORE the window end. The KWS window is only 1 s and
     * ignores its oldest 180 ms, yet its classifier can fire on the trailing
     * part of a phrase whose first syllable ("Hi Mi") is already more than 1 s
     * before the window end. A 1.0 s lookback then still cut normal-volume
     * wakes in half; Whisper heard only the tail ("Hi Meekle" / "Nara" /
     * "Meow"). The 4 s standby ring holds earlier audio; keep everything from
     * 2.0 s before the window end through the end of the inference period. */
    constexpr uint64_t WAKE_VERIFY_LOOKBACK_US = 2000ULL * 1000ULL;
    constexpr size_t max_seed_bytes = PREROLL_RING_BYTES;
    size_t total = 0;
    size_t verify_bytes = 0;
    uint32_t wake_age_ms = 0;
    {
        std::lock_guard<std::mutex> lock(preroll_mutex_);
        const size_t available = std::min(preroll_total_, PREROLL_RING_BYTES);
        const uint64_t wake_end_us = wake_verify_pending_.load() ?
                                     wake_window_end_us_.load(std::memory_order_relaxed) : 0;
        const uint64_t preroll_end_us = preroll_end_us_;
        if ((wake_end_us != 0) && (preroll_end_us > wake_end_us)) {
            wake_age_ms = static_cast<uint32_t>((preroll_end_us - wake_end_us) / 1000);
            const uint64_t start_us = (wake_end_us > WAKE_VERIFY_LOOKBACK_US) ?
                                      (wake_end_us - WAKE_VERIFY_LOOKBACK_US) : 0;
            const uint64_t span_us = preroll_end_us - start_us;
            total = static_cast<size_t>((span_us * 16000ULL * sizeof(int16_t)) / 1000000ULL);
            if (total > max_seed_bytes) {
                total = max_seed_bytes;
            }
        } else {
            total = std::min(available, max_verify_bytes);
        }
        total = std::min(total, available) & ~static_cast<size_t>(1U);
        if (total < MIN_PCM_BYTES) {
            return;
        }
        verify_bytes = total;

        const size_t start = (preroll_write_pos_ + PREROLL_RING_BYTES - total) % PREROLL_RING_BYTES;
        const size_t first = std::min(total, PREROLL_RING_BYTES - start);
        memcpy(pcm_buffer_, preroll_ring_ + start, first);
        if (first < total) {
            memcpy(pcm_buffer_ + first, preroll_ring_, total - first);
        }
    }
    pcm_length_ = total;
    wake_preroll_seed_bytes_ = verify_bytes;

    /* Scan the pre-roll so the VAD knows the wake word was already spoken.
     * Without this it waits for new speech, sees only the trailing silence,
     * and cancels the turn immediately. */
    constexpr size_t FRAME_BYTES = 320 * sizeof(int16_t); // 20 ms at 16 kHz
    size_t speech_frames = 0;
    for (size_t offset = 0; offset + FRAME_BYTES <= total; offset += FRAME_BYTES) {
        const uint32_t rms = frame_rms(pcm_buffer_ + offset, FRAME_BYTES);
        if (rms > max_rms_) {
            max_rms_ = rms;
        }
        if (rms >= SPEECH_RMS_THRESHOLD) {
            speech_frames++;
        }
    }
    record_ms_ = static_cast<uint32_t>(total / sizeof(int16_t) * 1000 / 16000);
    wake_preroll_seed_ms_ = record_ms_;
    preroll_speech_frames_ = static_cast<uint32_t>(speech_frames);
    /* The pre-roll usually contains the wake word and often the first part of
     * the command. Count that speech as the start of the turn, but pair it
     * with WAKE_COMMAND_GRACE_MS so a natural pause after "Hi Miku" does not
     * close the turn. A wake with no command is uploaded once; ASR returns
     * "Hi Miku" only, and the agent answers with a short "我在" and opens one
     * follow-up window instead of silently timing out. */
    constexpr uint32_t MIN_PREROLL_SPEECH_FRAMES = 15; // 300 ms of 20 ms frames
    if (speech_frames >= MIN_PREROLL_SPEECH_FRAMES) {
        speech_started_ = true;
        speech_ms_ = static_cast<uint32_t>(speech_frames) * 20;
        silence_ms_ = 0;
    } else {
        speech_started_ = false;
        speech_ms_ = 0;
    }
    pcm_start_ = 0;
    ESP_LOGI(
        TAG, "Pre-roll seeded: %u ms, verify=%u ms, kws_age=%u ms, speech_frames=%u, max rms %u",
        static_cast<unsigned>(record_ms_), static_cast<unsigned>(verify_bytes / 32),
        static_cast<unsigned>(wake_age_ms), static_cast<unsigned>(speech_frames),
        static_cast<unsigned>(max_rms_)
    );
}

void Deepseek::finalize_recording()
{
    if (!recording_.load()) {
        return;
    }
    recording_ = false;

    Event ev{};
    ev.generation = event_generation_.load();
    const size_t available_pcm = pcm_length_ - pcm_start_;
    if (speech_started_ && (speech_ms_ >= MIN_SPEECH_MS) && (available_pcm >= MIN_PCM_BYTES)) {
        ev.type = EventType::UtteranceReady;
    } else {
        ev.type = EventType::CancelRecording;
    }
    (void)xQueueSend(event_queue_, &ev, 0);
}

std::shared_ptr<deepseek::Client> Deepseek::get_client()
{
    std::lock_guard lock(client_mutex_);
    return client_;
}

void Deepseek::finish_turn()
{
    /* Keep a wake-started conversation open for follow-up turns. The session
     * ends only after the VAD silence timeout, then the local Hi Miku spotter
     * takes over again. Nothing is uploaded while no one is speaking. */
    vTaskDelay(pdMS_TO_TICKS(TTS_TAIL_MS));
    if (!running_.load() || interrupt_.load()) {
        conversation_active_ = false;
        awaiting_wake_ = true;
        wake_prompted_ = false;
        follow_up_turn_ = false;
        follow_up_from_command_ = false;
        local_kws_turn_ = false;
        wake_asr_verified_ = false;
        wake_verify_pending_ = false;
        kws_suppress_until_us_ = esp_timer_get_time() + KWS_SUPPRESS_AFTER_TURN_US;
        worker_busy_ = false;
        (void)set_listening(false);
        return;
    }

    conversation_active_ = true;
    awaiting_wake_ = false;
    wake_prompted_ = false;
    follow_up_turn_ = true;
    follow_up_from_command_ = true;
    local_kws_turn_ = false;
    worker_busy_ = false;
    ESP_LOGI(TAG, "Follow-up window open");
    begin_recording();
}

void Deepseek::discard_wake_candidate()
{
    /* The pre-roll ASR did not confirm "Hi Miku". Stop the local capture
     * without uploading it, invalidate any UtteranceReady/CancelRecording
     * event queued by the audio task during the verification request, and
     * return silently to wake-word standby. */
    wake_verify_pending_ = false;
    wake_asr_verified_ = false;
    recording_ = false;
    event_generation_++;
    if (event_queue_ != nullptr) {
        xQueueReset(event_queue_);
    }
    end_conversation("");
}

void Deepseek::end_conversation(const std::string &tts_text)
{
    recording_ = false;
    conversation_active_ = false;
    awaiting_wake_ = true;
    wake_prompted_ = false;
    follow_up_turn_ = false;
    follow_up_from_command_ = false;
    local_kws_turn_ = false;
    wake_asr_verified_ = false;
    wake_verify_pending_ = false;
    kws_suppress_until_us_ = esp_timer_get_time() + KWS_SUPPRESS_AFTER_TURN_US;
    playback_stop_ = true;
    if (miku_kws_ != nullptr) {
        miku_kws_->set_threshold(KWS_WAKE_THRESHOLD);
        miku_kws_->reset();
    }
    {
        /* Drop the previous utterance / TTS tail so the next wake's pre-roll
         * only contains the new "Hi Miku ..." audio. */
        std::lock_guard<std::mutex> lock(preroll_mutex_);
        preroll_write_pos_ = 0;
        preroll_total_ = 0;
        preroll_end_us_ = 0;
    }
    (void)set_listening(false);

    /* A new "Hi Miku" starts a fresh conversation. Keep history only within
     * the continuous follow-up window, not across explicit exits/timeouts. */
    auto client = get_client();
    if (client) {
        client->clear_history();
    }

    if (!tts_text.empty() && running_.load() && !interrupt_.load()) {
        play_tts(tts_text);
    }

    worker_busy_ = false;
    ESP_LOGI(TAG, "Conversation ended; waiting for local wake word");
}

bool Deepseek::handle_local_command(const std::string &text)
{
    const auto lower = to_lower_ascii(text);

    /* Time/date questions are the most common short commands. Answer them
     * locally so a one-line question does not wait for a cloud chat round
     * trip. The SAPI/GSV voice is still used, but the chat and tool-call
     * latency disappear. */
    const bool japanese_date = contains_any(
                                   text, {"日付", "何日", "今日は何日", "今日何日", "何曜日", "今日は何曜日"}
                               );
    const bool japanese_time = contains_any(
                                   text, {"今何時", "何時", "時間", "今の時間"}
                               );
    const bool chinese_date = contains_any(
                                  text, {"日期", "几号", "今天几号", "星期几", "今天星期几", "几月几号"}
                              );
    const bool chinese_time = contains_any(
                                  text, {"几点", "现在几点", "时间", "现在时间"}
                              );
    const bool english_date = contains_any(
                                  lower, {"what date", "today's date", "what day", "date is it"}
                              );
    const bool english_time = contains_any(
                                  lower, {"what time", "current time", "time is it"}
                              );
    const bool japanese_intent = japanese_date || japanese_time;
    const bool chinese_intent = chinese_date || chinese_time;
    const bool english_intent = english_date || english_time;
    if (japanese_intent || chinese_intent || english_intent) {
        const std::time_t now = std::time(nullptr);
        std::tm local = {};
        if ((now != static_cast<std::time_t>(-1)) && (localtime_r(&now, &local) != nullptr)) {
            static const char *const zh_week[] = {"日", "一", "二", "三", "四", "五", "六"};
            static const char *const ja_week[] = {"日", "月", "火", "水", "木", "金", "土"};
            static const char *const en_week[] = {
                "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"
            };
            static const char *const en_month[] = {
                "January", "February", "March", "April", "May", "June",
                "July", "August", "September", "October", "November", "December"
            };
            const int wday = (local.tm_wday >= 0 && local.tm_wday < 7) ? local.tm_wday : 0;
            const int mon = (local.tm_mon >= 0 && local.tm_mon < 12) ? local.tm_mon : 0;
            char reply[192];
            const bool want_date = japanese_date || chinese_date || english_date;
            const bool want_time = japanese_time || chinese_time || english_time;
            const bool full_answer = want_date && want_time;
            if (japanese_intent) {
                if (full_answer) {
                    std::snprintf(
                        reply, sizeof(reply), "今は%d月%d日%s曜日の%d時%d分だよ。",
                        local.tm_mon + 1, local.tm_mday, ja_week[wday], local.tm_hour, local.tm_min
                    );
                } else if (want_date) {
                    std::snprintf(
                        reply, sizeof(reply), "今日は%d月%d日%s曜日だよ。",
                        local.tm_mon + 1, local.tm_mday, ja_week[wday]
                    );
                } else {
                    std::snprintf(
                        reply, sizeof(reply), "今は%d時%d分だよ。",
                        local.tm_hour, local.tm_min
                    );
                }
            } else if (english_intent) {
                if (full_answer) {
                    std::snprintf(
                        reply, sizeof(reply), "It's %s, %s %d, %d:%02d.",
                        en_week[wday], en_month[mon], local.tm_mday, local.tm_hour, local.tm_min
                    );
                } else if (want_date) {
                    std::snprintf(
                        reply, sizeof(reply), "It's %s, %s %d.",
                        en_week[wday], en_month[mon], local.tm_mday
                    );
                } else {
                    std::snprintf(
                        reply, sizeof(reply), "It's %d:%02d.",
                        local.tm_hour, local.tm_min
                    );
                }
            } else {
                if (full_answer) {
                    std::snprintf(
                        reply, sizeof(reply), "现在是%d月%d日星期%s%d点%d分。",
                        local.tm_mon + 1, local.tm_mday, zh_week[wday], local.tm_hour, local.tm_min
                    );
                } else if (want_date) {
                    std::snprintf(
                        reply, sizeof(reply), "今天是%d月%d日星期%s。",
                        local.tm_mon + 1, local.tm_mday, zh_week[wday]
                    );
                } else {
                    std::snprintf(
                        reply, sizeof(reply), "现在是%d点%d分。",
                        local.tm_hour, local.tm_min
                    );
                }
            }
            ESP_LOGI(TAG, "Local time command '%s' -> %s", text.c_str(), reply);
            (void)set_agent_speaking_text(reply);
            play_tts(reply);
            return true;
        }
    }

    const bool volume_intent = contains_any(
                                   lower,
                                   {"音量", "声音", "大声", "小声", "大点声", "小点声", "响一点", "轻一点",
                                    "最大声", "最小声", "静音", "取消静音",
                                    "volume", "sound", "louder", "quieter", "mute", "unmute"}
                               );
    const bool brightness_intent = contains_any(lower, {"亮度", "屏幕", "brightness", "screen bright", "display"});
    if (!volume_intent && !brightness_intent) {
        return false;
    }

    int number = 0;
    const bool has_number = parse_percent(lower, number);
    const bool up = contains_any(
                        lower,
                        {"大", "高", "响", "亮一点", "亮一些", "调亮", "太暗",
                         "up", "louder", "increase", "raise", "brighter"}
                    );
    const bool down = contains_any(
                          lower,
                          {"小", "低", "轻", "暗一点", "暗一些", "调暗", "太亮",
                           "down", "quieter", "decrease", "lower", "dimmer"}
                      );
    const bool maximum = contains_any(lower, {"最大", "最响", "max", "maximum"});
    const bool minimum = contains_any(lower, {"最小", "最轻", "min", "minimum"});
    const bool mute = contains_any(lower, {"静音", "mute"});
    const bool unmute = contains_any(lower, {"取消静音", "unmute"});

    if (volume_intent) {
        int target = -1;
        if (mute && !unmute) {
            target = 0;
        } else if (unmute) {
            target = 50;
        } else if (maximum) {
            target = 100;
        } else if (minimum) {
            target = 5;
        } else if (has_number) {
            target = number;
        } else if (up || down) {
            int current = 50;
            auto current_result = service::helper::AudioPlayback::call_function_sync<double>(
                                      service::helper::AudioPlayback::FunctionId::GetVolume
                                  );
            if (current_result) {
                current = static_cast<int>(current_result.value());
            }
            target = std::clamp(current + (up ? 15 : -15), 0, 100);
        }
        if (target >= 0) {
            const std::string args = "{\"volume\":" + std::to_string(target) + "}";
            const auto result = device_tools_execute("set_volume", args.c_str());
            ESP_LOGI(TAG, "Local volume command '%s' -> %s", text.c_str(), result.c_str());
            const bool ok = result.find("\"ok\":true") != std::string::npos;
            const std::string confirmation = ok
                                             ? ("音量已调到" + std::to_string(target) + "%")
                                             : "音量设置失败";
            (void)set_agent_speaking_text(confirmation);
            play_tts(confirmation);
            return true;
        }
    }

    if (brightness_intent) {
        int target = -1;
        if (maximum) {
            target = 100;
        } else if (minimum) {
            target = 5;
        } else if (has_number) {
            target = number;
        } else if (up || down) {
            int current = 50;
            double output_id = 0.0;
            auto outputs = service::helper::Display::call_function_sync<boost::json::array>(
                               service::helper::Display::FunctionId::GetOutputs
                           );
            if (outputs) {
                const auto &array = outputs.value();
                if (!array.empty() && array.front().is_object()) {
                    const auto &first = array.front().as_object();
                    auto id_it = first.find("id");
                    if (id_it != first.end()) {
                        const auto &id_value = id_it->value();
                        if (id_value.is_int64()) {
                            output_id = static_cast<double>(id_value.as_int64());
                        } else if (id_value.is_uint64()) {
                            output_id = static_cast<double>(id_value.as_uint64());
                        } else if (id_value.is_double()) {
                            output_id = id_value.as_double();
                        }
                    }
                }
            }
            auto brightness = service::helper::Display::call_function_sync<double>(
                                  service::helper::Display::FunctionId::GetBacklightBrightness, output_id
                              );
            if (brightness) {
                current = static_cast<int>(brightness.value());
            }
            target = std::clamp(current + (up ? 15 : -15), 0, 100);
        }
        if (target >= 0) {
            const std::string args = "{\"brightness\":" + std::to_string(target) + "}";
            const auto result = device_tools_execute("set_brightness", args.c_str());
            ESP_LOGI(TAG, "Local brightness command '%s' -> %s", text.c_str(), result.c_str());
            const bool ok = result.find("\"ok\":true") != std::string::npos;
            const std::string confirmation = ok
                                             ? ("亮度已调到" + std::to_string(target) + "%")
                                             : "亮度设置失败";
            (void)set_agent_speaking_text(confirmation);
            play_tts(confirmation);
            return true;
        }
    }

    return false;
}

void Deepseek::process_utterance()
{
    worker_busy_ = true;
    wake_asr_verified_ = false;
    wake_verify_pending_ = false;
    if (interrupt_.load()) {
        /* Stop was pressed after finalize_recording() queued this event but
         * before the worker picked it up. Do not upload a cancelled turn. */
        end_conversation("");
        return;
    }
    (void)set_listening(false);
    turn_start_us_ = esp_timer_get_time();

    const size_t pcm_size = pcm_length_ - pcm_start_;
    const uint8_t *pcm = pcm_buffer_ + pcm_start_;
    ESP_LOGI(
        TAG, "Utterance ready: %u bytes, %u ms speech, max rms %u",
        static_cast<unsigned>(pcm_size), static_cast<unsigned>(speech_ms_),
        static_cast<unsigned>(max_rms_)
    );

    if (pcm_size < MIN_PCM_BYTES) {
        ESP_LOGW(TAG, "Utterance too short (%u bytes); returning to wake word",
                 static_cast<unsigned>(pcm_size));
        end_conversation("");
        return;
    }

    auto client = get_client();
    if (!client) {
        ESP_LOGE(TAG, "DeepSeek client is not available");
        (void)set_agent_speaking_text("PC 服务未连接，请检查 WiFi");
        end_conversation("");
        return;
    }

    client->clear_cancel();
    if (interrupt_.load()) {
        /* Stop raced the clear; never upload a cancelled turn. */
        ESP_LOGI(TAG, "Turn interrupted before ASR; returning to wake word");
        end_conversation("");
        return;
    }

    std::string text;
    std::string error;
    asr_start_us_ = esp_timer_get_time();
    bool asr_ok = false;
    for (int attempt = 0; attempt < NETWORK_RETRY_COUNT; attempt++) {
        if (client->transcribe(pcm, pcm_size, text, error)) {
            asr_ok = true;
            break;
        }
        if (!is_connect_failure(error) || (attempt + 1 >= NETWORK_RETRY_COUNT)) {
            break;
        }
        ESP_LOGW(
            TAG, "ASR network unavailable (%s); retry %d/%d in %u ms", error.c_str(),
            attempt + 1, NETWORK_RETRY_COUNT, NETWORK_RETRY_DELAY_MS
        );
        (void)set_agent_speaking_text("网络重连中，请稍候");
        for (uint32_t waited = 0; (waited < NETWORK_RETRY_DELAY_MS) && !interrupt_.load(); waited += 50) {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        if (interrupt_.load()) {
            ESP_LOGI(TAG, "Turn interrupted while waiting for network");
            end_conversation("");
            return;
        }
    }
    if (interrupt_.load()) {
        ESP_LOGI(TAG, "Turn interrupted during ASR; returning to wake word");
        end_conversation("");
        return;
    }
    if (!asr_ok) {
        ESP_LOGE(TAG, "ASR failed: %s", error.c_str());
        (void)set_agent_speaking_text("语音识别失败，请检查网络");
        end_conversation("");
        return;
    }
    asr_end_us_ = esp_timer_get_time();
    if (interrupt_.load()) {
        ESP_LOGI(TAG, "Turn interrupted after ASR; returning to wake word");
        end_conversation("");
        return;
    }

    ESP_LOGI(TAG, "ASR: %s", text.c_str());

    /* The local spotter is not trusted by itself: WakeStart already sent the
     * seeded pre-roll through ASR and required a strong wake-word phrase
     * before this utterance was allowed to continue. UI-initiated turns are
     * explicitly requested by the user and do not need a spoken wake word.
     * Do not require the full pre-roll+command transcript to repeat the wake
     * phrase, since Whisper can drop it once a longer command follows. */

    /* Keep the raw transcript so an empty ASR result (silence/noise after a
     * false KWS hit) is not mistaken for a wake-only turn. Only a non-empty
     * transcript that strips down to nothing is a real "Hi Miku" wake. */
    const std::string raw_text = text;
    text = strip_wake_word(std::move(text));
    if (text.empty()) {
        if (raw_text.empty()) {
            /* The PC agent returns an empty transcript for silence, noise and
             * filtered hallucinations. A local KWS false positive must not
             * produce "我在" and another listening window. */
            ESP_LOGI(TAG, "Empty ASR after wake; returning to wake word");
            end_conversation("");
            return;
        }
        /* In a follow-up window, an empty/filtered transcript means the
         * speaker had no usable command. If it contains a full wake phrase,
         * acknowledge it and keep the window open instead of silently ending;
         * otherwise return to the local spotter. */
        if (follow_up_turn_.load()) {
            if (has_strong_wake_word(raw_text)) {
                ESP_LOGI(TAG, "Wake word in follow-up; acknowledging and listening");
                (void)set_agent_speaking_text("我在听");
                play_wake_cue();
                if (interrupt_.load()) {
                    end_conversation("");
                    return;
                }
                conversation_active_ = true;
                awaiting_wake_ = false;
                follow_up_turn_ = true;
                follow_up_from_command_ = false;
                worker_busy_ = false;
                begin_recording();
                return;
            }
            ESP_LOGI(TAG, "No valid speech in follow-up; returning to wake word");
            end_conversation("");
            return;
        }
        /* On the wake-triggered turn the user may have said only "Hi Miku".
         * Answer with a short acknowledgement so the wake is audible, then
         * keep the microphone open once for the actual command. If this next
         * window is empty, the follow-up branch above ends the turn. */
        ESP_LOGI(TAG, "Only the wake word was recognized; listening for the command");
        (void)set_agent_speaking_text("我在听");
        play_wake_cue();
        if (interrupt_.load()) {
            end_conversation("");
            return;
        }
        conversation_active_ = true;
        awaiting_wake_ = false;
        follow_up_turn_ = true;
        follow_up_from_command_ = false;
        worker_busy_ = false;
        begin_recording();
        return;
    }

    (void)set_user_speaking_text(text);
    last_user_activity_us_ = esp_timer_get_time();
    /* A non-empty transcript is a real command from now on. If the chat
     * request loses Wi-Fi, keep the session in a command-origin follow-up so
     * the user can repeat instead of having to say "Hi Miku" again. */
    follow_up_from_command_ = true;

    /* Explicit exit intent must stop the session immediately instead of
     * opening another follow-up window. */
    if (is_exit_command(text)) {
        const std::string goodbye = contains_kana(text)
            ? "はい、さようなら"
            : (is_ascii_english(text) ? "Goodbye!" : "好的，再见");
        (void)set_agent_speaking_text(goodbye);
        end_conversation(goodbye);
        return;
    }

    /* Volume and brightness are handled locally so they work even if the
     * remote model decides not to call a tool. */
    if (handle_local_command(text)) {
        ESP_LOGI(
            TAG, "PERF local asr_ms=%llu total_ms=%llu",
            static_cast<unsigned long long>((asr_end_us_ - asr_start_us_) / 1000),
            static_cast<unsigned long long>((esp_timer_get_time() - turn_start_us_) / 1000)
        );
        finish_turn();
        return;
    }

    chat_start_us_ = esp_timer_get_time();
    std::string reply;
    bool chat_ok = false;
    for (int attempt = 0; attempt < NETWORK_RETRY_COUNT; attempt++) {
        if (client->chat(text, reply, error)) {
            chat_ok = true;
            break;
        }
        if (!is_connect_failure(error) || (attempt + 1 >= NETWORK_RETRY_COUNT)) {
            break;
        }
        ESP_LOGW(
            TAG, "Chat network unavailable (%s); retry %d/%d in %u ms", error.c_str(),
            attempt + 1, NETWORK_RETRY_COUNT, NETWORK_RETRY_DELAY_MS
        );
        (void)set_agent_speaking_text("网络重连中，请稍候");
        for (uint32_t waited = 0; (waited < NETWORK_RETRY_DELAY_MS) && !interrupt_.load(); waited += 50) {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        if (interrupt_.load()) {
            ESP_LOGI(TAG, "Turn interrupted while waiting for network");
            end_conversation("");
            return;
        }
    }
    if (interrupt_.load()) {
        ESP_LOGI(TAG, "Turn interrupted during chat; returning to wake word");
        end_conversation("");
        return;
    }
    if (!chat_ok) {
        ESP_LOGE(TAG, "Chat failed: %s", error.c_str());
        (void)set_agent_speaking_text("网络请求失败，请再说一次");
        if (conversation_active_.load() &&
                (esp_timer_get_time() - last_user_activity_us_.load() < SESSION_IDLE_TIMEOUT_US)) {
            /* Keep the session open; the user's command was valid, only the
             * network was down. Re-open the microphone without replaying the
             * pre-roll so they can repeat the question. */
            follow_up_turn_ = true;
            follow_up_from_command_ = true;
            worker_busy_ = false;
            begin_recording();
            return;
        }
        end_conversation("");
        return;
    }
    chat_end_us_ = esp_timer_get_time();
    if (interrupt_.load()) {
        ESP_LOGI(TAG, "Turn interrupted after chat; returning to wake word");
        end_conversation("");
        return;
    }

    ESP_LOGI(TAG, "Reply: %s", reply.c_str());
    (void)set_agent_speaking_text(reply);

    /* Sentence-level pipeline: synthesize the next sentence while the
     * previous one is still playing, so the first audio starts as early as
     * possible. After the reply, keep the explicit wake-started session open
     * for a short follow-up window. The user can ask a second question
     * without repeating "Hi Miku"; silence closes the session and returns to
     * the local spotter. */
    play_tts_pipelined(reply);

    const uint64_t now = esp_timer_get_time();
    const uint64_t first_audio = (first_audio_us_ != 0) ? first_audio_us_ : now;
    ESP_LOGI(
        TAG,
        "PERF turn vad_ms=%llu asr_ms=%llu chat_ms=%llu tts_ms=%llu first_audio_ms=%llu total_ms=%llu",
        static_cast<unsigned long long>((turn_start_us_ - wake_detected_us_) / 1000),
        static_cast<unsigned long long>((asr_end_us_ - asr_start_us_) / 1000),
        static_cast<unsigned long long>((chat_end_us_ - chat_start_us_) / 1000),
        static_cast<unsigned long long>(((first_audio_us_ != 0) ? (first_audio_us_ - tts_start_us_) : 0) / 1000),
        static_cast<unsigned long long>((first_audio - turn_start_us_) / 1000),
        static_cast<unsigned long long>((now - turn_start_us_) / 1000)
    );

    finish_turn();
}

void Deepseek::play_tts(const std::string &text)
{
    if (text.empty() || !running_.load()) {
        return;
    }
    /* Do not reset interrupt_ here: a wake word heard while the request was
     * still in flight should suppress this reply so the new utterance wins. */
    if (interrupt_.load()) {
        return;
    }

    auto client = get_client();
    if (!client) {
        ESP_LOGE(TAG, "Cannot synthesize speech without a PC client");
        return;
    }

    std::vector<uint8_t> pcm;
    std::string error;
    if (!client->synthesize(text, pcm, error)) {
        if (!interrupt_.load()) {
            ESP_LOGE(TAG, "PC TTS failed: %s", error.c_str());
        }
        return;
    }
    if (pcm.empty()) {
        return;
    }

    if (!set_speaking(true)) {
        ESP_LOGW(TAG, "Failed to mark speaking");
    }

    /* Feed in small chunks so a general "stop speaking" action can interrupt
     * long replies; each call waits for the decoder to finish that chunk. */
    constexpr size_t CHUNK_BYTES = 4096;
    for (size_t offset = 0; (offset < pcm.size()) && running_.load() && !interrupt_.load();
            offset += CHUNK_BYTES) {
        const size_t size = std::min(CHUNK_BYTES, pcm.size() - offset);
        if (first_audio_us_ == 0) {
            first_audio_us_ = esp_timer_get_time();
        }
        if (!feed_audio_decoder_data(pcm.data() + offset, size)) {
            ESP_LOGW(TAG, "Failed to feed PC TTS audio");
            break;
        }
    }

    if (running_.load() && !interrupt_.load()) {
        if (!wait_for_audio_playback_drained(5000)) {
            ESP_LOGW(TAG, "Timed out waiting for TTS playback to drain");
        }
    }
    (void)set_speaking(false);
}

std::vector<std::string> Deepseek::split_sentences(const std::string &text) const
{
    std::vector<std::string> sentences;
    std::string current;
    current.reserve(text.size());

    static constexpr const char *kStops[] = {
        "。", "！", "？", "；", "\n", ".", "!", "?", ";",
    };
    static constexpr const char *kSoftStops[] = {
        "，", ",", "、",
    };

    size_t i = 0;
    while (i < text.size()) {
        bool matched = false;
        for (const auto *stop : kStops) {
            const size_t length = std::strlen(stop);
            if (text.compare(i, length, stop) == 0) {
                current.append(stop);
                i += length;
                const size_t begin = current.find_first_not_of(" \t\r\n");
                const size_t end = current.find_last_not_of(" \t\r\n");
                if (begin != std::string::npos) {
                    sentences.push_back(current.substr(begin, end - begin + 1));
                }
                current.clear();
                matched = true;
                break;
            }
        }
        if (matched) {
            continue;
        }

        /* Do not split at commas. Separate TTS requests for short clauses
         * leave audible gaps between them (and the PC voice frontend rejects
         * some fragments such as "正好可以歇一歇。"). Keep the whole sentence
         * so the voice model can produce natural prosody; the 96-byte
         * fallback below still cuts very long replies into manageable chunks. */

        current.push_back(text[i]);
        ++i;

        /* Keep the first TTS request short. If a sentence has no hard stop,
         * split at the last comma once it gets long. */
        if (current.size() >= 96) {
            size_t cut = std::string::npos;
            for (const auto *soft : kSoftStops) {
                const size_t pos = current.rfind(soft);
                if ((pos != std::string::npos) &&
                        ((cut == std::string::npos) || (pos > cut))) {
                    cut = pos + std::strlen(soft);
                }
            }
            if (cut != std::string::npos) {
                sentences.push_back(current.substr(0, cut));
                current.erase(0, cut);
            }
        }
    }

    const size_t begin = current.find_first_not_of(" \t\r\n");
    if (begin != std::string::npos) {
        sentences.push_back(current.substr(begin));
    }

    /* A one- or two-character interjection (for example "诶？") still pays
     * the fixed TTS round-trip cost, but its audio is much shorter than the
     * time needed to synthesize the following sentence. The speaker therefore
     * falls silent between the two chunks, and the tiny first call delays the
     * real answer. Merge only such very short chunks into the next sentence.
     * Do not merge Japanese chunks: concatenating two Japanese sentences
     * without a pause can make the Miku model ramble (observed 17 s of audio
     * for a short greeting). Longer Chinese clauses still stay separate so
     * playback can start while the next sentence is synthesized. */
    constexpr size_t MIN_MERGE_BYTES = 12; // about 3 CJK characters
    std::vector<std::string> merged;
    merged.reserve(sentences.size());
    for (auto &sentence : sentences) {
        const bool can_merge =
            !merged.empty() && (merged.back().size() < MIN_MERGE_BYTES) &&
            !contains_kana(merged.back()) && !contains_kana(sentence);
        if (can_merge) {
            merged.back() += sentence;
        } else {
            merged.push_back(std::move(sentence));
        }
    }
    return merged;
}

void Deepseek::playback_task(void *arg)
{
    static_cast<Deepseek *>(arg)->playback_loop();
    vTaskDelete(nullptr);
}

void Deepseek::playback_loop()
{
    constexpr size_t CHUNK_BYTES = 4096;
    for (;;) {
        TtsChunk chunk{};
        if (xQueueReceive(tts_chunk_queue_, &chunk, portMAX_DELAY) != pdTRUE) {
            break;
        }
        if (chunk.end) {
            if (chunk.data != nullptr) {
                heap_caps_free(chunk.data);
            }
            break;
        }

        if (!interrupt_.load() && !playback_stop_.load() && running_.load()) {
            for (size_t offset = 0; offset < chunk.size; offset += CHUNK_BYTES) {
                if (interrupt_.load() || playback_stop_.load() || !running_.load()) {
                    break;
                }
                const size_t size = std::min(CHUNK_BYTES, chunk.size - offset);
                if (first_audio_us_ == 0) {
                    first_audio_us_ = esp_timer_get_time();
                }
                if (!feed_audio_decoder_data(chunk.data + offset, size)) {
                    ESP_LOGW(TAG, "Failed to feed PC TTS audio");
                    break;
                }
            }
        }

        if (chunk.data != nullptr) {
            heap_caps_free(chunk.data);
        }
    }
    xSemaphoreGive(playback_done_sem_);
}

void Deepseek::play_tts_pipelined(const std::string &text)
{
    if (text.empty() || !running_.load() || interrupt_.load()) {
        return;
    }
    auto client = get_client();
    if (!client) {
        ESP_LOGE(TAG, "Cannot synthesize speech without a PC client");
        return;
    }

    const auto sentences = split_sentences(text);
    if (sentences.empty()) {
        return;
    }

    tts_chunk_queue_ = xQueueCreate(3, sizeof(TtsChunk));
    playback_done_sem_ = xSemaphoreCreateBinary();
    if ((tts_chunk_queue_ == nullptr) || (playback_done_sem_ == nullptr)) {
        if (tts_chunk_queue_ != nullptr) {
            vQueueDelete(tts_chunk_queue_);
            tts_chunk_queue_ = nullptr;
        }
        if (playback_done_sem_ != nullptr) {
            vSemaphoreDelete(playback_done_sem_);
            playback_done_sem_ = nullptr;
        }
        play_tts(text);
        return;
    }

    playback_stop_ = false;
    first_audio_us_ = 0;
    tts_start_us_ = esp_timer_get_time();
    if (!set_speaking(true)) {
        ESP_LOGW(TAG, "Failed to mark speaking");
    }

    if (xTaskCreate(
                playback_task, "tts_play", 6144, this, 5, &playback_task_handle_
            ) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create TTS playback task");
        (void)set_speaking(false);
        vQueueDelete(tts_chunk_queue_);
        tts_chunk_queue_ = nullptr;
        vSemaphoreDelete(playback_done_sem_);
        playback_done_sem_ = nullptr;
        play_tts(text);
        return;
    }

    for (const auto &sentence : sentences) {
        if (interrupt_.load() || playback_stop_.load() || !running_.load()) {
            break;
        }
        std::vector<uint8_t> pcm;
        std::string error;
        if (!client->synthesize(sentence, pcm, error)) {
            if (interrupt_.load() || playback_stop_.load()) {
                break;
            }
            ESP_LOGW(TAG, "PC TTS failed for sentence: %s", error.c_str());
            continue;
        }
        if (pcm.empty()) {
            continue;
        }

        auto *data = static_cast<uint8_t *>(
                         heap_caps_malloc(pcm.size(), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
                     );
        if (data == nullptr) {
            ESP_LOGW(TAG, "Out of memory for TTS sentence (%u bytes)", static_cast<unsigned>(pcm.size()));
            continue;
        }
        memcpy(data, pcm.data(), pcm.size());

        TtsChunk chunk{};
        chunk.data = data;
        chunk.size = pcm.size();
        chunk.end = false;
        if (xQueueSend(tts_chunk_queue_, &chunk, pdMS_TO_TICKS(3000)) != pdTRUE) {
            ESP_LOGW(TAG, "TTS playback queue full; dropping sentence");
            heap_caps_free(data);
            break;
        }
    }

    TtsChunk end_chunk{};
    end_chunk.end = true;
    (void)xQueueSend(tts_chunk_queue_, &end_chunk, portMAX_DELAY);
    (void)xSemaphoreTake(playback_done_sem_, portMAX_DELAY);

    /* The playback task only queues chunks into the decoder. Wait until the
     * decoder has actually consumed the reply, otherwise finish_turn() opens
     * the follow-up microphone while the speaker is still talking and the
     * board transcribes its own TTS. */
    if (running_.load() && !interrupt_.load()) {
        if (!wait_for_audio_playback_drained(5000)) {
            ESP_LOGW(TAG, "Timed out waiting for TTS playback to drain");
        }
    }

    playback_task_handle_ = nullptr;
    vQueueDelete(tts_chunk_queue_);
    tts_chunk_queue_ = nullptr;
    vSemaphoreDelete(playback_done_sem_);
    playback_done_sem_ = nullptr;
    playback_stop_ = false;
    (void)set_speaking(false);
    if (miku_kws_ != nullptr) {
        miku_kws_->set_threshold(KWS_WAKE_THRESHOLD);
    }
}

#if BROOKESIA_AGENT_DEEPSEEK_ENABLE_AUTO_REGISTER
BROOKESIA_PLUGIN_REGISTER_SINGLETON(
    Base, Deepseek, Deepseek::get_instance().get_attributes().get_name(), Deepseek::get_instance()
);
BROOKESIA_PLUGIN_REGISTER_SINGLETON_WITH_SYMBOL(
    service::ServiceBase, Deepseek, Deepseek::get_instance().get_attributes().get_name(), Deepseek::get_instance(),
    BROOKESIA_AGENT_DEEPSEEK_PLUGIN_SYMBOL
);
#endif

} // namespace esp_brookesia::agent
