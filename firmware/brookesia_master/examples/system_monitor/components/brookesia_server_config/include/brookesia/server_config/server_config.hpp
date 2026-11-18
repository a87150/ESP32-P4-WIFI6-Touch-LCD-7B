/*
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <cstdint>
#include <string>

namespace esp_brookesia::app::server_config {

/**
 * @brief The one server address shared by the AI Voice and System Monitor apps.
 *
 * Model, API key, ASR backend and prompt live on the PC agent; the board only
 * stores where that agent listens.
 */
struct ServerConfig {
    std::string host;
    uint16_t port = 8787;

    bool valid() const
    {
        return !host.empty() && (port != 0);
    }
};

constexpr uint16_t DEFAULT_PORT = 8787;

/** Load from NVS, migrating the old pc_agent/ai_voice base_url keys if needed. */
bool load(ServerConfig &config);

/** Persist the address. An empty host clears the saved server. */
bool save(const ServerConfig &config);

/** Build http://host:port (empty when the config is not usable). */
std::string base_url(const ServerConfig &config);

/** Parse "192.168.1.10", "192.168.1.10:8787" or "http://host:port". */
bool parse_address(std::string text, ServerConfig &config, uint16_t default_port = DEFAULT_PORT);

} // namespace esp_brookesia::app::server_config
