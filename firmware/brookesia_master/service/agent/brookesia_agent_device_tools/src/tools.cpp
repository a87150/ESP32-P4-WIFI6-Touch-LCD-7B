/*
 * SPDX-FileCopyrightText: 2025 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "brookesia/agent_device_tools/tools.hpp"

#include <cctype>
#include <cmath>
#include <ctime>
#include <exception>
#include <limits>
#include <string>
#include <variant>

#include "cJSON.h"
#include "esp_log.h"

#include "brookesia/service_helper/media/display.hpp"
#include "brookesia/service_manager/service/manager.hpp"

namespace esp_brookesia::agent {
namespace {

constexpr const char *TAG = "DEVICE_TOOLS";
constexpr uint32_t TOOL_TIMEOUT_MS = 3000;

constexpr const char *SYSTEM_CORE_SERVICE = "SystemCore";
constexpr const char *AUDIO_PLAYBACK_SERVICE = "AudioPlayback";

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

    /* Opening another app used to leave AI Voice in the Running state. It was
     * then neither foreground nor paused, so the Shell status bar could not
     * list it, tapping its launcher icon did nothing, and it kept listening.
     * Pause the current visible app first so it becomes a background task that
     * can be resumed from the status bar. The Shell itself is not visible and
     * is skipped here. */
    auto active = system_core->call_function_sync(
                      "GetActiveApp", service::FunctionParameterMap{}, TOOL_TIMEOUT_MS
                  );
    if (active.success && active.data.has_value() &&
            std::holds_alternative<boost::json::object>(*active.data)) {
        const auto &active_app = std::get<boost::json::object>(*active.data);
        auto active_id_it = active_app.find("app_id");
        int64_t active_id = -1;
        if ((active_id_it != active_app.end()) &&
                get_json_integer(active_id_it->value(), active_id) &&
                (active_id >= 0) && (active_id != matched_app_id)) {
            bool visible = true;
            auto manifest_it = active_app.find("manifest");
            if ((manifest_it != active_app.end()) && manifest_it->value().is_object()) {
                const auto &manifest = manifest_it->value().as_object();
                auto visible_it = manifest.find("visible");
                if ((visible_it != manifest.end()) && visible_it->value().is_bool()) {
                    visible = visible_it->value().as_bool();
                }
            }
            if (visible) {
                boost::json::object pause_params;
                pause_params["AppId"] = active_id;
                auto pause = system_core->call_function_sync("PauseApp", pause_params, TOOL_TIMEOUT_MS);
                if (!pause.success) {
                    ESP_LOGW(
                        TAG, "Failed to pause the current app before opening '%s': %s",
                        wanted.c_str(), pause.error_message.c_str()
                    );
                } else {
                    ESP_LOGI(TAG, "Paused app %lld before opening '%s'", static_cast<long long>(active_id), wanted.c_str());
                }
            }
        }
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

    if (!service::helper::Display::is_available()) {
        return make_result(false, "Display service is unavailable");
    }

    /* Use the typed helper instead of the JSON parameter overload. The JSON
     * overload can throw boost::system_error while converting the argument
     * map, which aborted the whole assistant on a brightness command. */
    double output_id = 0.0;
    auto outputs = service::helper::Display::call_function_sync<boost::json::array>(
                       service::helper::Display::FunctionId::GetOutputs
                   );
    if (outputs) {
        const auto &array = outputs.value();
        if (!array.empty() && array.front().is_object()) {
            const auto &first = array.front().as_object();
            auto id_it = first.find("id");
            if (id_it != first.end()) {
                const auto &id_value = id_it->value();
                if (id_value.is_int64()) {
                    output_id = static_cast<double>(id_value.as_int64());
                } else if (id_value.is_uint64()) {
                    output_id = static_cast<double>(id_value.as_uint64());
                } else if (id_value.is_double()) {
                    output_id = id_value.as_double();
                }
            }
        }
    }
    ESP_LOGI(TAG, "Setting brightness %d on display output %.0f", percent, output_id);

    auto result = service::helper::Display::call_function_sync<void>(
                      service::helper::Display::FunctionId::SetBacklightBrightness,
                      output_id, static_cast<double>(percent)
                  );
    if (!result) {
        return make_result(false, result.error().empty() ? "failed to set brightness" : result.error());
    }
    return make_result(true, "brightness set to " + std::to_string(percent));
}

std::string tool_get_time()
{
    const std::time_t now = std::time(nullptr);
    /* 2023-11-14; anything earlier means SNTP has not synced yet. */
    if (now < 1700000000) {
        return make_result(false, "device clock is not synchronized");
    }
    std::tm local{};
#if defined(_WIN32)
    localtime_s(&local, &now);
#else
    localtime_r(&now, &local);
#endif
    char text[64] = {};
    if (std::strftime(text, sizeof(text), "%Y-%m-%d %H:%M:%S", &local) == 0) {
        return make_result(false, "failed to format local time");
    }
    return make_result(true, std::string("当前本地时间：") + text);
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
    if (name == "get_time") {
        return tool_get_time();
    }
    return make_result(false, "unknown tool: " + name);
}

