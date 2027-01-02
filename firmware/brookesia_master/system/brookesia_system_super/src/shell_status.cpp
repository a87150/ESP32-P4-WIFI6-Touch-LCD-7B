/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "brookesia/system_super/macro_configs.h"
#if !BROOKESIA_SYSTEM_SUPER_ENABLE_DEBUG_LOG
#   define BROOKESIA_LOG_DISABLE_DEBUG_TRACE 1
#endif

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <ctime>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "brookesia/lib_utils/describe_helpers.hpp"
#include "brookesia/service_helper/network/sntp.hpp"
#include "brookesia/service_helper/network/wifi.hpp"
#include "brookesia/service_helper/system/device.hpp"
#include "boost/json.hpp"
#include "soc/soc_caps.h"
#if SOC_USB_SERIAL_JTAG_SUPPORTED
#   include "driver/usb_serial_jtag.h"
#endif
#include "private/shell_app.hpp"
#include "private/system_constants.hpp"
#include "private/utils.hpp"

namespace esp_brookesia::system::super {
namespace {

using SNTPHelper = service::helper::SNTP;
using WifiHelper = service::helper::Wifi;
using DeviceHelper = service::helper::Device;

struct WifiStatusState {
    bool visible = false;
    bool connected = false;
};

WifiStatusState get_wifi_status_from_state(std::string_view state)
{
    if (state.empty()) {
        return {};
    }
    if (state == BROOKESIA_DESCRIBE_TO_STR(WifiHelper::GeneralState::Connected)) {
        return {
            .visible = true,
            .connected = true,
        };
    }
    // Any other valid state means the Wi-Fi service is alive but not
    // connected. Keep the icon visible so the status bar can show the
    // "disconnected" glyph instead of silently hiding Wi-Fi.
    return {
        .visible = true,
        .connected = false,
    };
}

WifiStatusState get_wifi_status_from_event(std::string_view event)
{
    if (event == BROOKESIA_DESCRIBE_TO_STR(WifiHelper::GeneralEvent::Connected)) {
        return {
            .visible = true,
            .connected = true,
        };
    }
    return {
        .visible = true,
        .connected = false,
    };
}

int signal_dbm_to_level(int dbm)
{
    if (dbm > -55) {
        return 3;
    }
    if (dbm > -70) {
        return 2;
    }
    return 1;
}

std::string wifi_level_image_id(int level)
{
    switch (level) {
    case 1:
        return "icon.wifi_level1";
    case 2:
        return "icon.wifi_level2";
    default:
        return "icon.wifi_level3";
    }
}

std::string bool_to_binding(bool value)
{
    return value ? "true" : "false";
}

std::tm get_local_time()
{
    const auto now = std::chrono::system_clock::now();
    const auto time = std::chrono::system_clock::to_time_t(now);
    std::tm local_time{};
#if defined(_WIN32)
    localtime_s(&local_time, &time);
#else
    localtime_r(&time, &local_time);
#endif
    return local_time;
}

std::string format_local_time(const char *format, const char *fallback)
{
    const auto local_time = get_local_time();
    char buffer[24] = {};
    if (std::strftime(buffer, sizeof(buffer), format, &local_time) == 0) {
        return fallback;
    }
    return buffer;
}

std::string make_clock_text()
{
    return format_local_time("%H:%M", "--:--");
}

std::string make_clock_date_text()
{
    return format_local_time("%Y-%m-%d", "----.--.--");
}

std::string make_widget_date_text(bool chinese)
{
    const auto local_time = get_local_time();
    const auto weekday = std::clamp(local_time.tm_wday, 0, 6);
    if (chinese) {
        static constexpr const char *weekdays[] = {
            "星期日", "星期一", "星期二", "星期三", "星期四", "星期五", "星期六",
        };
        return std::to_string(local_time.tm_mon + 1) + "月" +
               std::to_string(local_time.tm_mday) + "日 " + weekdays[weekday];
    }
    static constexpr const char *months[] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun",
        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec",
    };
    static constexpr const char *weekdays[] = {
        "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday",
    };
    const auto month = std::clamp(local_time.tm_mon, 0, 11);
    return std::string(months[month]) + " " + std::to_string(local_time.tm_mday) + ", " +
           weekdays[weekday];
}

std::string make_widget_year_text(bool chinese)
{
    const auto local_time = get_local_time();
    return std::to_string(local_time.tm_year + 1900) + (chinese ? "年" : "");
}

std::string make_widget_weekday_text(bool chinese)
{
    const auto local_time = get_local_time();
    const auto weekday = std::clamp(local_time.tm_wday, 0, 6);
    if (chinese) {
        static constexpr const char *weekdays[] = {"日", "一", "二", "三", "四", "五", "六"};
        return weekdays[weekday];
    }
    static constexpr const char *weekdays[] = {"SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT"};
    return weekdays[weekday];
}

std::string status_foreground_color(bool on_dark)
{
    return on_dark ? "#FFFFFF" : "#1C1C1E";
}

std::string status_muted_color(bool on_dark)
{
    return on_dark ? "#CBD2E8" : "#6B7280";
}

std::string status_battery_color(bool on_dark, bool usb_connected)
{
    if (usb_connected) {
        return on_dark ? "#34C759" : "#248A3D";
    }
    return status_foreground_color(on_dark);
}

} // namespace

