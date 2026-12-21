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

class MikuKws;

using DeepseekInfo = service::helper::Deepseek::Info;

/**
 * @brief Turn-based DeepSeek voice agent with PC-side TTS playback.
 *
 * The board is a thin audio/UI shell: it records locally, uploads the WAV to
 * the PC agent for ASR, runs the tool-enabled chat completion through the PC
 * proxy, and asks the PC to synthesize the reply. The local "Hi Miku" keyword
 * spotter runs on the AFE's direct 16 kHz stream, so no WakeNet model is
 * required and no audio leaves the board before a local detection.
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
            .afe_wake_start_timeout_ms = 6000,
            /* Disable the AFE's own end-of-wake timer. Otherwise it can fire
             * in the middle of a follow-up turn (it is not reset by each
             * recording). The agent closes the session itself after the
             * configured no-speech window, and the local Hi Miku spotter
             * detects the next wake word. */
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
    ~Deepseek();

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
        uint32_t generation;
    };

    struct TtsChunk {
        uint8_t *data = nullptr;
        size_t size = 0;
        bool end = false;
    };

    bool validate_info(DeepseekInfo &info);
    bool ensure_worker();
    void begin_recording();
    void acknowledge_wake_only();
    void play_wake_cue();
    void seed_preroll();
    void discard_wake_candidate();
    void finalize_recording();
    void process_utterance();
    void finish_turn();
    void end_conversation(const std::string &tts_text);
    bool handle_local_command(const std::string &text);
    void play_tts(const std::string &text);
    void play_tts_pipelined(const std::string &text);
    static void playback_task(void *arg);
    void playback_loop();
    std::vector<std::string> split_sentences(const std::string &text) const;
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
    /* One local Hi Miku detection opens a command session. After the reply,
     * the agent returns to local wake-word detection and stops uploading
     * audio. */
    std::atomic<bool> conversation_active_{false};
    /* True while only the local Hi Miku spotter is active. Cloud ASR is never
     * reached in this state. */
    std::atomic<bool> awaiting_wake_{true};
    /* Kept for state bookkeeping. The old delayed "我在" prompt was removed:
     * it fired after a long pause and sounded like random speech. */
    std::atomic<bool> wake_prompted_{false};
    /* True while a wake-started conversation is accepting follow-up turns.
     * It ends after a period of silence, returning to the local Hi Miku
     * spotter. */
    std::atomic<bool> follow_up_turn_{false};
    /* True only when the current follow-up window was opened after a real
     * command/reply. Those windows may be re-armed silently when the user is
     * quiet, so a pause does not end the conversation. A wake that produced no
     * command at all must not be re-armed forever. */
    std::atomic<bool> follow_up_from_command_{false};
    /* True only for the first turn opened by the local Hi Miku spotter. The
     * spotter can false-fire on background speech, so a local wake is
     * verified by ASR on its pre-roll before the turn continues. UI-initiated
     * sessions clear this flag and do not require the spoken wake word. */
    std::atomic<bool> local_kws_turn_{false};
    /* Pre-roll ASR confirmed the full wake phrase for the turn opened by the
     * local spotter. If VAD then captures no command speech at all, the turn
     * is a wake-only request rather than a failed noise candidate. */
    std::atomic<bool> wake_asr_verified_{false};
    /* True from the local KWS candidate capture until the pre-roll ASR check
     * finishes. The capture runs silently and the listening indicator stays
     * on "待唤醒" so false KWS candidates do not flash "聆听中". */
    std::atomic<bool> wake_verify_pending_{false};
    /* Classifier score of the local detection that opened the current first
     * turn. Kept for diagnostics. */
    std::atomic<float> last_wake_score_{0.0f};
    /* True when the local detection was confident enough to play the local
     * Miku "はい" cue and start listening immediately, without a PC ASR
     * round trip. Ambiguous detections stay on the silent verification path. */
    std::atomic<bool> last_wake_immediate_{false};
    /* Set only around the immediate-cue begin_recording() call so the fresh
     * command window does not copy the earlier wake phrase into its upload. */
    bool suppress_preroll_seed_ = false;
    /* No-speech window after a wake or after a reply, configured by the app
     * and applied through DeepseekInfo. Kept atomic because set_info() can run
     * while the audio callback is reading it. */
    std::atomic<uint32_t> follow_up_timeout_ms_{6000};
    /* Last time a real user command was accepted (or the wake word opened the
     * session). Used for the one-minute hands-free session cap. */
    std::atomic<uint64_t> last_user_activity_us_{0};
    /* Ignore the local spotter briefly after a reply so the speaker tail is
     * not mistaken for a new "Hi Miku". */
    std::atomic<uint64_t> kws_suppress_until_us_{0};
    /* Last time the audio encoder delivered a frame. Used by the worker to
     * detect a stalled stream and leave a stuck listening state. */
    std::atomic<uint64_t> last_encoder_us_{0};

    std::unique_ptr<MikuKws> miku_kws_;

    uint8_t *pcm_buffer_ = nullptr;
    size_t pcm_length_ = 0;
    size_t pcm_start_ = 0;
    uint32_t record_ms_ = 0;
    uint32_t speech_ms_ = 0;
    uint32_t silence_ms_ = 0;
    uint32_t max_rms_ = 0;
    /* Number of 20 ms pre-roll frames above the VAD speech gate. Used to tell
     * a real "Hi Miku" from a loud transient that produced an empty ASR
     * result. */
    uint32_t preroll_speech_frames_ = 0;
    uint32_t wake_preroll_seed_ms_ = 0;
    /* Rounded byte count of the 1.2 s slice ending at the analysed KWS window
     * (start of pcm_buffer_). The worker sends this snapshot for wake-word
     * verification; audio after it is kept so command speech spoken while the
     * KWS inference ran is not lost. */
    size_t wake_preroll_seed_bytes_ = 0;
    bool speech_started_ = false;
    bool onset_guard_logged_ = false;

    /* Continuous ring of the standby microphone stream (4 s, PSRAM). The
     * local spotter fires after the wake word has already been spoken and its
     * CNN pass adds latency, so on a wake we copy a slice aligned to the
     * analysed KWS window (1.2 s before the window end) plus all audio up to
     * the detection poll into pcm_buffer_. That keeps the wake word for ASR
     * verification and any command speech spoken during inference. */
    uint8_t *preroll_ring_ = nullptr;
    size_t preroll_write_pos_ = 0;
    size_t preroll_total_ = 0;
    uint64_t preroll_end_us_ = 0;
    std::atomic<uint64_t> wake_window_end_us_{0};
    std::mutex preroll_mutex_;

    /* Sentence-level TTS pipeline: the worker synthesizes the next sentence
     * while the playback task feeds the current one to the decoder. */
    QueueHandle_t tts_chunk_queue_ = nullptr;
    TaskHandle_t playback_task_handle_ = nullptr;
    SemaphoreHandle_t playback_done_sem_ = nullptr;
    std::atomic<bool> playback_stop_{false};

    /* Bumped by a stop/sleep. Queued audio events carry the generation they
     * were produced in, so a stale WakeStart cannot reopen the microphone
     * after the user has already pressed stop. */
    std::atomic<uint32_t> event_generation_{0};

    uint64_t wake_detected_us_ = 0;
    uint64_t turn_start_us_ = 0;
    uint64_t asr_start_us_ = 0;
    uint64_t asr_end_us_ = 0;
    uint64_t chat_start_us_ = 0;
    uint64_t chat_end_us_ = 0;
    uint64_t tts_start_us_ = 0;
    uint64_t first_audio_us_ = 0;

    std::mutex client_mutex_;
    std::shared_ptr<deepseek::Client> client_;
};

} // namespace esp_brookesia::agent
