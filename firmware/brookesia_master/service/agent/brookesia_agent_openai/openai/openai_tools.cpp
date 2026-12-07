/*
 * SPDX-FileCopyrightText: 2025 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "openai_tools.hpp"

#include <cctype>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <string>
#include <variant>

#include "cJSON.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "openai.h"
#include "brookesia/service_manager/service/manager.hpp"

namespace esp_brookesia::agent {
namespace {

constexpr const char *TAG = "OPENAI_TOOLS";
constexpr uint32_t TOOL_TIMEOUT_MS = 3000;
constexpr size_t TOOL_TASK_STACK = 6144;

constexpr const char *SYSTEM_CORE_SERVICE = "SystemCore";
constexpr const char *AUDIO_PLAYBACK_SERVICE = "AudioPlayback";
constexpr const char *DISPLAY_SERVICE = "Display";

struct ToolCall {
    std::string call_id;
    std::string name;
    std::string arguments;
};

std::string to_lower_ascii(std::string text)
{
    for (auto &ch : text) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return text;
}

std::string trim(std::string text)
{
    size_t begin = 0;
    while ((begin < text.size()) && std::isspace(static_cast<unsigned char>(text[begin]))) {
        begin++;
    }
    size_t end = text.size();
    while ((end > begin) && std::isspace(static_cast<unsigned char>(text[end - 1]))) {
        end--;
    }
    return text.substr(begin, end - begin);
}

bool text_matches(const std::string &candidate, const std::string &query)
{
    if (candidate.empty() || query.empty()) {
        return false;
    }
    const auto candidate_lower = to_lower_ascii(candidate);
    const auto query_lower = to_lower_ascii(query);
    if (candidate_lower == query_lower) {
        return true;
    }
    if (candidate_lower.find(query_lower) != std::string::npos) {
        return true;
    }
    return (query_lower.size() >= 3) && (query_lower.find(candidate_lower) != std::string::npos);
}

std::string make_result(bool ok, const std::string &detail)
{
    cJSON *root = cJSON_CreateObject();
    if (root == nullptr) {
        return "{\"ok\":false,\"detail\":\"out of memory\"}";
    }
    cJSON_AddBoolToObject(root, "ok", ok);
    cJSON_AddStringToObject(root, "detail", detail.c_str());
    char *text = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    std::string result = (text != nullptr) ? text : "{\"ok\":false,\"detail\":\"encode failed\"}";
    if (text != nullptr) {
        cJSON_free(text);
    }
    return result;
}

std::string get_string_arg(const cJSON *args, const char *key)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(args, key);
    if (!cJSON_IsString(item) || (item->valuestring == nullptr)) {
        return {};
    }
    return item->valuestring;
}

bool get_number_arg(const cJSON *args, const char *key, double &value)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(args, key);
    if (!cJSON_IsNumber(item)) {
        return false;
    }
    value = item->valuedouble;
    return true;
}

/* ListApps serializes AppId (uint32_t) as a boost::json uint64. Calling
 * as_int64() on that value asserts in debug builds and is undefined in release
 * builds, so accept every numeric representation explicitly. */
bool get_json_integer(const boost::json::value &value, int64_t &result)
{
    if (value.is_int64()) {
        result = value.as_int64();
        return true;
    }
    if (value.is_uint64()) {
        const auto unsigned_value = value.as_uint64();
        if (unsigned_value > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
            return false;
        }
        result = static_cast<int64_t>(unsigned_value);
        return true;
    }
    if (value.is_double()) {
        const double number = value.as_double();
        if (!std::isfinite(number) ||
                (number < static_cast<double>(std::numeric_limits<int64_t>::min())) ||
                (number > static_cast<double>(std::numeric_limits<int64_t>::max()))) {
            return false;
        }
        result = static_cast<int64_t>(number);
        return true;
    }
    return false;
}

