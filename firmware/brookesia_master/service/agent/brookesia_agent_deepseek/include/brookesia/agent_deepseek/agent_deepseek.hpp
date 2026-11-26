/*
 * SPDX-FileCopyrightText: 2025-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "brookesia/service_helper/agent/deepseek.hpp"
#include "brookesia/agent_manager/base.hpp"
#include "brookesia/agent_deepseek/macro_configs.h"

namespace esp_brookesia::agent {

namespace deepseek {
class Client;
}

using DeepseekInfo = service::helper::Deepseek::Info;

/**
 * @brief Turn-based DeepSeek voice agent with PC-side TTS playback.
 *
 * The board is a thin audio/UI shell: it records locally, uploads the WAV to
 * the PC agent for ASR, runs the tool-enabled chat completion through the PC
 * proxy, and asks the PC to synthesize the reply. Wake-word detection is done
 * from the ASR transcript, so no local WakeNet model is required.
 */
class Deepseek: public Base {
public:
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////// The following are the agent specific attributes /////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
    /**
     * @brief Default metadata advertised by the DeepSeek agent.
     */
    inline static const AgentAttributes DEFAULT_AGENT_ATTRIBUTES{
        .name = service::helper::Deepseek::get_name().data(),
        .operation_timeout = {
            .start = 10000,
        },
        .support_general_functions = {
            service::helper::AgentManager::AgentGeneralFunction::InterruptSpeaking,
        },
        .support_general_events = {
            service::helper::AgentManager::AgentGeneralEvent::SpeakingStatusChanged,
            service::helper::AgentManager::AgentGeneralEvent::ListeningStatusChanged,
            service::helper::AgentManager::AgentGeneralEvent::AgentSpeakingTextGot,
            service::helper::AgentManager::AgentGeneralEvent::UserSpeakingTextGot,
        },
        // The system SNTP service syncs the clock at boot. Keeping this false
        // lets the app activate the agent immediately, like the OpenAI agent.
        .require_time_sync = false,
    };

    /**
     * @brief PCM in/out audio pipeline used by the turn-based agent.
     */
    static constexpr AudioConfig DEFAULT_AUDIO_CONFIG{
        .encoder = {
            .type = service::helper::Audio::CodecFormat::PCM,
            .general = {
                .channels = 1,
                .sample_bits = 16,
                .sample_rate = 16000,
                .frame_duration = 60,
            },
            .fetch_data_size = 2048,
            .enable_afe = true,
            .afe_wake_start_timeout_ms = 20000,
            /* Disable the AFE's own end-of-wake timer. Otherwise it can fire
             * in the middle of a follow-up turn (it is not reset by each
             * recording). The agent closes the session itself after 20 s of
             * VAD silence, and WakeNet still detects the next wake word. */
            .afe_wake_end_timeout_ms = 0,
        },
        .decoder = {
            .type = service::helper::Audio::CodecFormat::PCM,
            .general = {
                .channels = 1,
                .sample_bits = 16,
                .sample_rate = 16000,
                .frame_duration = 60,
            },
        }
    };

    /**
     * @brief Get the singleton DeepSeek agent instance.
     *
     * @return Deepseek& Singleton instance.
     */
    static Deepseek &get_instance()
    {
        static Deepseek instance;
        return instance;
    }

private:
    static std::string get_component_version();

    Deepseek()
        : Base(
              DEFAULT_AGENT_ATTRIBUTES,
              get_component_version(),
              DEFAULT_AUDIO_CONFIG
          )
    {
    }
    ~Deepseek() = default;

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
///////////// The following are the general interfaces which are inherited from the service::ServiceBase class /////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
    bool on_init() override;

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
///////////// The following are the general interfaces which are inherited from the Base class ////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
    bool on_activate() override;
    bool on_startup() override;
    void on_shutdown() override;
    bool on_sleep() override;
    bool on_wakeup() override;
    bool on_interrupt_speaking() override;

    void on_afe_event(service::dataflow::AudioAfeEvent event) override;
    bool on_encoder_data_ready(const uint8_t *data, size_t data_size) override;
    bool set_info(const boost::json::object &info) override;
    bool reset_data() override;

    std::vector<service::FunctionSchema> get_function_schemas() override
    {
        return {};
    }
    std::vector<service::EventSchema> get_event_schemas() override
    {
        return {};
    }
    service::ServiceBase::FunctionHandlerMap get_function_handlers() override
    {
        return {};
    }

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
/////////////////////// The following are the agent specific interfaces ////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
    enum class EventType : uint8_t {
        WakeStart,
        WakeEnd,
        UtteranceReady,
        CancelRecording,
    };

    struct Event {
        EventType type;
    };

    bool validate_info(DeepseekInfo &info);
    bool init_tts();
    bool ensure_worker();
    void begin_recording();
    void finalize_recording();
    void process_utterance();
    void finish_turn();
    void play_tts(const std::string &text);
    void reset_recording_state();
    std::shared_ptr<deepseek::Client> get_client();

    static void worker_task(void *arg);
    void worker_loop();

    DeepseekInfo data_info_;

    QueueHandle_t event_queue_ = nullptr;
    TaskHandle_t worker_task_ = nullptr;
    std::atomic<bool> running_{false};
    std::atomic<bool> recording_{false};
    std::atomic<bool> interrupt_{false};
    std::atomic<bool> worker_busy_{false};
    /* One local WakeNet detection opens a single command turn. After the
     * reply, the agent returns to local wake-word detection and stops
     * uploading audio. */
    std::atomic<bool> conversation_active_{false};
    /* True while only the on-board WakeNet is active. Cloud ASR is never
     * reached in this state. */
    std::atomic<bool> awaiting_wake_{true};
    /* A local wake word with no command gets one "我在" prompt and a short
     * follow-up command window. This is not a background conversation. */
    std::atomic<bool> wake_prompted_{false};
    /* True while a wake-started conversation is accepting follow-up turns.
     * It ends after a period of silence, returning to local WakeNet. */
    std::atomic<bool> follow_up_turn_{false};

    uint8_t *pcm_buffer_ = nullptr;
    size_t pcm_length_ = 0;
    size_t pcm_start_ = 0;
    uint32_t record_ms_ = 0;
    uint32_t speech_ms_ = 0;
    uint32_t silence_ms_ = 0;
    uint32_t max_rms_ = 0;
    bool speech_started_ = false;

    uint8_t *tts_data_ = nullptr;
    void *tts_voice_ = nullptr;
    void *tts_ = nullptr;

    std::mutex client_mutex_;
    std::shared_ptr<deepseek::Client> client_;
};

} // namespace esp_brookesia::agent