bool ShellApp::ensure_wifi_service_binding()
{
    if (wifi_service_binding_.is_valid()) {
        if (WifiHelper::is_running()) {
            return true;
        }
        ++wifi_status_generation_;
        set_status_wifi_state(false, false);
        return false;
    }
    if (!WifiHelper::is_available()) {
        ++wifi_status_generation_;
        set_status_wifi_state(false, false);
        return false;
    }
    wifi_service_binding_ = service::ServiceManager::get_instance().bind(WifiHelper::get_name().data());
    if (!wifi_service_binding_.is_valid()) {
        BROOKESIA_LOGW("Failed to bind Wi-Fi service for Shell status");
        ++wifi_status_generation_;
        set_status_wifi_state(false, false);
        return false;
    }
    if (!WifiHelper::is_running()) {
        ++wifi_status_generation_;
        wifi_service_binding_.release();
        set_status_wifi_state(false, false);
        return false;
    }

    if (!wifi_event_connection_.connected()) {
        const auto general_callback = [this](const std::string &, const std::string & event, bool unexpected) {
            if (unexpected) {
                BROOKESIA_LOGW("Wi-Fi service reported unexpected event for Shell status: %1%", event);
            }
            ++wifi_status_generation_;
            const auto status = get_wifi_status_from_event(event);
            set_status_wifi_state(status.visible, status.connected);
            if (status.connected) {
                refresh_wifi_signal();
            }
        };
        wifi_event_connection_ = WifiHelper::subscribe_event(
                                     WifiHelper::EventId::GeneralEventHappened,
                                     general_callback
                                 );
        if (!wifi_event_connection_.connected()) {
            BROOKESIA_LOGW("Failed to subscribe Wi-Fi general event for Shell status");
        }
    }
    return true;
}

void ShellApp::release_wifi_service_binding()
{
    ++wifi_status_generation_;
    wifi_event_connection_.disconnect();
    wifi_service_binding_.release();
    release_wifi_signal_service_binding();
    wifi_connected_ = false;
    wifi_status_visible_ = false;
    wifi_signal_level_ = 0;
    wifi_status_refresh_tick_ = 0;
    set_status_wifi_state(false, false);
}

bool ShellApp::ensure_wifi_signal_service_binding()
{
    if (wifi_signal_service_binding_.is_valid()) {
        return true;
    }
    if (!DeviceHelper::is_available()) {
        return false;
    }
    wifi_signal_service_binding_ = service::ServiceManager::get_instance().bind(DeviceHelper::get_name().data());
    if (!wifi_signal_service_binding_.is_valid()) {
        BROOKESIA_LOGW("Failed to bind Device service for Shell Wi-Fi signal");
        return false;
    }
    return true;
}

void ShellApp::release_wifi_signal_service_binding()
{
    ++wifi_signal_generation_;
    wifi_signal_service_binding_.release();
}

void ShellApp::refresh_wifi_signal()
{
    if (context_ == nullptr || !ensure_wifi_signal_service_binding()) {
        return;
    }

    const auto generation = ++wifi_signal_generation_;
    const auto handler = [this, generation](service::FunctionResult && result) {
        if (context_ == nullptr || generation != wifi_signal_generation_ ||
                !wifi_signal_service_binding_.is_valid()) {
            return;
        }
        if (!result.success || !result.has_data()) {
            return;
        }
        auto &json_value = result.get_data<boost::json::array>();
        DeviceHelper::NetworkConnectivityInfos infos;
        if (!BROOKESIA_DESCRIBE_FROM_JSON(json_value, infos)) {
            return;
        }
        for (const auto &info : infos) {
            if (info.status.interface_type != hal::network::InterfaceType::WifiStation) {
                continue;
            }
            if (!info.status.signal_dbm.has_value()) {
                continue;
            }
            set_status_wifi_level(signal_dbm_to_level(*info.status.signal_dbm));
            break;
        }
    };
    if (!DeviceHelper::call_function_async(DeviceHelper::FunctionId::GetNetworkConnectivityInfo, handler)) {
        BROOKESIA_LOGW("Failed to submit Wi-Fi signal request for Shell status");
    }
}