int clamp_percent(double value)
{
    int percent = static_cast<int>(value + (value >= 0 ? 0.5 : -0.5));
    if (percent < 0) {
        percent = 0;
    }
    if (percent > 100) {
        percent = 100;
    }
    return percent;
}

std::shared_ptr<service::ServiceBase> get_service(const char *name)
{
    return service::ServiceManager::get_instance().get_service(name);
}

std::string tool_open_app(const cJSON *args)
{
    const auto wanted = trim(get_string_arg(args, "name"));
    if (wanted.empty()) {
        return make_result(false, "missing app name");
    }

    auto system_core = get_service(SYSTEM_CORE_SERVICE);
    if (!system_core) {
        return make_result(false, "SystemCore service is unavailable");
    }

    auto list = system_core->call_function_sync(
                    "ListApps", service::FunctionParameterMap{}, TOOL_TIMEOUT_MS
                );
    if (!list.success || !list.data.has_value()) {
        return make_result(false, list.error_message.empty() ? "failed to list apps" : list.error_message);
    }
    if (!std::holds_alternative<boost::json::array>(*list.data)) {
        return make_result(false, "unexpected app list payload");
    }

    const auto &apps = std::get<boost::json::array>(*list.data);
    std::string available;
    int64_t matched_app_id = -1;

    for (const auto &entry : apps) {
        if (!entry.is_object()) {
            continue;
        }
        const auto &app = entry.as_object();
        auto app_id_it = app.find("app_id");
        auto manifest_it = app.find("manifest");
        if ((app_id_it == app.end()) || (manifest_it == app.end()) || !manifest_it->value().is_object()) {
            continue;
        }
        const auto &manifest = manifest_it->value().as_object();

        std::string display_name;
        auto name_it = manifest.find("name");
        if ((name_it != manifest.end()) && name_it->value().is_string()) {
            display_name = name_it->value().as_string().c_str();
        }
        if (!display_name.empty()) {
            if (!available.empty()) {
                available += ", ";
            }
            available += display_name;
        }

        bool matched = text_matches(display_name, wanted);

        auto names_it = manifest.find("names");
        if (!matched && (names_it != manifest.end()) && names_it->value().is_object()) {
            for (const auto &name_entry : names_it->value().as_object()) {
                if (name_entry.value().is_string() &&
                    text_matches(name_entry.value().as_string().c_str(), wanted)) {
                    matched = true;
                    break;
                }
            }
        }

        auto id_it = manifest.find("id");
        if (!matched && (id_it != manifest.end()) && id_it->value().is_string()) {
            matched = text_matches(id_it->value().as_string().c_str(), wanted);
        }

        if (matched) {
            if (!get_json_integer(app_id_it->value(), matched_app_id)) {
                return make_result(false, "app list returned a non-integer app_id");
            }
            break;
        }
    }

    if (matched_app_id < 0) {
        return make_result(
                   false,
                   "app not found: " + wanted + (available.empty() ? "" : ". installed apps: " + available)
               );
    }

    boost::json::object params;
    params["AppId"] = matched_app_id;
    auto start = system_core->call_function_sync("StartApp", params, TOOL_TIMEOUT_MS);
    if (!start.success) {
        return make_result(false, start.error_message.empty() ? "failed to start app" : start.error_message);
    }
    return make_result(true, "opened " + wanted);
}

std::string tool_set_volume(const cJSON *args)
{
    double volume = 0.0;
    if (!get_number_arg(args, "volume", volume)) {
        return make_result(false, "missing volume");
    }
    const int percent = clamp_percent(volume);

    auto audio = get_service(AUDIO_PLAYBACK_SERVICE);
    if (!audio) {
        return make_result(false, "AudioPlayback service is unavailable");
    }
    boost::json::object params;
    params["Volume"] = percent;
    auto result = audio->call_function_sync("SetVolume", params, TOOL_TIMEOUT_MS);
    if (!result.success) {
        return make_result(false, result.error_message.empty() ? "failed to set volume" : result.error_message);
    }
    return make_result(true, "volume set to " + std::to_string(percent));
}