cJSON *build_noarg_tool(const char *name, const char *description)
{
    cJSON *tool = cJSON_CreateObject();
    if (tool == nullptr) {
        return nullptr;
    }
    cJSON_AddStringToObject(tool, "type", "function");
    cJSON *function = cJSON_CreateObject();
    cJSON_AddStringToObject(function, "name", name);
    cJSON_AddStringToObject(function, "description", description);
    cJSON *parameters = cJSON_CreateObject();
    cJSON_AddStringToObject(parameters, "type", "object");
    cJSON_AddItemToObject(parameters, "properties", cJSON_CreateObject());
    cJSON_AddItemToObject(function, "parameters", parameters);
    cJSON_AddItemToObject(tool, "function", function);
    return tool;
}

cJSON *build_weather_tool()
{
    cJSON *tool = cJSON_CreateObject();
    if (tool == nullptr) {
        return nullptr;
    }
    cJSON_AddStringToObject(tool, "type", "function");
    cJSON *function = cJSON_CreateObject();
    cJSON_AddStringToObject(function, "name", "get_weather");
    cJSON_AddStringToObject(
        function, "description",
        "Get current weather from the PC agent. Pass the city the user mentioned in location; "
        "omit location to use the PC's default city."
    );
    cJSON *parameters = cJSON_CreateObject();
    cJSON_AddStringToObject(parameters, "type", "object");
    cJSON *properties = cJSON_CreateObject();
    cJSON *location_property = cJSON_CreateObject();
    cJSON_AddStringToObject(location_property, "type", "string");
    cJSON_AddStringToObject(location_property, "description", "Chinese city name, for example 上海.");
    cJSON_AddItemToObject(properties, "location", location_property);
    cJSON_AddItemToObject(parameters, "properties", properties);
    cJSON_AddItemToObject(function, "parameters", parameters);
    cJSON_AddItemToObject(tool, "function", function);
    return tool;
}

cJSON *build_function_tool(
    const char *name, const char *description, const char *param_name, const char *param_description,
    bool numeric
)
{
    cJSON *tool = cJSON_CreateObject();
    if (tool == nullptr) {
        return nullptr;
    }
    cJSON_AddStringToObject(tool, "type", "function");

    cJSON *function = cJSON_CreateObject();
    cJSON_AddStringToObject(function, "name", name);
    cJSON_AddStringToObject(function, "description", description);

    cJSON *parameters = cJSON_CreateObject();
    cJSON_AddStringToObject(parameters, "type", "object");
    cJSON *properties = cJSON_CreateObject();
    cJSON *property = cJSON_CreateObject();
    cJSON_AddStringToObject(property, "type", numeric ? "number" : "string");
    cJSON_AddStringToObject(property, "description", param_description);
    cJSON_AddItemToObject(properties, param_name, property);
    cJSON_AddItemToObject(parameters, "properties", properties);

    cJSON *required = cJSON_CreateArray();
    cJSON_AddItemToArray(required, cJSON_CreateString(param_name));
    cJSON_AddItemToObject(parameters, "required", required);

    cJSON_AddItemToObject(function, "parameters", parameters);
    cJSON_AddItemToObject(tool, "function", function);
    return tool;
}

} // namespace

std::string device_tools_execute(const char *name, const char *arguments_json)
{
    if (name == nullptr) {
        return make_result(false, "missing tool name");
    }
    cJSON *args = cJSON_Parse(
                      (arguments_json != nullptr && arguments_json[0] != '\0') ? arguments_json : "{}"
                  );
    std::string output;
    try {
        output = execute_tool(name, args);
    } catch (const std::exception &e) {
        /* A service handler must never take the whole assistant down. */
        ESP_LOGE(TAG, "Tool %s threw an exception: %s", name, e.what());
        output = make_result(false, std::string("tool failed: ") + e.what());
    } catch (...) {
        ESP_LOGE(TAG, "Tool %s threw an unknown exception", name);
        output = make_result(false, "tool failed with an unknown exception");
    }
    if (args != nullptr) {
        cJSON_Delete(args);
    }
    ESP_LOGI(TAG, "Tool %s result: %s", name, output.c_str());
    return output;
}

std::string device_tools_schema_json()
{
    cJSON *tools = cJSON_CreateArray();
    if (tools == nullptr) {
        return "[]";
    }
    cJSON_AddItemToArray(
        tools,
        build_function_tool(
            "open_app",
            "Open an installed app on the device by its display name, for example Settings, Files, Music or AI Voice.",
            "name", "App display name as the user said it.", false
        )
    );
    cJSON_AddItemToArray(
        tools,
        build_function_tool(
            "set_volume", "Set the device playback volume.",
            "volume", "Target volume percentage in the range 0-100.", true
        )
    );
    cJSON_AddItemToArray(
        tools,
        build_function_tool(
            "set_brightness", "Set the device screen brightness.",
            "brightness", "Target brightness percentage in the range 0-100.", true
        )
    );
    cJSON_AddItemToArray(
        tools,
        build_noarg_tool(
            "get_time", "Get the current local date and time on the device. Use this for time/date questions."
        )
    );
    cJSON_AddItemToArray(tools, build_weather_tool());

    char *text = cJSON_PrintUnformatted(tools);
    cJSON_Delete(tools);
    std::string result = (text != nullptr) ? text : "[]";
    if (text != nullptr) {
        cJSON_free(text);
    }
    return result;
}

} // namespace esp_brookesia::agent