void ShellApp::refresh_wifi_status()
{
    if (!ensure_wifi_service_binding()) {
        return;
    }

    const auto generation = ++wifi_status_generation_;
    const auto state_handler = [this, generation](service::FunctionResult && result) {
        if (context_ == nullptr || generation != wifi_status_generation_ || !wifi_service_binding_.is_valid()) {
            return;
        }
        if (!result.success || !result.has_data()) {
            set_status_wifi_state(true, false);
            return;
        }
        const auto &state = result.get_data<std::string>();
        const auto status = get_wifi_status_from_state(state);
        set_status_wifi_state(status.visible, status.connected);
        if (status.connected) {
            refresh_wifi_signal();
        }
    };
    if (!WifiHelper::call_function_async(WifiHelper::FunctionId::GetGeneralState, state_handler)) {
        BROOKESIA_LOGW("Failed to submit Wi-Fi state request for Shell status");
        set_status_wifi_state(true, false);
    }
}

void ShellApp::set_status_wifi_state(bool visible, bool connected)
{
    wifi_status_visible_ = visible;
    wifi_connected_ = connected;
    if (!visible) {
        wifi_signal_level_ = 0;
    } else if (connected && wifi_signal_level_ <= 0) {
        // Unknown RSSI right after connecting: show the full three-arc icon
        // until the connectivity service reports a value.
        wifi_signal_level_ = 3;
    } else if (!connected) {
        wifi_signal_level_ = 0;
    }
    if (context_ == nullptr) {
        return;
    }
    std::vector<gui::BindingValueUpdate> updates;
    updates.push_back(gui::BindingValueUpdate{
        .absolute_path = SUPER_STATUS_WIFI_PATH,
        .key = "wifi_hidden",
        .value = bool_to_binding(!visible),
    });
    // Standard Wi-Fi glyph: one, two, or three arcs layered upward for the
    // current RSSI level; the muted off glyph adds a slash when disconnected.
    updates.push_back(gui::BindingValueUpdate{
        .absolute_path = SUPER_STATUS_WIFI_PATH,
        .key = "wifi_src",
        .value = (visible && connected) ? wifi_level_image_id(wifi_signal_level_) : "icon.wifi_off",
    });
    // Image recolour bindings accept literal '#RRGGBB' values only; theme
    // colour expressions such as ${color.success.fill} are not resolved here.
    updates.push_back(gui::BindingValueUpdate{
        .absolute_path = SUPER_STATUS_WIFI_PATH,
        .key = "wifi_tint",
        .value = connected ? status_foreground_color(foreground_is_shell_) :
                 status_muted_color(foreground_is_shell_),
    });
    auto result = context_->gui().set_binding_values(updates);
    if (!result) {
        BROOKESIA_LOGW("Failed to refresh Shell Wi-Fi status icon: %1%", result.error());
    }
}

void ShellApp::set_status_wifi_level(int level)
{
    if (!wifi_status_visible_ || !wifi_connected_) {
        return;
    }
    level = std::clamp(level, 1, 3);
    if (level == wifi_signal_level_) {
        return;
    }
    wifi_signal_level_ = level;
    if (context_ == nullptr) {
        return;
    }
    std::vector<gui::BindingValueUpdate> updates;
    updates.push_back(gui::BindingValueUpdate{
        .absolute_path = SUPER_STATUS_WIFI_PATH,
        .key = "wifi_src",
        .value = wifi_level_image_id(level),
    });
    updates.push_back(gui::BindingValueUpdate{
        .absolute_path = SUPER_STATUS_WIFI_PATH,
        .key = "wifi_tint",
        .value = status_foreground_color(foreground_is_shell_),
    });
    auto result = context_->gui().set_binding_values(updates);
    if (!result) {
        BROOKESIA_LOGW("Failed to refresh Shell Wi-Fi signal level: %1%", result.error());
    }
}

