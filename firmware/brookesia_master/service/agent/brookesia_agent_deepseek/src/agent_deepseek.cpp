/*
 * SPDX-FileCopyrightText: 2025-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "brookesia/agent_deepseek/agent_deepseek.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <expected>
#include <string>
#include <utility>
#include <vector>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_tts.h"
#include "esp_tts_voice_xiaole.h"

extern "C" {
/* Embedded by target_add_binary_data() in CMakeLists.txt. */
extern const uint8_t _binary_esp_tts_voice_data_xiaole_dat_start[];
extern const uint8_t _binary_esp_tts_voice_data_xiaole_dat_end[];
}

#include "brookesia/lib_utils/function_guard.hpp"
#include "brookesia/lib_utils/plugin.hpp"
#include "brookesia/agent_manager/manager.hpp"
#include "brookesia/agent_deepseek/macro_configs.h"
#include "deepseek_client.hpp"

namespace esp_brookesia::agent {
namespace {

constexpr const char *TAG = "DeepSeek";

// 12 seconds of 16 kHz mono 16-bit PCM.
constexpr size_t RECORD_MAX_BYTES = 12 * 16000 * 2;
constexpr uint32_t SPEECH_RMS_THRESHOLD = 300;
constexpr uint32_t SILENCE_RMS_THRESHOLD = 200;
constexpr uint32_t SILENCE_MS = 800;
constexpr uint32_t MIN_SPEECH_MS = 200;
constexpr uint32_t MAX_RECORD_MS = 12000;
constexpr uint32_t NO_SPEECH_TIMEOUT_MS = 30000;
constexpr size_t MIN_PCM_BYTES = 16000 * 2 / 4; // 250 ms
constexpr size_t PRE_ROLL_BYTES = 16000 * 2 / 5; // 200 ms before speech

/* TLS handshake + cJSON + TTS playback share this stack. */
constexpr size_t WORKER_STACK = 24 * 1024;
constexpr UBaseType_t WORKER_PRIORITY = 5;
constexpr unsigned int TTS_SPEED = 3;
/* Spoken replies stay short even if the model ignores the prompt. The full
 * text is still shown in the UI; this only bounds local synthesis time. */
constexpr size_t MAX_TTS_CODEPOINTS = 90;
/* Let the speaker tail drain before reopening the microphone. */
constexpr uint32_t TTS_TAIL_MS = 350;

/* esp-tts xiaole has no "long" pause syllable. Its parser asserts instead of
 * returning an error when it sees sentence-ending punctuation such as the
 * full-width question mark, so keep only characters the voice set can speak:
 * CJK characters, digits, and the supported short-pause comma. */
void append_utf8(std::string &out, uint32_t codepoint)
{
    if (codepoint <= 0x7F) {
        out.push_back(static_cast<char>(codepoint));
    } else if (codepoint <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | (codepoint >> 6)));
        out.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
    } else if (codepoint <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | (codepoint >> 12)));
        out.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (codepoint >> 18)));
        out.push_back(static_cast<char>(0x80 | ((codepoint >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
    }
}

std::string sanitize_tts_text(const std::string &text)
{
    constexpr const char *SHORT_PAUSE = "\xEF\xBC\x8C"; // full-width comma

    std::string out;
    out.reserve(text.size());
    bool last_was_pause = false;
    size_t spoken_codepoints = 0;

    for (size_t i = 0; i < text.size();) {
        const auto first = static_cast<unsigned char>(text[i]);
        uint32_t codepoint = 0;
        size_t length = 0;
        if (first < 0x80) {
            codepoint = first;
            length = 1;
        } else if ((first & 0xE0) == 0xC0) {
            codepoint = first & 0x1F;
            length = 2;
        } else if ((first & 0xF0) == 0xE0) {
            codepoint = first & 0x0F;
            length = 3;
        } else if ((first & 0xF8) == 0xF0) {
            codepoint = first & 0x07;
            length = 4;
        } else {
            i++;
            continue;
        }

        if (i + length > text.size()) {
            break;
        }
        bool valid = true;
        for (size_t k = 1; k < length; k++) {
            const auto next = static_cast<unsigned char>(text[i + k]);
            if ((next & 0xC0) != 0x80) {
                valid = false;
                break;
            }
            codepoint = (codepoint << 6) | (next & 0x3F);
        }
        i += length;
        if (!valid) {
            continue;
        }

        if ((codepoint >= 0x4E00 && codepoint <= 0x9FFF) ||
                (codepoint >= 0x3400 && codepoint <= 0x4DBF) ||
                (codepoint >= '0' && codepoint <= '9')) {
            if (spoken_codepoints >= MAX_TTS_CODEPOINTS) {
                break;
            }
            append_utf8(out, codepoint);
            last_was_pause = false;
            spoken_codepoints++;
        } else if (codepoint == 0xFF0C || codepoint == 0x3001 ||
                   codepoint == 0x3002 || codepoint == 0xFF1F ||
                   codepoint == 0xFF01 || codepoint == 0xFF1B ||
                   codepoint == 0xFF1A || codepoint == '.' ||
                   codepoint == '?' || codepoint == '!' ||
                   codepoint == ';' || codepoint == ':') {
            if (!out.empty() && !last_was_pause) {
                out += SHORT_PAUSE;
                last_was_pause = true;
            }
        }
    }

    const size_t pause_len = std::strlen(SHORT_PAUSE);
    while (out.size() >= pause_len &&
            out.compare(out.size() - pause_len, pause_len, SHORT_PAUSE) == 0) {
        out.resize(out.size() - pause_len);
    }
    if (out.empty()) {
        out = "好的";
    }
    return out;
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

/* Wake words are matched in the ASR transcript. This keeps the board free of
 * a local WakeNet model, so the phrase can be changed on the PC/ASR side
 * without regenerating or reflashing the model partition. */
constexpr const char *WAKE_PHRASES[] = {
    "你好\xEF\xBC\x8C\xE7\xB1\xB3\xE5\xBA\x93", // 你好，米库
    "你好\xE7\xB1\xB3\xE5\xBA\x93",             // 你好米库
    "你好\xE7\xB1\xB3\xE5\x8F\xAF",             // 你好米可
    "你好\xE7\xB1\xB3\xE9\x85\xB7",             // 你好米酷
    "\xE5\x97\xA8\xEF\xBC\x8C\xE7\xB1\xB3\xE5\xBA\x93", // 嗨，米库
    "\xE5\x97\xA8\xE7\xB1\xB3\xE5\xBA\x93",     // 嗨米库
    "\xE5\x97\xA8\xE7\xB1\xB3\xE5\x8F\xAF",     // 嗨米可
    "\xE5\x97\xA8\xE7\xB1\xB3\xE9\x85\xB7",     // 嗨米酷
    "\xE6\xB5\xB7\xE7\xB1\xB3\xE5\xBA\x93",     // 海米库
    "\xE6\xB5\xB7\xE7\xB1\xB3\xE5\x8F\xAF",     // 海米可
    "\xE6\xB5\xB7\xE7\xB1\xB3\xE9\x85\xB7",     // 海米酷
    "hi miku",
    "hi, miku",
    "hi , miku",
    "hi,miku",
    "hi\xEF\xBC\x8Cmiku",                        // hi，miku
    "hey miku",
    "hello miku",
    "hi mic",
    "hi mick",
    "hi mike",
    "hi micu",
    "hi mik",
    "hi miqoo",
    "hi, miqoo",
    "hi mikoo",
    "hi, mikoo",
    /* DeepSeek ASR often hears the English wake phrase as the phone brand
     * "iQOO"; accept it so the user is not stuck on an ASR quirk. */
    "iqoo",
    "i q o o",
    "iqoo你好",
    "iqoo\xEF\xBC\x8C你好",
    /* Compatibility alias: the old WakeNet phrase often appears in ASR
     * results even when the user says the new phrase. */
    "hi esp",
    "hi,esp",
    "hi\xEF\xBC\x8C" "esp",
};

constexpr const char *STANDALONE_WAKE_WORDS[] = {
    "\xE7\xB1\xB3\xE5\xBA\x93", // 米库
    "\xE7\xB1\xB3\xE5\x8F\xAF", // 米可
    "\xE7\xB1\xB3\xE9\x85\xB7", // 米酷
    "miku",
};

constexpr const char *TRIM_PUNCT[] = {
    "\xEF\xBC\x8C", // ，
    "\xE3\x80\x82", // 。
    "\xEF\xBC\x81", // ！
    "\xEF\xBC\x9F", // ？
    "\xE3\x80\x81", // 、
    "\xEF\xBC\x9B", // ；
    "\xEF\xBC\x9A", // ：
    "\xE2\x80\x9C", // “
    "\xE2\x80\x9D", // ”
};

bool is_ascii_trim(char c)
{
    return (c == ' ') || (c == '\t') || (c == '\n') || (c == '\r') ||
           (c == ',') || (c == '.') || (c == '!') || (c == '?') ||
           (c == ';') || (c == ':') || (c == '"') || (c == '\'');
}

size_t punct_len_at(const std::string &text, size_t index)
{
    for (const char *punct : TRIM_PUNCT) {
        const size_t length = std::strlen(punct);
        if ((index + length <= text.size()) && (text.compare(index, length, punct) == 0)) {
            return length;
        }
    }
    return 0;
}

std::string trim_wake_text(const std::string &text)
{
    size_t begin = 0;
    while (begin < text.size()) {
        if (is_ascii_trim(text[begin])) {
            begin++;
            continue;
        }
        const size_t length = punct_len_at(text, begin);
        if (length == 0) {
            break;
        }
        begin += length;
    }

    size_t end = text.size();
    while (end > begin) {
        if (is_ascii_trim(text[end - 1])) {
            end--;
            continue;
        }
        bool removed = false;
        for (const char *punct : TRIM_PUNCT) {
            const size_t length = std::strlen(punct);
            if ((end >= begin + length) && (text.compare(end - length, length, punct) == 0)) {
                end -= length;
                removed = true;
                break;
            }
        }
        if (!removed) {
            break;
        }
    }
    return text.substr(begin, end - begin);
}

std::string lower_ascii_copy(const std::string &text)
{
    std::string out = text;
    for (char &c : out) {
        if ((c >= 'A') && (c <= 'Z')) {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return out;
}

size_t find_wake_phrase(const std::string &lower, size_t &length)
{
    for (const char *phrase : WAKE_PHRASES) {
        const size_t pos = lower.find(phrase);
        if (pos != std::string::npos) {
            length = std::strlen(phrase);
            return pos;
        }
    }

    /* A bare "米库"/"miku" only wakes when it is the first thing the user
     * says, so "播放米库的歌" is not mistaken for a wake word. */
    const std::string trimmed = trim_wake_text(lower);
    const size_t offset = lower.find(trimmed);
    if (offset == std::string::npos) {
        return std::string::npos;
    }
    for (const char *word : STANDALONE_WAKE_WORDS) {
        const size_t word_len = std::strlen(word);
        if ((trimmed.size() >= word_len) && (trimmed.compare(0, word_len, word) == 0)) {
            length = word_len;
            return offset;
        }
    }
    return std::string::npos;
}

bool contains_wake_phrase(const std::string &text)
{
    size_t length = 0;
    return find_wake_phrase(lower_ascii_copy(text), length) != std::string::npos;
}

std::string strip_wake_phrase(const std::string &text)
{
    const std::string lower = lower_ascii_copy(text);
    size_t length = 0;
    const size_t pos = find_wake_phrase(lower, length);
    if (pos == std::string::npos) {
        return trim_wake_text(text);
    }
    std::string out = text;
    out.erase(pos, length);
    return trim_wake_text(out);
}

} // namespace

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

    /* The board is a thin shell: ASR, chat and TTS all run on the PC agent.
     * Keep the local esp-tts blob linked for now, but never initialize it;
     * the PC voice is the only playback path. */
    ESP_LOGI(TAG, "Voice output is rendered by the PC agent (/v1/tts)");

    return true;
}

bool Deepseek::init_tts()
{
    if (tts_ != nullptr) {
        return true;
    }

    const size_t tts_data_size = static_cast<size_t>(
                                     _binary_esp_tts_voice_data_xiaole_dat_end -
                                     _binary_esp_tts_voice_data_xiaole_dat_start
                                 );
    if (tts_data_ == nullptr) {
        /* The voice template only carries the syllable table. The actual
         * syllable audio is in the embedded .dat blob. Copy it to PSRAM so the
         * TTS engine reads aligned, fast memory instead of flash-mapped rodata. */
        tts_data_ = static_cast<uint8_t *>(
                        heap_caps_malloc(tts_data_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
                    );
        if (tts_data_ == nullptr) {
            ESP_LOGE(TAG, "Failed to allocate %u bytes for TTS voice data", static_cast<unsigned>(tts_data_size));
            return false;
        }
        memcpy(tts_data_, _binary_esp_tts_voice_data_xiaole_dat_start, tts_data_size);
    }
    if (tts_voice_ == nullptr) {
        tts_voice_ = esp_tts_voice_set_init(&esp_tts_voice_xiaole, tts_data_);
        if (tts_voice_ == nullptr) {
            ESP_LOGE(TAG, "Failed to init esp-tts voice set");
            return false;
        }
        ESP_LOGI(TAG, "Loaded TTS voice data (%u bytes)", static_cast<unsigned>(tts_data_size));
    }

    if (tts_ == nullptr) {
        tts_ = esp_tts_create(static_cast<esp_tts_voice_t *>(tts_voice_));
        if (tts_ == nullptr) {
            ESP_LOGE(TAG, "Failed to create esp-tts handle");
            return false;
        }
    }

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
    interrupt_ = false;
    /* The PC already has the audio; requiring the cloud ASR to hear "Hi Miku"
     * correctly is the least reliable part of the chain. Open the conversation
     * as soon as the app starts, and keep the explicit touch/wake paths as
     * secondary triggers. */
    conversation_active_ = true;
    follow_up_turn_ = false;
    awaiting_wake_ = false;
    running_ = true;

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
    ESP_LOGI(TAG, "Started, conversation open; speak now");
    begin_recording();

    return true;
}

void Deepseek::on_shutdown()
{
    running_ = false;
    recording_ = false;
    interrupt_ = true;
    conversation_active_ = false;
    follow_up_turn_ = false;
    awaiting_wake_ = true;

    if (event_queue_ != nullptr) {
        xQueueReset(event_queue_);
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
    follow_up_turn_ = false;
    awaiting_wake_ = true;
    trigger_general_event(GeneralEvent::Slept);
    return true;
}

bool Deepseek::on_wakeup()
{
    trigger_general_event(GeneralEvent::Awake);
    if (running_.load()) {
        /* A manual WakeUp is also used by the on-screen "start" fallback, so
         * treat it as an explicit conversation start rather than another
         * wait-for-wake transition. */
        awaiting_wake_ = false;
        conversation_active_ = true;
        follow_up_turn_ = false;
        begin_recording();
    }
    return true;
}

bool Deepseek::on_interrupt_speaking()
{
    interrupt_ = true;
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
    (void)xQueueSend(event_queue_, &ev, 0);
}

bool Deepseek::on_encoder_data_ready(const uint8_t *data, size_t data_size)
{
    if (!running_.load() || !recording_.load() || (data == nullptr) || (data_size < sizeof(int16_t))) {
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
    if (rms >= SPEECH_RMS_THRESHOLD) {
        if (!speech_started_) {
            const size_t frame_start = (pcm_length_ >= copy_size) ? (pcm_length_ - copy_size) : 0;
            pcm_start_ = (frame_start > PRE_ROLL_BYTES) ? (frame_start - PRE_ROLL_BYTES) : 0;
            ESP_LOGI(TAG, "Speech detected: rms=%u", static_cast<unsigned>(rms));
        }
        speech_started_ = true;
        speech_ms_ += frame_ms;
        silence_ms_ = 0;
    } else if (speech_started_ && (rms < SILENCE_RMS_THRESHOLD)) {
        silence_ms_ += frame_ms;
    }

    const size_t available_pcm = pcm_length_ - pcm_start_;
    const bool end_of_speech = speech_started_ && (silence_ms_ >= SILENCE_MS);
    /* While waiting for the wake phrase, just let the 12 s recording buffer
     * cycle; there is no need to wake the worker for silence. After a reply,
     * the shorter no-speech timeout closes the follow-up window. */
    const bool idle_timeout = !speech_started_ && !awaiting_wake_.load() &&
                              (record_ms_ >= NO_SPEECH_TIMEOUT_MS);
    const bool timed_out = (record_ms_ >= MAX_RECORD_MS) || idle_timeout;
    const bool buffer_full = (pcm_length_ >= RECORD_MAX_BYTES);
    if (!end_of_speech && !timed_out && !buffer_full) {
        return true;
    }

    recording_ = false;
    follow_up_turn_ = false;

    Event ev{};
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
    return true;
}

bool Deepseek::reset_data()
{
    data_info_ = DeepseekInfo{};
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
        if (xQueueReceive(event_queue_, &event, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        if (!running_.load()) {
            continue;
        }

        switch (event.type) {
        case EventType::WakeStart:
            if (!recording_.load() && !worker_busy_.load()) {
                conversation_active_ = true;
                follow_up_turn_ = false;
                begin_recording();
            }
            break;
        case EventType::WakeEnd:
            /* For the first turn the AFE WakeEnd can mark the end of the
             * command. Follow-up turns are ended by the local VAD in
             * on_encoder_data_ready(), so a stale WakeEnd must not cut them. */
            if (recording_.load() && !follow_up_turn_.load()) {
                finalize_recording();
            }
            break;
        case EventType::UtteranceReady:
            process_utterance();
            break;
        case EventType::CancelRecording:
            /* Keep the conversation open across silence. The UI already opens
             * the assistant directly, and the cloud ASR is not reliable enough
             * to gate every turn on an English wake phrase. */
            conversation_active_ = true;
            awaiting_wake_ = false;
            follow_up_turn_ = false;
            if (!recording_.load()) {
                ESP_LOGI(TAG, "Conversation window reopened");
                if (running_.load()) {
                    begin_recording();
                }
            }
            break;
        }
    }
}

void Deepseek::begin_recording()
{
    pcm_length_ = 0;
    pcm_start_ = 0;
    record_ms_ = 0;
    speech_ms_ = 0;
    silence_ms_ = 0;
    max_rms_ = 0;
    speech_started_ = false;
    interrupt_ = false;
    recording_ = true;

    (void)set_listening(true);
    ESP_LOGI(TAG, "Recording started (listening=%d)", is_listening());
}

void Deepseek::finalize_recording()
{
    if (!recording_.load()) {
        return;
    }
    recording_ = false;

    Event ev{};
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

void Deepseek::maybe_start_follow_up()
{
    worker_busy_ = false;

    if (!running_.load() || interrupt_.load()) {
        return;
    }

    /* Half-duplex playback: wait for the speaker tail before listening again. */
    vTaskDelay(pdMS_TO_TICKS(TTS_TAIL_MS));
    if (!running_.load() || interrupt_.load() || recording_.load()) {
        return;
    }

    if (awaiting_wake_.load()) {
        ESP_LOGI(TAG, "Listening for wake phrase (Hi Miku)");
    } else {
        ESP_LOGI(TAG, "Follow-up window open");
    }
    follow_up_turn_ = true;
    begin_recording();
}

void Deepseek::process_utterance()
{
    worker_busy_ = true;
    (void)set_listening(false);

    const size_t pcm_size = pcm_length_ - pcm_start_;
    const uint8_t *pcm = pcm_buffer_ + pcm_start_;
    ESP_LOGI(
        TAG, "Utterance ready: %u bytes, %u ms speech, max rms %u",
        static_cast<unsigned>(pcm_size), static_cast<unsigned>(speech_ms_),
        static_cast<unsigned>(max_rms_)
    );

    if (pcm_size < MIN_PCM_BYTES) {
        conversation_active_ = false;
        worker_busy_ = false;
        return;
    }

    auto client = get_client();
    if (!client) {
        ESP_LOGE(TAG, "DeepSeek client is not available");
        conversation_active_ = false;
        worker_busy_ = false;
        return;
    }

    std::string text;
    std::string error;
    if (!client->transcribe(pcm, pcm_size, text, error)) {
        ESP_LOGE(TAG, "ASR failed: %s", error.c_str());
        if (!awaiting_wake_.load()) {
            (void)set_agent_speaking_text("语音识别失败");
            play_tts("语音识别失败，请再说一次");
        }
        maybe_start_follow_up();
        return;
    }

    ESP_LOGI(TAG, "ASR: %s", text.c_str());

    if (awaiting_wake_.load()) {
        if (!contains_wake_phrase(text)) {
            ESP_LOGI(TAG, "Ignoring utterance: wake phrase not found");
            maybe_start_follow_up();
            return;
        }

        awaiting_wake_ = false;
        conversation_active_ = true;
        const std::string command = strip_wake_phrase(text);
        if (command.empty()) {
            ESP_LOGI(TAG, "Wake phrase detected");
            (void)set_user_speaking_text("Hi Miku");
            (void)set_agent_speaking_text("我在");
            play_tts("我在");
            maybe_start_follow_up();
            return;
        }
        text = command;
        ESP_LOGI(TAG, "Wake command: %s", text.c_str());
    }

    if (text.empty()) {
        maybe_start_follow_up();
        return;
    }

    (void)set_user_speaking_text(text);

    std::string reply;
    if (!client->chat(text, reply, error)) {
        ESP_LOGE(TAG, "Chat failed: %s", error.c_str());
        (void)set_agent_speaking_text("网络请求失败");
        play_tts("网络请求失败，请稍后再试");
        maybe_start_follow_up();
        return;
    }

    ESP_LOGI(TAG, "Reply: %s", reply.c_str());
    (void)set_agent_speaking_text(reply);
    play_tts(reply);

    maybe_start_follow_up();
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
        ESP_LOGE(TAG, "PC TTS failed: %s", error.c_str());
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
        if (!feed_audio_decoder_data(pcm.data() + offset, size)) {
            ESP_LOGW(TAG, "Failed to feed PC TTS audio");
            break;
        }
    }

    (void)set_speaking(false);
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
