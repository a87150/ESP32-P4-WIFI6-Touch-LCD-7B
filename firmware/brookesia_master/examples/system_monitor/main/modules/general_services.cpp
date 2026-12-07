/*
 * SPDX-FileCopyrightText: 2025-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include <optional>

#include "sdkconfig.h"
#include "brookesia/hal_interface.hpp"
#include "brookesia/hal_adaptor.hpp"
#include "brookesia/service_manager/service/manager.hpp"
#include "private/utils.hpp"
#include "general_services.hpp"

using namespace esp_brookesia;

bool GeneralServices::init()
{
    auto &service_manager = service::ServiceManager::get_instance();
    BROOKESIA_CHECK_FALSE_RETURN(service_manager.init(), false, "Failed to initialize service manager");

    BROOKESIA_CHECK_FALSE_RETURN(service_manager.start(), false, "Failed to start service manager");

    /* Configure the audio processor (AFE only) before the HAL device is
     * brought up by the system, so the agent audio encoder can use it. */
    if (!init_audio()) {
        BROOKESIA_LOGW("Failed to configure audio processor, local keyword spotter will be unavailable");
    }

    BROOKESIA_LOGI("Service manager started successfully");

    return true;
}

bool GeneralServices::init_audio()
{
    hal::AudioProcessorConfig processor_config{};

    /* This firmware does not run code from PSRAM (CONFIG_SPIRAM_XIP_FROM_PSRAM
     * is disabled), so every audio task must keep its stack in internal RAM. */
    processor_config.playback.player_task.stack_in_ext = false;
    processor_config.encoder.recorder_task.stack_in_ext = false;
    processor_config.encoder.fetcher_task.stack_in_ext = false;
    processor_config.decoder.feeder_task.stack_in_ext = false;
    processor_config.afe.feeder_task.stack_in_ext = false;
    processor_config.afe.fetcher_task.stack_in_ext = false;

    /* The custom "Hi Miku" keyword spotter runs on the AFE's direct output.
     * Do not configure WakeNet here: a WakeNet config puts the AFE into
     * wakeup mode, which only emits audio after the built-in word fires.
     * With VAD only, the AFE stays in direct mode and the encoder receives
     * continuous 16 kHz mono PCM. */
    processor_config.afe.vad = hal::AudioProcessorAFE_VAD_Config{};
    processor_config.afe.wakenet = std::nullopt;

    return hal::AudioDevice::get_instance().set_processor_config(std::move(processor_config));
}
