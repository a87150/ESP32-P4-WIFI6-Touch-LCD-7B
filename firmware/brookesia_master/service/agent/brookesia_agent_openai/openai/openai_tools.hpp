/*
 * SPDX-FileCopyrightText: 2025 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

namespace esp_brookesia::agent {

/**
 * @brief Run one Realtime function call on a worker task and answer the model.
 *
 * The worker executes the tool against the local Brookesia services and then
 * sends conversation.item.create(function_call_output) followed by
 * response.create over the WebRTC data channel.
 */
bool openai_tools_schedule(const char *call_id, const char *name, const char *arguments);

} // namespace esp_brookesia::agent