std::string tool_set_brightness(const cJSON *args)
{
    double brightness = 0.0;
    if (!get_number_arg(args, "brightness", brightness)) {
        return make_result(false, "missing brightness");
    }
    const int percent = clamp_percent(brightness);

    auto display = get_service(DISPLAY_SERVICE);
    if (!display) {
        return make_result(false, "Display service is unavailable");
    }

    int64_t output_id = 0;
    auto outputs = display->call_function_sync("GetOutputs", service::FunctionParameterMap{}, TOOL_TIMEOUT_MS);
    if (outputs.success && outputs.data.has_value() &&
        std::holds_alternative<boost::json::array>(*outputs.data)) {
        const auto &array = std::get<boost::json::array>(*outputs.data);
        if (!array.empty() && array.front().is_object()) {
            const auto &first = array.front().as_object();
            auto id_it = first.find("id");
            if ((id_it != first.end()) && !get_json_integer(id_it->value(), output_id)) {
                output_id = 0;
            }
        }
    }

    boost::json::object params;
    params["OutputId"] = output_id;
    params["Brightness"] = percent;
    auto result = display->call_function_sync("SetBacklightBrightness", params, TOOL_TIMEOUT_MS);
    if (!result.success) {
        return make_result(false, result.error_message.empty() ? "failed to set brightness" : result.error_message);
    }
    return make_result(true, "brightness set to " + std::to_string(percent));
}

std::string execute_tool(const std::string &name, const cJSON *args)
{
    if (name == "open_app") {
        return tool_open_app(args);
    }
    if (name == "set_volume") {
        return tool_set_volume(args);
    }
    if (name == "set_brightness") {
        return tool_set_brightness(args);
    }
    return make_result(false, "unknown tool: " + name);
}

void send_function_output(const std::string &call_id, const std::string &output)
{
    cJSON *root = cJSON_CreateObject();
    if (root != nullptr) {
        cJSON_AddStringToObject(root, "type", "conversation.item.create");
        cJSON *item = cJSON_CreateObject();
        if (item != nullptr) {
            cJSON_AddStringToObject(item, "type", "function_call_output");
            cJSON_AddStringToObject(item, "call_id", call_id.c_str());
            cJSON_AddStringToObject(item, "output", output.c_str());
            cJSON_AddItemToObject(root, "item", item);
            char *text = cJSON_PrintUnformatted(root);
            if (text != nullptr) {
                (void)openai_send_data_channel(text);
                cJSON_free(text);
            }
        }
        cJSON_Delete(root);
    }
    (void)openai_send_data_channel("{\"type\":\"response.create\"}");
}

void tool_task(void *arg)
{
    auto *call = static_cast<ToolCall *>(arg);
    cJSON *args = cJSON_Parse(call->arguments.empty() ? "{}" : call->arguments.c_str());
    const std::string output = execute_tool(call->name, args);
    if (args != nullptr) {
        cJSON_Delete(args);
    }
    ESP_LOGI(TAG, "Tool %s result: %s", call->name.c_str(), output.c_str());
    send_function_output(call->call_id, output);
    delete call;
    vTaskDelete(nullptr);
}

} // namespace

bool openai_tools_schedule(const char *call_id, const char *name, const char *arguments)
{
    if ((call_id == nullptr) || (name == nullptr)) {
        return false;
    }
    auto *call = new (std::nothrow) ToolCall{
        call_id, name, (arguments != nullptr) ? arguments : "{}"
    };
    if (call == nullptr) {
        return false;
    }
    if (xTaskCreate(tool_task, "openai_tool", TOOL_TASK_STACK, call, 5, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create tool task");
        delete call;
        return false;
    }
    return true;
}

} // namespace esp_brookesia::agent
