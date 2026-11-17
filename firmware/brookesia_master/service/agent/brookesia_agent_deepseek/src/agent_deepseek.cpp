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
constexpr uint32_t SPEECH_RMS_THRESHOLD = 520;
constexpr uint32_t SILENCE_RMS_THRESHOLD = 430;
constexpr uint32_t SILENCE_MS = 800;
constexpr uint32_t MIN_SPEECH_MS = 300;
constexpr uint32_t MAX_RECORD_MS = 12000;
constexpr uint32_t NO_SPEECH_TIMEOUT_MS = 8000;
constexpr size_t MIN_PCM_BYTES = 16000 * 2 / 4; // 250 ms

/* TLS handshake + cJSON + TTS playback share this stack. */
constexpr size_t WORKER_STACK = 24 * 1024;
constexpr UBaseType_t WORKER_PRIORITY = 5;
constexpr unsigned int TTS_SPEED = 3;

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

    /* Load the voice data at service init so the boot log proves the embedded
     * blob, voice template and TTS engine all agree. Failure here is logged
     * but not fatal: chat still works, and on_activate() retries. */
    if (!init_tts()) {
        ESP_LOGE(TAG, "TTS initialization failed (will retry on activate)");
    }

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

        /* One-shot self test: synthesize a short phrase and pull the first PCM
         * chunk. No decoder is running yet, so this only exercises the parser. */
        if (esp_tts_parse_chinese(tts_, "你好")) {
            int len = 0;
            (void)esp_tts_stream_play(tts_, &len, TTS_SPEED);
            ESP_LOGI(TAG, "TTS self-test produced %d samples", len);
        } else {
            ESP_LOGW(TAG, "TTS self-test parse failed");
        }
        esp_tts_stream_reset(tts_);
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

    if (!init_tts()) {
        ESP_LOGE(TAG, "TTS unavailable");
        return false;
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
    running_ = true;

    trigger_general_event(GeneralEvent::Started);
    ESP_LOGI(TAG, "Started, waiting for wake word");

    return true;
}

void Deepseek::on_shutdown()
{
    running_ = false;
    recording_ = false;
    interrupt_ = true;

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
    trigger_general_event(GeneralEvent::Slept);
    return true;
}

bool Deepseek::on_wakeup()
{
    trigger_general_event(GeneralEvent::Awake);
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
        speech_started_ = true;
        speech_ms_ += frame_ms;
        silence_ms_ = 0;
    } else if (speech_started_ && (rms < SILENCE_RMS_THRESHOLD)) {
        silence_ms_ += frame_ms;
    }

    const bool end_of_speech = speech_started_ && (silence_ms_ >= SILENCE_MS);
    const bool timed_out = (record_ms_ >= MAX_RECORD_MS) ||
                           (!speech_started_ && (record_ms_ >= NO_SPEECH_TIMEOUT_MS));
    const bool buffer_full = (pcm_length_ >= RECORD_MAX_BYTES);
    if (!end_of_speech && !timed_out && !buffer_full) {
        return true;
    }

    recording_ = false;

    Event ev{};
    if (speech_started_ && (speech_ms_ >= MIN_SPEECH_MS) && (pcm_length_ >= MIN_PCM_BYTES)) {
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
                begin_recording();
            }
            break;
        case EventType::WakeEnd:
            if (recording_.load()) {
                finalize_recording();
            }
            break;
        case EventType::UtteranceReady:
            process_utterance();
            break;
        case EventType::CancelRecording:
            if (!recording_.load()) {
                ESP_LOGI(
                    TAG, "No usable speech (max rms %u, speech %u ms, total %u ms)",
                    static_cast<unsigned>(max_rms_), static_cast<unsigned>(speech_ms_),
                    static_cast<unsigned>(record_ms_)
                );
                (void)set_listening(false);
            }
            break;
        }
    }
}

void Deepseek::begin_recording()
{
    pcm_length_ = 0;
    record_ms_ = 0;
    speech_ms_ = 0;
    silence_ms_ = 0;
    max_rms_ = 0;
    speech_started_ = false;
    interrupt_ = false;
    recording_ = true;

    (void)set_listening(true);
    ESP_LOGI(TAG, "Recording started");
}

void Deepseek::finalize_recording()
{
    if (!recording_.load()) {
        return;
    }
    recording_ = false;

    Event ev{};
    if (speech_started_ && (speech_ms_ >= MIN_SPEECH_MS) && (pcm_length_ >= MIN_PCM_BYTES)) {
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

void Deepseek::process_utterance()
{
    worker_busy_ = true;
    (void)set_listening(false);

    const size_t pcm_size = pcm_length_;
    ESP_LOGI(
        TAG, "Utterance ready: %u bytes, %u ms speech, max rms %u",
        static_cast<unsigned>(pcm_size), static_cast<unsigned>(speech_ms_),
        static_cast<unsigned>(max_rms_)
    );

    if (pcm_size < MIN_PCM_BYTES) {
        worker_busy_ = false;
        return;
    }

    auto client = get_client();
    if (!client) {
        ESP_LOGE(TAG, "DeepSeek client is not available");
        worker_busy_ = false;
        return;
    }

    std::string text;
    std::string error;
    if (!client->transcribe(pcm_buffer_, pcm_size, text, error)) {
        ESP_LOGE(TAG, "ASR failed: %s", error.c_str());
        (void)set_agent_speaking_text("语音识别失败");
        play_tts("语音识别失败，请再说一次");
        worker_busy_ = false;
        return;
    }

    ESP_LOGI(TAG, "ASR: %s", text.c_str());
    (void)set_user_speaking_text(text);

    std::string reply;
    if (!client->chat(text, reply, error)) {
        ESP_LOGE(TAG, "Chat failed: %s", error.c_str());
        (void)set_agent_speaking_text("网络请求失败");
        play_tts("网络请求失败，请稍后再试");
        worker_busy_ = false;
        return;
    }

    ESP_LOGI(TAG, "Reply: %s", reply.c_str());
    (void)set_agent_speaking_text(reply);
    play_tts(reply);

    worker_busy_ = false;
}

void Deepseek::play_tts(const std::string &text)
{
    if ((tts_ == nullptr) || text.empty() || !running_.load()) {
        return;
    }
    /* Do not reset interrupt_ here: a wake word heard while the request was
     * still in flight should suppress this reply so the new utterance wins. */
    if (interrupt_.load()) {
        return;
    }

    if (!esp_tts_parse_chinese(tts_, text.c_str())) {
        ESP_LOGW(TAG, "Failed to parse text for TTS");
        return;
    }

    if (!set_speaking(true)) {
        ESP_LOGW(TAG, "Failed to mark speaking");
    }

    int length = 0;
    while (running_.load() && !interrupt_.load()) {
        short *pcm = esp_tts_stream_play(tts_, &length, TTS_SPEED);
        if ((pcm == nullptr) || (length <= 0)) {
            break;
        }
        if (!feed_audio_decoder_data(
                    reinterpret_cast<const uint8_t *>(pcm), static_cast<size_t>(length) * sizeof(short)
                )) {
            ESP_LOGW(TAG, "Failed to feed TTS audio");
            break;
        }
    }

    esp_tts_stream_reset(tts_);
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
