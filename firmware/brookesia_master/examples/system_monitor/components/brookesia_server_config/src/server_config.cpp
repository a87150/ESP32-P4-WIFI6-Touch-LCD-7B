/*
 * SPDX-License-Identifier: Apache-2.0
 */
#include "brookesia/server_config/server_config.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <string_view>
#include <system_error>
#include <utility>

#include "nvs.h"

namespace esp_brookesia::app::server_config {

namespace {

constexpr const char *NVS_NAMESPACE = "server";
constexpr const char *NVS_KEY_HOST = "host";
constexpr const char *NVS_KEY_PORT = "port";

constexpr const char *LEGACY_AI_NAMESPACE = "ai_voice";
constexpr const char *LEGACY_PC_NAMESPACE = "pc_agent";
constexpr const char *LEGACY_BASE_URL_KEY = "base_url";

std::string trim(std::string value)
{
    auto is_space = [](unsigned char ch) {
        return std::isspace(ch) != 0;
    };
    while (!value.empty() && is_space(static_cast<unsigned char>(value.front()))) {
        value.erase(value.begin());
    }
    while (!value.empty() && is_space(static_cast<unsigned char>(value.back()))) {
        value.pop_back();
    }
    return value;
}

std::string lower_copy(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return value;
}

bool contains_ci(const std::string &text, const char *needle)
{
    if (text.empty() || (needle == nullptr) || (needle[0] == '\0')) {
        return false;
    }
    return lower_copy(text).find(lower_copy(needle)) != std::string::npos;
}

bool parse_port(std::string_view text, uint16_t &port)
{
    if (text.empty()) {
        return false;
    }
    int value = 0;
    auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    if ((result.ec != std::errc()) || (result.ptr != text.data() + text.size())) {
        return false;
    }
    if ((value <= 0) || (value > 65535)) {
        return false;
    }
    port = static_cast<uint16_t>(value);
    return true;
}

bool is_official_cloud_host(const std::string &host)
{
    return contains_ci(host, "deepseek.com") || contains_ci(host, "openai.com");
}

bool read_legacy_base_url(const char *nvs_namespace, ServerConfig &config)
{
    nvs_handle_t handle;
    if (nvs_open(nvs_namespace, NVS_READONLY, &handle) != ESP_OK) {
        return false;
    }
    size_t length = 0;
    bool ok = false;
    if ((nvs_get_str(handle, LEGACY_BASE_URL_KEY, nullptr, &length) == ESP_OK) && (length > 0)) {
        std::string value(length, '\0');
        if (nvs_get_str(handle, LEGACY_BASE_URL_KEY, value.data(), &length) == ESP_OK) {
            if (!value.empty() && (value.back() == '\0')) {
                value.pop_back();
            }
            ServerConfig migrated;
            if (parse_address(std::move(value), migrated) && !is_official_cloud_host(migrated.host)) {
                config = std::move(migrated);
                ok = true;
            }
        }
    }
    nvs_close(handle);
    return ok;
}

void erase_legacy_base_url(const char *nvs_namespace)
{
    nvs_handle_t handle;
    if (nvs_open(nvs_namespace, NVS_READWRITE, &handle) != ESP_OK) {
        return;
    }
    nvs_erase_key(handle, LEGACY_BASE_URL_KEY);
    nvs_commit(handle);
    nvs_close(handle);
}

} // namespace

bool parse_address(std::string text, ServerConfig &config, uint16_t default_port)
{
    text = trim(std::move(text));
    if (text.empty()) {
        return false;
    }
    const std::string lower = lower_copy(text);
    if (lower.rfind("http://", 0) == 0) {
        text.erase(0, 7);
    } else if (lower.rfind("https://", 0) == 0) {
        text.erase(0, 8);
    }
    const auto slash = text.find('/');
    if (slash != std::string::npos) {
        text.resize(slash);
    }
    text = trim(std::move(text));
    if (text.empty()) {
        return false;
    }

    std::string host = text;
    uint16_t port = (default_port == 0) ? DEFAULT_PORT : default_port;
    const auto colon = text.rfind(':');
    if ((colon != std::string::npos) && (colon > 0)) {
        const std::string port_text = text.substr(colon + 1);
        if (!port_text.empty() && !parse_port(port_text, port)) {
            return false;
        }
        host = text.substr(0, colon);
    }
    host = trim(std::move(host));
    if (host.empty() || (host.find_first_of(" \t\r\n") != std::string::npos)) {
        return false;
    }

    config.host = std::move(host);
    config.port = port;
    return true;
}

bool load(ServerConfig &config)
{
    config = {};
    config.port = DEFAULT_PORT;

    bool found = false;
    nvs_handle_t handle;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle) == ESP_OK) {
        size_t length = 0;
        if ((nvs_get_str(handle, NVS_KEY_HOST, nullptr, &length) == ESP_OK) && (length > 0)) {
            std::string host(length, '\0');
            if (nvs_get_str(handle, NVS_KEY_HOST, host.data(), &length) == ESP_OK) {
                if (!host.empty() && (host.back() == '\0')) {
                    host.pop_back();
                }
                config.host = trim(std::move(host));
            }
        }
        uint16_t port = 0;
        if (nvs_get_u16(handle, NVS_KEY_PORT, &port) == ESP_OK) {
            config.port = port;
        }
        nvs_close(handle);
        found = config.valid();
    }
    if (found) {
        return true;
    }

    if (read_legacy_base_url(LEGACY_PC_NAMESPACE, config) ||
            read_legacy_base_url(LEGACY_AI_NAMESPACE, config)) {
        save(config);
        return true;
    }
    config = {};
    config.port = DEFAULT_PORT;
    return false;
}

bool save(const ServerConfig &config)
{
    nvs_handle_t handle;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle) != ESP_OK) {
        return false;
    }

    bool ok = true;
    if (!config.valid()) {
        nvs_erase_key(handle, NVS_KEY_HOST);
        nvs_erase_key(handle, NVS_KEY_PORT);
    } else {
        ok = (nvs_set_str(handle, NVS_KEY_HOST, config.host.c_str()) == ESP_OK) && ok;
        ok = (nvs_set_u16(handle, NVS_KEY_PORT, config.port) == ESP_OK) && ok;
    }
    ok = (nvs_commit(handle) == ESP_OK) && ok;
    nvs_close(handle);

    /* Do not migrate an old address again after the user saves or clears the
     * server; the shared "server" namespace is now authoritative. */
    erase_legacy_base_url(LEGACY_PC_NAMESPACE);
    erase_legacy_base_url(LEGACY_AI_NAMESPACE);
    return ok;
}

std::string base_url(const ServerConfig &config)
{
    if (!config.valid()) {
        return {};
    }
    return "http://" + config.host + ":" + std::to_string(config.port);
}

} // namespace esp_brookesia::app::server_config