void ShellApp::set_status_app_icon(const std::optional<core::AppInfo> &app)
{
    (void)app;
    refresh_status_app_icons();
}

void ShellApp::refresh_status_app_icons()
{
    if (context_ == nullptr) {
        return;
    }

    // Collect the apps that are alive in the background (paused) so the status
    // bar can show what is still running behind the Shell.
    std::vector<core::AppInfo> background_apps;
    for (const auto &info : owner_.list_apps()) {
        if (info.app_id == owner_.shell_app_id_ || info.state != core::AppState::Paused) {
            continue;
        }
        if (!core::has_app_icon_image(info.manifest)) {
            continue;
        }
        background_apps.push_back(info);
    }

    // Most recently used first.
    auto recency_rank = [this](core::AppId app_id) {
        auto it = std::find(recent_apps_.begin(), recent_apps_.end(), app_id);
        return (it == recent_apps_.end()) ? std::numeric_limits<size_t>::max()
               : static_cast<size_t>(std::distance(recent_apps_.begin(), it));
    };
    std::sort(
        background_apps.begin(), background_apps.end(), [&recency_rank](const auto & lhs, const auto & rhs) {
        return recency_rank(lhs.app_id) < recency_rank(rhs.app_id);
    }
    );

    constexpr const char *icon_paths[SUPER_STATUS_BACKGROUND_APP_SLOTS] = {
        SUPER_STATUS_APP_ICON_PATH,
        SUPER_STATUS_APP_ICON_PATH_1,
        SUPER_STATUS_APP_ICON_PATH_2,
    };

    std::vector<gui::BindingValueUpdate> updates;
    for (size_t i = 0; i < SUPER_STATUS_BACKGROUND_APP_SLOTS; ++i) {
        const bool show = i < background_apps.size();
        status_app_ids_[i] = show ? background_apps[i].app_id : core::INVALID_APP_ID;
        updates.push_back(gui::BindingValueUpdate{
            .absolute_path = icon_paths[i],
            .key = "app_icon_hidden",
            .value = bool_to_binding(!show),
        });
        if (show) {
            updates.push_back(gui::BindingValueUpdate{
                .absolute_path = icon_paths[i],
                .key = "app_icon_src",
                .value = core::resolve_app_icon_resource_id(background_apps[i].manifest),
            });
        }
    }
    auto result = context_->gui().set_binding_values(updates);
    if (!result) {
        BROOKESIA_LOGW("Failed to refresh Shell background app icons: %1%", result.error());
    }
}

void ShellApp::activate_status_background_app(size_t slot)
{
    if (slot >= SUPER_STATUS_BACKGROUND_APP_SLOTS) {
        return;
    }
    const auto app_id = status_app_ids_[slot];
    if (app_id == core::INVALID_APP_ID) {
        return;
    }
    auto result = owner_.activate_app(app_id, core::System::AppStartOptions{});
    if (!result) {
        BROOKESIA_LOGW(
            "Failed to bring background app to the foreground: app_id(%1%), error(%2%)", app_id, result.error()
        );
        refresh_status_app_icons();
    }
}

