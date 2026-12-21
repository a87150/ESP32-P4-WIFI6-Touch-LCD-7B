/*
 * SPDX-FileCopyrightText: 2025-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>
#include <vector>

namespace esp_brookesia::agent::deepseek {

/**
 * @brief Minimal DeepSeek turn-based client (ASR + chat completions).
 *
 * The client is not thread safe; use it from a single worker task.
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

    std::string base_url_;
    std::string api_key_;
    std::string model_;
    std::vector<Turn> history_;
};

} // namespace esp_brookesia::agent::deepseek
