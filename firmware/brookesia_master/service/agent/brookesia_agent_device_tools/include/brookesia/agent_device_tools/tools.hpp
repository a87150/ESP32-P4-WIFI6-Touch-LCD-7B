/*
 * SPDX-FileCopyrightText: 2025-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <string>

namespace esp_brookesia::agent {

/**
 * @brief Execute one device-control tool by name.
 *
 * @param[in] name Tool name (`open_app`, `set_volume`, `set_brightness`).
 * @param[in] arguments_json JSON object with the tool arguments.
 * @return JSON string describing the result.
 */
std::string device_tools_execute(const char *name, const char *arguments_json);

/**
 * @brief Build the Chat-Completions style tool schema array.
 *
 * @return JSON array string with the supported device-control tools.
 */
std::string device_tools_schema_json();

} // namespace esp_brookesia::agent