void ShellApp::refresh_battery_status()
{
    if (context_ == nullptr) {
        return;
    }

    bool usb_connected = false;
#if SOC_USB_SERIAL_JTAG_SUPPORTED
    usb_connected = usb_serial_jtag_is_connected();
#endif

    // The board has a BAT -> R92 200K / R93 100K divider on GPIO20
    // (ADC1 channel 4). Query it on every status-clock tick so the HAL's
    // diagnostic log exposes the measured voltage while the USB-unplug power
    // path is being characterized. When running from the battery, show the
    // measured percentage instead of the generic "BATTERY" label.
    std::optional<DeviceHelper::PowerBatteryState> battery_state;
    if (DeviceHelper::is_available()) {
        auto result = DeviceHelper::call_function_sync<boost::json::object>(
                          DeviceHelper::FunctionId::GetPowerBatteryState
                      );
        if (result) {
            DeviceHelper::PowerBatteryState state;
            if (BROOKESIA_DESCRIBE_FROM_JSON(*result, state)) {
                battery_state = state;
            }
        }
    }

    std::string battery_text = usb_connected ? "USB" : "BATTERY";
    if (!usb_connected && battery_state.has_value() && battery_state->percentage.has_value()) {
        battery_text = std::to_string(static_cast<int>(battery_state->percentage.value())) + "%";
    }

    const auto environment = owner_.get_environment();
    const bool portrait = environment.height_px > environment.width_px;
    const auto icon_color = status_battery_color(foreground_is_shell_, usb_connected);

    if (!battery_status_cache_valid_) {
        battery_hidden_cache_.clear();
        battery_text_cache_.clear();
        battery_text_color_cache_.clear();
        battery_color_cache_.clear();
    }

    // Only push bindings whose values actually changed. The status timer runs
    // once per second; unconditional updates force LVGL to re-render the
    // status bar (and every bound widget) even when nothing changed.
    std::vector<gui::BindingValueUpdate> updates;
    auto append_if_changed = [&updates](std::string &cache, const char *path, const char *key,
    const std::string &value) {
        if (cache == value) {
            return;
        }
        cache = value;
        updates.push_back(gui::BindingValueUpdate{
            .absolute_path = path,
            .key = key,
            .value = value,
        });
    };

    const auto battery_hidden = bool_to_binding(portrait);
    append_if_changed(battery_hidden_cache_, SUPER_STATUS_BATTERY_PATH, "battery_hidden", battery_hidden);
    append_if_changed(battery_text_cache_, SUPER_STATUS_BATTERY_TEXT_PATH, "battery_text", battery_text);
    append_if_changed(battery_text_color_cache_, SUPER_STATUS_BATTERY_TEXT_PATH, "battery_text_color", icon_color);
    if (battery_color_cache_ != icon_color) {
        battery_color_cache_ = icon_color;
        updates.push_back(gui::BindingValueUpdate{
            .absolute_path = SUPER_STATUS_BATTERY_BODY_PATH,
            .key = "battery_color",
            .value = icon_color,
        });
        updates.push_back(gui::BindingValueUpdate{
            .absolute_path = SUPER_STATUS_BATTERY_FILL_PATH,
            .key = "battery_color",
            .value = icon_color,
        });
        updates.push_back(gui::BindingValueUpdate{
            .absolute_path = SUPER_STATUS_BATTERY_TIP_PATH,
            .key = "battery_color",
            .value = icon_color,
        });
    }

    if (updates.empty()) {
        battery_status_cache_valid_ = true;
        return;
    }
    auto result = context_->gui().set_binding_values(updates);
    if (!result) {
        battery_status_cache_valid_ = false;
        BROOKESIA_LOGW("Failed to refresh Shell battery status: %1%", result.error());
        return;
    }
    battery_status_cache_valid_ = true;
}

void ShellApp::refresh_status_appearance()
{
    if (context_ == nullptr) {
        return;
    }
    const bool on_dark = foreground_is_shell_;
    std::vector<gui::BindingValueUpdate> updates;
    updates.push_back(gui::BindingValueUpdate{
        .absolute_path = SUPER_STATUS_CLOCK_PATH,
        .key = "status_text_color",
        .value = status_foreground_color(on_dark),
    });
    updates.push_back(gui::BindingValueUpdate{
        .absolute_path = SUPER_STATUS_BT_PATH,
        .key = "bt_tint",
        .value = status_foreground_color(on_dark),
    });
    updates.push_back(gui::BindingValueUpdate{
        .absolute_path = SUPER_STATUS_WIFI_PATH,
        .key = "wifi_tint",
        .value = wifi_connected_ ? status_foreground_color(on_dark) : status_muted_color(on_dark),
    });
    auto result = context_->gui().set_binding_values(updates);
    if (!result) {
        BROOKESIA_LOGW("Failed to refresh Shell status appearance: %1%", result.error());
    }
    refresh_battery_status();
}

bool ShellApp::ensure_sntp_service_binding()
{
    if (sntp_service_binding_.is_valid()) {
        return true;
    }
    if (!SNTPHelper::is_available()) {
        BROOKESIA_LOGD("SNTP service is not available for Shell status clock updates");
        return false;
    }

    sntp_service_binding_ = service::ServiceManager::get_instance().bind(SNTPHelper::get_name().data());
    if (!sntp_service_binding_.is_valid()) {
        BROOKESIA_LOGW("Failed to bind SNTP service for Shell status clock updates");
        return false;
    }
    return true;
}

void ShellApp::release_sntp_service_binding()
{
    disconnect_sntp_events();
    sntp_service_binding_.release();
}

