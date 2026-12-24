/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "private/utils.hpp"
#include "boost/chrono.hpp"
#include "boost/thread.hpp"
#include "brookesia/lib_utils/thread_config.hpp"
#include "brookesia/gui_lvgl.hpp"
#include "brookesia/system_super.hpp"
#include "modules/general_services.hpp"
#include "modules/display.hpp"
#include "nvs.h"
#include "nvs_flash.h"
#include "esp_system.h"
#include "driver/usb_serial_jtag.h"

using namespace esp_brookesia;

#include "bt_service.h"

namespace {

const char *reset_reason_name(esp_reset_reason_t reason)
{
    switch (reason) {
    case ESP_RST_UNKNOWN:
        return "UNKNOWN";
    case ESP_RST_POWERON:
        return "POWERON";
    case ESP_RST_EXT:
        return "EXT";
    case ESP_RST_SW:
        return "SW";
    case ESP_RST_PANIC:
        return "PANIC";
    case ESP_RST_INT_WDT:
        return "INT_WDT";
    case ESP_RST_TASK_WDT:
        return "TASK_WDT";
    case ESP_RST_WDT:
        return "WDT";
    case ESP_RST_DEEPSLEEP:
        return "DEEPSLEEP";
    case ESP_RST_BROWNOUT:
        return "BROWNOUT";
    case ESP_RST_SDIO:
        return "SDIO";
    case ESP_RST_USB:
        return "USB";
    case ESP_RST_JTAG:
        return "JTAG";
    case ESP_RST_EFUSE:
        return "EFUSE";
    case ESP_RST_PWR_GLITCH:
        return "PWR_GLITCH";
    case ESP_RST_CPU_LOCKUP:
        return "CPU_LOCKUP";
    default:
        return "OTHER";
    }
}

struct ResetHistory {
    uint8_t previous;
    uint8_t current;
};

ResetHistory read_reset_history()
{
    ResetHistory history = {0xFF, 0xFF};
    nvs_handle_t handle;
    if (nvs_open("boot_diag", NVS_READONLY, &handle) == ESP_OK) {
        nvs_get_u8(handle, "previous", &history.previous);
        nvs_get_u8(handle, "current", &history.current);
        nvs_close(handle);
    }
    return history;
}

void record_reset_reason()
{
    if (nvs_flash_init() != ESP_OK) {
        return;
    }
    const auto history = read_reset_history();
    const auto current = static_cast<uint8_t>(esp_reset_reason());
    nvs_handle_t handle;
    if (nvs_open("boot_diag", NVS_READWRITE, &handle) != ESP_OK) {
        return;
    }
    nvs_set_u8(handle, "previous", history.current);
    nvs_set_u8(handle, "current", current);
    nvs_commit(handle);
    nvs_close(handle);

    BROOKESIA_LOGI(
        "Reset reason: current=%1% (%2%), previous=%3% (%4%)",
        static_cast<int>(current), reset_reason_name(static_cast<esp_reset_reason_t>(current)),
        static_cast<int>(history.current), reset_reason_name(static_cast<esp_reset_reason_t>(history.current))
    );
}

void start_reset_reason_reporter()
{
    boost::thread([]() {
        bool was_connected = false;
        bool reported = false;
        while (true) {
            const bool connected = usb_serial_jtag_is_connected();
            if (connected && !was_connected && !reported) {
                reported = true;
                const auto history = read_reset_history();
                BROOKESIA_LOGI(
                    "USB reconnected: unplug/boot reason=%1% (%2%), plug/boot reason=%3% (%4%)",
                    static_cast<int>(history.previous),
                    reset_reason_name(static_cast<esp_reset_reason_t>(history.previous)),
                    static_cast<int>(history.current),
                    reset_reason_name(static_cast<esp_reset_reason_t>(history.current))
                );
            }
            was_connected = connected;
            boost::this_thread::sleep_for(boost::chrono::milliseconds(500));
        }
    }).detach();
}

} // namespace

#if CONFIG_C6_OTA_ON_BOOT
bool c6_ota_boot_try(void);
#endif

extern "C" void app_main(void)
{
    BROOKESIA_LOGI("\n\n=== System Monitor (Brookesia 0.8) ===\n");

    record_reset_reason();

#if CONFIG_C6_OTA_ON_BOOT
    /* One-shot C6 updater for bringing the co-processor firmware in sync with
       the host. It restarts on success and returns on no-op/failure. */
    (void)c6_ota_boot_try();
#endif

    start_reset_reason_reporter();

    /* Bring up the on-board ESP32-C6 BLE controller (advertising + GAP scan). */
    bt_service_start();

    auto setup_task = []() {
        /* Initialize general services (service manager only; no audio stack). */
        BROOKESIA_CHECK_FALSE_EXIT(
            GeneralServices::get_instance().init(), "Failed to initialize general services"
        );

        /* Start display UI */
        auto &display = Display::get_instance();
        auto display_start_ret = display.start({});
        BROOKESIA_CHECK_FALSE_EXIT(display_start_ret, "Failed to start display");

        /* Create system instance */
        static std::unique_ptr<system::super::System> system_instance;
        system_instance = std::make_unique<system::super::System>();

        /* Configure system */
        system::super::System::Config config;
        config.core_config.gui_backend = std::make_unique<gui::lvgl::Backend>();
        config.core_config.environment = {
            .width_px = static_cast<int32_t>(display.width()),
            .height_px = static_cast<int32_t>(display.height()),
            .density = 1.0F,
            .font_scale = 1.0F,
            // .language = "zh_CN",
            // .theme_id = "dark",
        };

        /* Initialize and start system */
        auto init_result = system_instance->init(std::move(config));
        BROOKESIA_CHECK_FALSE_EXIT(init_result, "System init failed: %1%", init_result.error());
        auto start_result = system_instance->start();
        BROOKESIA_CHECK_FALSE_EXIT(start_result, "System start failed: %1%", start_result.error());

        BROOKESIA_LOGI("=== System Monitor Running ===");
    };
    {
        /* Setup task in a high stack size thread to avoid stack overflow */
        BROOKESIA_THREAD_CONFIG_GUARD({
            .stack_size = 40 * 1024,
        });
        boost::thread(setup_task).detach();
    }
}
