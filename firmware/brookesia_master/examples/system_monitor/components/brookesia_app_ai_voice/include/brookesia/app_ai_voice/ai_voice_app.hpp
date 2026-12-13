/*
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "brookesia/gui_interface.hpp"
#include "brookesia/server_config/server_config.hpp"
#include "brookesia/service_manager/event/registry.hpp"
#include "brookesia/service_manager/service/manager.hpp"
#include "brookesia/system_core.hpp"

namespace esp_brookesia::app::ai_voice {

/**
 * @brief In-system AI voice chat app.
 *
 * Talks to the DeepSeek turn-based agent through the AgentManager service. The
 * PC agent owns the model, API key and ASR backend; the board only stores the
 * server IP/port, activates and starts the agent so the on-board wake word
 * engine can listen, and mirrors the conversation transcript on screen.
 */
class AiVoiceApp final: public system::core::IApp {
public:
    AiVoiceApp();
    ~AiVoiceApp() override;

    AiVoiceApp(const AiVoiceApp &) = delete;
    AiVoiceApp &operator=(const AiVoiceApp &) = delete;

    system::core::AppManifest get_manifest() const override;
    system::core::AppGuiDescriptor get_gui_descriptor() const override;

    std::expected<void, std::string> on_install(system::core::AppContext &context) override;
    void on_uninstall(system::core::AppContext &context) override;
    std::expected<void, std::string> on_start(system::core::AppContext &context) override;
    std::expected<void, std::string> on_stop(system::core::AppContext &context) override;
    std::expected<void, std::string> on_pause(system::core::AppContext &context) override;
    std::expected<void, std::string> on_resume(system::core::AppContext &context) override;
    std::expected<void, std::string> on_timer(
        system::core::AppContext &context,
        system::core::TimerId timer_id,
        std::string_view name
    ) override;

private:
    enum class EditField {
        None,
        Host,
        Port,
        FollowUp,
    };

    void load_settings();
    void save_settings() const;
    bool has_server() const;
    void apply_agent_settings(system::core::AppContext &context);
    void subscribe_actions(system::core::AppContext &context);
    void subscribe_agent_events();
    void start_conversation(system::core::AppContext &context);
    void sleep_conversation(system::core::AppContext &context);
    void stop_conversation(system::core::AppContext &context);
    void interrupt_conversation(system::core::AppContext &context);
    void open_settings(system::core::AppContext &context);
    void close_settings(system::core::AppContext &context);
    void edit_field(system::core::AppContext &context, EditField field);
    void handle_keyboard_result(const system::core::KeyboardResult &result);
    void refresh_settings_ui(system::core::AppContext &context);
    void refresh_status(system::core::AppContext &context);
    void apply_status_text(system::core::AppContext &context, const std::string &text);
    void set_status_text(system::core::AppContext &context, const std::string &text);
    void set_hint_text(system::core::AppContext &context, const std::string &text);

    system::core::AppContext *context_ = nullptr;
    server_config::ServerConfig server_;
    EditField editing_field_ = EditField::None;
    system::core::KeyboardRequestId keyboard_request_id_ =
        system::core::INVALID_KEYBOARD_REQUEST_ID;
    std::vector<service::EventRegistry::SignalConnection> agent_connections_;
    std::vector<gui::ScopedConnection> action_connections_;
    service::ServiceBinding agent_binding_;
    bool foreground_ = false;
    bool conversation_started_ = false;
    bool starting_ = false;
    uint32_t start_generation_ = 0;
    bool background_listening_ = true;
    int follow_up_seconds_ = 6;
    bool restart_pending_ = false;
    bool wake_pending_ = false;
    bool speaking_ = false;
    bool listening_ = false;
    bool thinking_ = false;
    std::string last_status_;
    std::string pending_status_;
    uint32_t pending_status_since_ms_ = 0;
    uint32_t status_hold_until_ms_ = 0;
    uint32_t thinking_since_ms_ = 0;
};

/**
 * @brief Provider that instantiates the AI voice app.
 */
class AiVoiceAppProvider final: public system::core::IAppProvider {
public:
    system::core::AppManifest get_manifest() const override
    {
        static const AiVoiceApp prototype;
        return prototype.get_manifest();
    }

    std::shared_ptr<system::core::IApp> create_app() override
    {
        return std::make_shared<AiVoiceApp>();
    }
};

} // namespace esp_brookesia::app::ai_voice
