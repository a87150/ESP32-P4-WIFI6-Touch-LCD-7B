/*
 * SPDX-FileCopyrightText: 2025-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace esp_brookesia::agent::deepseek {

/**
 * @brief Minimal DeepSeek turn-based client (ASR + chat completions).
 *
 * Requests are issued from a single worker task. cancel() may be called from
 * another task (for example the UI Stop button) to abort an in-flight request.
 */
class Client {
public:
    Client(std::string base_url, std::string api_key, std::string model);

    /**
     * @brief Transcribe 16 kHz mono 16-bit PCM with the DeepSeek ASR endpoint.
     */
    bool transcribe(const uint8_t *pcm, size_t pcm_size, std::string &text, std::string &error,
                    bool wake_mode = false);

    /**
     * @brief Send one user turn to the chat model and execute device tools.
     */
    bool chat(const std::string &user_text, std::string &reply, std::string &error);

    /**
     * @brief Synthesize a reply on the PC and return 16 kHz mono 16-bit PCM.
     */
    bool synthesize(const std::string &text, std::vector<uint8_t> &pcm, std::string &error);

    void clear_history();

    /** Abort the current request and suppress further requests until clear_cancel(). */
    void cancel();

    /** Clear the cancellation flag before starting a new turn (worker task only). */
    void clear_cancel();

private:
    struct Turn {
        std::string role;
        std::string content;
    };

    std::string asr_url() const;
    std::string chat_url() const;
    std::string tts_url() const;
    std::string weather_url() const;
    bool fetch_weather(const std::string &location, std::string &text, std::string &error);
    bool http_post(
        const std::string &url, const std::string &api_key, const std::string &content_type,
        const void *body, size_t body_size, std::string &response, std::string &error,
        int timeout_ms = 15000, const std::string &request_mode = {}
    );

    std::string base_url_;
    std::string api_key_;
    std::string model_;
    std::vector<Turn> history_;

    std::atomic<bool> cancel_requested_{false};
    std::mutex request_mutex_;
    void *active_request_{nullptr};
};

} // namespace esp_brookesia::agent::deepseek
