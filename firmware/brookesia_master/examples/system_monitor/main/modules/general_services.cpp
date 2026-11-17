/*
 * SPDX-FileCopyrightText: 2025-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include "sdkconfig.h"
#include "brookesia/hal_interface.hpp"
#include "brookesia/hal_adaptor.hpp"
#include "brookesia/service_manager/service/manager.hpp"
#include "private/utils.hpp"
#include "general_services.hpp"

using namespace esp_brookesia;

namespace {

/* Wake-word model generated into the dedicated "model" partition. */
constexpr const char *AUDIO_WAKEUP_WORD_MODEL_PARTITION_LABEL = "model";
constexpr const char *AUDIO_WAKEUP_WORD_MN_LANGUAGE = "cn";
constexpr uint32_t AUDIO_WAKEUP_START_TIMEOUT_MS = 30000;
constexpr uint32_t AUDIO_WAKEUP_END_TIMEOUT_MS = 30000;

} // namespace

bool GeneralServices::init()
{
    auto &service_manager = service::ServiceManager::get_instance();
    BROOKESIA_CHECK_FALSE_RETURN(service_manager.init(), false, "Failed to initialize service manager");

    BROOKESIA_CHECK_FALSE_RETURN(service_manager.start(), false, "Failed to start service manager");

    /* Configure the audio processor (AFE + wake word) before the HAL device
     * is brought up by the system, so the agent audio encoder can use it. */
    if (!init_audio()) {
        BROOKESIA_LOGW("Failed to configure audio processor, wake word will be unavailable");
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

    processor_config.afe.vad = hal::AudioProcessorAFE_VAD_Config{};
    processor_config.afe.wakenet = hal::AudioProcessorAFE_WakeNetConfig{
        .model_partition_label = AUDIO_WAKEUP_WORD_MODEL_PARTITION_LABEL,
        .mn_language = AUDIO_WAKEUP_WORD_MN_LANGUAGE,
        .start_timeout_ms = AUDIO_WAKEUP_START_TIMEOUT_MS,
        .end_timeout_ms = AUDIO_WAKEUP_END_TIMEOUT_MS,
    };

    return hal::AudioDevice::get_instance().set_processor_config(std::move(processor_config));
}