void ShellApp::subscribe_sntp_events()
{
    disconnect_sntp_events();
    if (!ensure_sntp_service_binding()) {
        return;
    }

    const auto timezone_callback = [this](const std::string &, const service::EventItemMap &) {
        BROOKESIA_LOGI("SNTP timezone changed, refresh Shell status clock");
        refresh_status_clock();
        stop_status_clock_timer();
        schedule_status_clock_timer();
    };
    sntp_event_connection_ = SNTPHelper::subscribe_event(
                                 SNTPHelper::EventId::TimezoneChanged,
                                 timezone_callback
                             );
    if (!sntp_event_connection_.connected()) {
        BROOKESIA_LOGW("Failed to subscribe SNTP timezone event for Shell status clock");
    }
}

void ShellApp::disconnect_sntp_events()
{
    sntp_event_connection_.disconnect();
}

void ShellApp::refresh_status_clock()
{
    if (context_ == nullptr) {
        return;
    }
    if (!status_clock_cache_valid_) {
        status_clock_text_cache_.clear();
        status_clock_date_cache_.clear();
        home_clock_time_cache_.clear();
        home_clock_date_cache_.clear();
        home_clock_year_cache_.clear();
        home_clock_weekday_cache_.clear();
        home_miku_kicker_cache_.clear();
        home_miku_subtitle_cache_.clear();
    }

    const bool chinese = context_->gui().get_language() == "zh_CN";
    const auto clock_text = make_clock_text();
    std::vector<gui::BindingValueUpdate> updates;
    auto append_if_changed = [&updates](std::string &cache, const char *path, const char *key,
    const std::string &value) {
        if (cache == value) {
            return;
        }
        cache = value;
        updates.push_back(gui::BindingValueUpdate{
            .absolute_path = path,
            .key = key,
            .value = value,
        });
    };

    // The status timer runs every second, but the displayed strings only change
    // once a minute (or once a day / on a language switch). Skipping unchanged
    // bindings avoids re-rendering the large home widgets and the status bar on
    // every tick, which otherwise stalls touch and launch animations.
    append_if_changed(status_clock_text_cache_, SUPER_STATUS_CLOCK_PATH, "clock_text", clock_text);
    append_if_changed(status_clock_date_cache_, SUPER_STATUS_CLOCK_DATE_PATH, "clock_date_text", make_clock_date_text());
    append_if_changed(home_clock_time_cache_, SUPER_HOME_CLOCK_TIME_PATH, "clock_widget_time", clock_text);
    append_if_changed(
        home_clock_date_cache_, SUPER_HOME_CLOCK_DATE_PATH, "clock_widget_date", make_widget_date_text(chinese)
    );
    append_if_changed(
        home_clock_year_cache_, SUPER_HOME_CLOCK_YEAR_PATH, "clock_widget_year", make_widget_year_text(chinese)
    );
    append_if_changed(
        home_clock_weekday_cache_, SUPER_HOME_CLOCK_WEEKDAY_PATH, "clock_widget_weekday",
        make_widget_weekday_text(chinese)
    );
    append_if_changed(
        home_miku_kicker_cache_, SUPER_HOME_MIKU_KICKER_PATH, "miku_kicker",
        chinese ? "AI 语音助手" : "AI Voice Assistant"
    );
    append_if_changed(
        home_miku_subtitle_cache_, SUPER_HOME_MIKU_SUBTITLE_PATH, "miku_subtitle",
        chinese ? "随时待命" : "Always ready"
    );

    if (updates.empty()) {
        status_clock_cache_valid_ = true;
        return;
    }
    auto result = context_->gui().set_binding_values(updates);
    if (!result) {
        status_clock_cache_valid_ = false;
        BROOKESIA_LOGW("Failed to refresh Shell status clock: %1%", result.error());
        return;
    }
    status_clock_cache_valid_ = true;
}

void ShellApp::schedule_status_clock_timer()
{
    if (context_ == nullptr || status_clock_timer_id_ != core::INVALID_TIMER_ID) {
        return;
    }
    auto timer = context_->timer().start_delayed(SUPER_STATUS_CLOCK_TIMER_NAME, 1000);
    if (!timer) {
        BROOKESIA_LOGW("Failed to start Shell status clock timer: %1%", timer.error());
        return;
    }
    status_clock_timer_id_ = *timer;
}

void ShellApp::stop_status_clock_timer()
{
    if (context_ != nullptr && status_clock_timer_id_ != core::INVALID_TIMER_ID) {
        (void)context_->timer().stop(status_clock_timer_id_);
    }
    status_clock_timer_id_ = core::INVALID_TIMER_ID;
}

} // namespace esp_brookesia::system::super
