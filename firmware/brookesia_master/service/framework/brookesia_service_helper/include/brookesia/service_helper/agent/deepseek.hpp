/*
 * SPDX-FileCopyrightText: 2025-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <cstdint>

#include "brookesia/lib_utils/describe_helpers.hpp"
#include "brookesia/service_manager/helper/base.hpp"
#include "manager.hpp"

namespace esp_brookesia::service::helper {

/**
 * @brief Helper schema definitions for the DeepSeek agent service.
 */
class Deepseek: public service::helper::Base<Deepseek> {
public:
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////// The following are the service specific types and enumerations ///////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
    /**
     * @brief Runtime configuration for the DeepSeek turn-based agent backend.
     */
    struct Info {
        std::string model;    ///< Chat model identifier used for requests.
        std::string api_key;  ///< API key used for authentication.
        std::string base_url; ///< Optional API base URL (empty means api.deepseek.com).
        /// Silence window after a wake/reply before returning to wake-word standby.
        uint32_t follow_up_timeout_ms = 6000;
    };

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
/////////////////////////// The following are the types required by the Base class /////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
    enum class FunctionId : uint8_t {
        Max,
    };

    enum class EventId : uint8_t {
        Max,
    };


////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
/////////////////////////// The following are the event schemas ////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

public:
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
/////////////////////////// The following are the functions required by the Base class /////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
    /**
     * @brief Name of the DeepSeek agent service.
     *
     * @return std::string_view Stable service name.
     */
    static constexpr std::string_view get_name()
    {
        return "DeepSeek";
    }

    /**
     * @brief Get the function schemas exported by the DeepSeek agent.
     *
     * @return std::span<const service::FunctionSchema> Static schema span.
     */
    static std::span<const service::FunctionSchema> get_function_schemas()
    {
        return {};
    }

    /**
     * @brief Get the event schemas exported by the DeepSeek agent.
     *
     * @return std::span<const service::EventSchema> Static schema span.
     */
    static std::span<const service::EventSchema> get_event_schemas()
    {
        return {};
    }
};

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
/////////////////////////// The following are the describe macros //////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
BROOKESIA_DESCRIBE_STRUCT(
    Deepseek::Info, (), (model, api_key, base_url, follow_up_timeout_ms)
);
BROOKESIA_DESCRIBE_ENUM(Deepseek::FunctionId, Max);
BROOKESIA_DESCRIBE_ENUM(Deepseek::EventId, Max);

} // namespace esp_brookesia::service::helper
