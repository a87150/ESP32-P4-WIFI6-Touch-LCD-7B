/*
 * SPDX-License-Identifier: Apache-2.0
 */
#include "brookesia/app_ai_voice/ai_voice_app.hpp"

#include <algorithm>
#include <charconv>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"

#include "brookesia/service_helper/agent/deepseek.hpp"
#include "brookesia/service_helper/agent/manager.hpp"
#include "private/utils.hpp"

namespace esp_brookesia::app::ai_voice {

using namespace esp_brookesia::system;

using AgentHelper = service::helper::AgentManager;
using DeepseekHelper = service::helper::Deepseek;

namespace {

constexpr const char *APP_ID = "brookesia.waveshare.ai_voice";
constexpr const char *APP_NAME = "AI Voice";
constexpr const char *APP_NAME_ZH_CN = "AI 语音助手";
constexpr const char *APP_ICON_ID = "launcher_icon";
constexpr const char *GUI_ROOT = "res/root.json";
constexpr const char *AI_FLOW_ID = "ai_voice_flow";
constexpr const char *UI_TIMER_NAME = "ai_status";
constexpr int32_t UI_PERIOD_MS = 500;

/* The PC agent owns the real model/key/ASR settings. The agent helper only
 * needs a syntactically valid key and a model name; the relay replaces both. */
constexpr const char *RELAY_MODEL = "deepseek-flash";
constexpr const char *RELAY_API_KEY = "local";

constexpr const char *PATH_STATUS = "/ai_voice/page/header/status";
constexpr const char *PATH_USER_TEXT = "/ai_voice/page/card/user_text";
constexpr const char *PATH_AGENT_TEXT = "/ai_voice/page/card/agent_text";
constexpr const char *PATH_HINT = "/ai_voice/page/card/hint";

constexpr const char *PATH_SETTINGS_HOST = "/ai_settings/page/card/server_host/value_box/value";
constexpr const char *PATH_SETTINGS_PORT = "/ai_settings/page/card/server_port/value_box/value";
constexpr const char *PATH_SETTINGS_FOLLOW_UP =
    "/ai_settings/page/card/follow_up/value_box/value";
constexpr const char *PATH_SETTINGS_BACKGROUND_STATE =
    "/ai_settings/page/card/background_listen/state";
constexpr const char *PATH_SETTINGS_BACKGROUND_SUBTITLE =
    "/ai_settings/page/card/background_listen/text/subtitle";
constexpr const char *PATH_SETTINGS_HINT = "/ai_settings/page/hint";

constexpr const char *ACTION_STOP = "ai.stop";
constexpr const char *ACTION_SETTINGS_OPEN = "ai.settings.open";
constexpr const char *ACTION_SETTINGS_CLOSE = "ai.settings.close";
constexpr const char *ACTION_EDIT_HOST = "ai.edit.server_host";
constexpr const char *ACTION_EDIT_PORT = "ai.edit.server_port";
constexpr const char *ACTION_EDIT_FOLLOW_UP = "ai.edit.follow_up";
constexpr const char *ACTION_TOGGLE_BACKGROUND = "ai.toggle.background";

/* The AI voice app owns these preferences; keep them out of ServerConfig so
 * the System Monitor app's address edits cannot reset them. Default false:
 * leaving the app must stop the local KWS so room noise cannot wake it. */
constexpr const char *NVS_NAMESPACE_AI = "ai_voice";
/* v2 key intentionally changes the NVS name. The old default was enabled,
 * so boards that never opened Settings still kept the KWS running after the
 * user left the app and could wake on room noise. A missing v2 key means the
 * safe production default: background listening off. */
constexpr const char *NVS_KEY_BACKGROUND_LISTEN = "bg_listen2";
constexpr const char *NVS_KEY_FOLLOW_UP_SECONDS = "follow_up_s";
constexpr int DEFAULT_FOLLOW_UP_SECONDS = 6;
constexpr int MIN_FOLLOW_UP_SECONDS = 3;
constexpr int MAX_FOLLOW_UP_SECONDS = 30;

constexpr const char *FLOW_ACTION_OPEN_SETTINGS = "open_settings";
constexpr const char *FLOW_ACTION_CLOSE_SETTINGS = "close_settings";

uint32_t now_ms()
{
    return static_cast<uint32_t>(xTaskGetTickCount() * portTICK_PERIOD_MS);
}

bool load_background_listening()
{
    nvs_handle_t handle;
    if (nvs_open(NVS_NAMESPACE_AI, NVS_READONLY, &handle) != ESP_OK) {
        return false;
    }
    uint8_t value = 0;
    const esp_err_t result = nvs_get_u8(handle, NVS_KEY_BACKGROUND_LISTEN, &value);
    nvs_close(handle);
    return (result == ESP_OK) ? (value != 0) : false;
}

void save_background_listening(bool enabled)
{
    nvs_handle_t handle;
    if (nvs_open(NVS_NAMESPACE_AI, NVS_READWRITE, &handle) != ESP_OK) {
        return;
    }
    if (nvs_set_u8(handle, NVS_KEY_BACKGROUND_LISTEN, enabled ? 1 : 0) == ESP_OK) {
        (void)nvs_commit(handle);
    }
    nvs_close(handle);
}

int load_follow_up_seconds()
{
    nvs_handle_t handle;
    if (nvs_open(NVS_NAMESPACE_AI, NVS_READONLY, &handle) != ESP_OK) {
        return DEFAULT_FOLLOW_UP_SECONDS;
    }
    uint8_t value = DEFAULT_FOLLOW_UP_SECONDS;
    const esp_err_t result = nvs_get_u8(handle, NVS_KEY_FOLLOW_UP_SECONDS, &value);
    nvs_close(handle);
    if (result != ESP_OK) {
        return DEFAULT_FOLLOW_UP_SECONDS;
    }
    return std::clamp<int>(value, MIN_FOLLOW_UP_SECONDS, MAX_FOLLOW_UP_SECONDS);
}

void save_follow_up_seconds(int seconds)
{
    const int clamped = std::clamp(seconds, MIN_FOLLOW_UP_SECONDS, MAX_FOLLOW_UP_SECONDS);
    nvs_handle_t handle;
    if (nvs_open(NVS_NAMESPACE_AI, NVS_READWRITE, &handle) != ESP_OK) {
        return;
    }
    if (nvs_set_u8(handle, NVS_KEY_FOLLOW_UP_SECONDS, static_cast<uint8_t>(clamped)) == ESP_OK) {
        (void)nvs_commit(handle);
    }
    nvs_close(handle);
}

std::string general_state_text(const std::string &state)
{
    if (state == "TimeSyncing") {
        return "同步时间…";
    }
    if (state == "Ready") {
        return "待机";
    }
    if ((state == "Activating") || (state == "Activated") || (state == "Starting")) {
        return "启动中…";
    }
    if (state == "Started") {
        return "对话中";
    }
    if (state == "Sleeping") {
        return "休眠中…";
    }
    if (state == "Slept") {
        return "已休眠";
    }
    if (state == "WakingUp") {
        return "唤醒中…";
    }
    if (state == "Stopping") {
        return "停止中…";
    }
    return state.empty() ? "未知" : state;
}

std::string provider_hint_text(int follow_up_seconds)
{
    return "本地唤醒「Hi Miku」；回答后 " + std::to_string(follow_up_seconds) +
           " 秒内可直接追问，没说话就回到待唤醒；说「再见 / さようなら / goodbye」结束";
}

} // namespace

AiVoiceApp::AiVoiceApp() = default;

AiVoiceApp::~AiVoiceApp() = default;

system::core::AppManifest AiVoiceApp::get_manifest() const
{
    return {
        .id = APP_ID,
        .name = APP_NAME,
        .localized_names = {
            {"zh_CN", APP_NAME_ZH_CN},
        },
        .version = "1.0.0",
        .kind = system::core::AppKind::Native,
        .visible = true,
        .preload_dom = true,
        .icon_id = APP_ICON_ID,
        .supported_systems = {},
        .icon_path = "",
        .runtime_type = runtime::BackendType::Unknown,
        .app_path = "",
        .entry = "",
        .resource_dir = APP_ID,
        .arguments = {},
    };
}

system::core::AppGuiDescriptor AiVoiceApp::get_gui_descriptor() const
{
    return {
        .root_kind = system::core::GuiRootKind::File,
        .root = GUI_ROOT,
        .resources = {},
        .screen_flows = {
            system::core::GuiScreenFlowEntry{
                .screen_flow = AI_FLOW_ID,
                .layer = system::core::GuiAppLayer::AppDefault,
            },
        },
    };
}

std::expected<void, std::string> AiVoiceApp::on_install(system::core::AppContext &)
{
    BROOKESIA_LOGI("AI voice app installed");
    return {};
}

void AiVoiceApp::on_uninstall(system::core::AppContext &)
{
}

std::expected<void, std::string> AiVoiceApp::on_start(system::core::AppContext &context)
{
    BROOKESIA_LOGI("AI voice app started");

    /* The assistant is Chinese-first. Select the zh_CN font before binding any
     * text so dynamic ASR/LLM output is not rendered with the Latin-only
     * default font (missing glyphs show up as 'x'). */
    auto language_result = context.gui().set_language("zh_CN", true);
    if (!language_result) {
        BROOKESIA_LOGW("Failed to switch AI voice language to zh_CN: %1%", language_result.error());
    }

    context_ = &context;
    foreground_ = true;
    conversation_started_ = false;
    starting_ = false;
    start_generation_++;
    restart_pending_ = false;
    wake_pending_ = false;
    speaking_ = false;
    listening_ = false;
    thinking_ = false;
    last_status_.clear();
    pending_status_.clear();
    pending_status_since_ms_ = 0;
    status_hold_until_ms_ = 0;
    thinking_since_ms_ = 0;
    editing_field_ = EditField::None;
    keyboard_request_id_ = system::core::INVALID_KEYBOARD_REQUEST_ID;

    load_settings();
    BROOKESIA_LOGI(
        "AI voice background listening=%d", background_listening_ ? 1 : 0
    );

    /* Binding starts the AgentManager service (services are started on first
     * bind) and keeps it alive while the app is in the foreground. */
    agent_binding_ = service::ServiceManager::get_instance().bind(AgentHelper::get_name().data());
    if (!agent_binding_.is_valid()) {
        BROOKESIA_LOGW("Failed to bind the agent manager service");
    }

    subscribe_actions(context);
    subscribe_agent_events();

    refresh_settings_ui(context);
    (void)context.gui().set_binding_value(PATH_USER_TEXT, "ai_user_text", "");
    refresh_status(context);

    auto timer = context.timer().start_periodic(UI_TIMER_NAME, UI_PERIOD_MS);
    if (!timer) {
        BROOKESIA_LOGW("Failed to start AI status timer: %1%", timer.error());
    }

    if (!has_server()) {
        set_status_text(context, "未配置");
        (void)context.gui().set_binding_value(
            PATH_AGENT_TEXT, "ai_agent_text", "请先设置电脑服务器的 IP 和端口"
        );
        set_hint_text(context, "点「设置」填写电脑 IP 和端口；模型、Key 在电脑端配置");
        open_settings(context);
    } else {
        (void)context.gui().set_binding_value(
            PATH_AGENT_TEXT, "ai_agent_text", "说「Hi Miku」唤醒，之后可以连续对话"
        );
        set_hint_text(context, provider_hint_text(follow_up_seconds_));
        start_conversation(context);
    }

    return {};
}

std::expected<void, std::string> AiVoiceApp::on_stop(system::core::AppContext &context)
{
    BROOKESIA_LOGI("AI voice app stopped");

    foreground_ = false;
    restart_pending_ = false;
    wake_pending_ = false;
    start_generation_++;
    /* Do not send Stop from on_stop: the system tears down the agent binding
     * immediately afterwards, and a Stop racing that teardown can panic in the
     * audio/KWS cleanup. The service shutdown already stops the agent safely. */
    conversation_started_ = false;
    starting_ = false;
    action_connections_.clear();
    agent_connections_.clear();
    agent_binding_ = service::ServiceBinding();
    context_ = nullptr;
    return {};
}

std::expected<void, std::string> AiVoiceApp::on_pause(system::core::AppContext &context)
{
    foreground_ = false;

    /* The setting only controls what happens after the user leaves this app.
     * Foreground listening is always available, and closing the app stops the
     * session regardless. */
    if (!background_listening_ && (conversation_started_ || starting_)) {
        BROOKESIA_LOGI("AI voice app paused; background listening disabled, sleeping session");
        sleep_conversation(context);
    } else {
        BROOKESIA_LOGI("AI voice app paused, keeping the conversation alive in background");
    }
    return {};
}

std::expected<void, std::string> AiVoiceApp::on_resume(system::core::AppContext &context)
{
    BROOKESIA_LOGI("AI voice app resumed");

    foreground_ = true;

    /* The server may have been edited in the System Monitor app while this app
     * was in the background. Apply the shared address immediately. */
    const auto previous = server_;
    load_settings();
    if ((server_.host != previous.host) || (server_.port != previous.port)) {
        if (conversation_started_ || starting_) {
            restart_pending_ = true;
            sleep_conversation(context);
        }
    }

    refresh_settings_ui(context);
    refresh_status(context);

    if (!conversation_started_ && !restart_pending_ && has_server()) {
        start_conversation(context);
    }
    return {};
}

std::expected<void, std::string> AiVoiceApp::on_timer(
    system::core::AppContext &context, system::core::TimerId, std::string_view name
)
{
    if (name == UI_TIMER_NAME) {
        refresh_status(context);
    }
    return {};
}

void AiVoiceApp::load_settings()
{
    server_ = {};
    if (!server_config::load(server_)) {
        server_ = {};
        BROOKESIA_LOGW("AI voice: no server IP/port configured");
    }
    background_listening_ = load_background_listening();
    follow_up_seconds_ = load_follow_up_seconds();
}

void AiVoiceApp::save_settings() const
{
    if (!server_config::save(server_)) {
        BROOKESIA_LOGW("AI voice: failed to save the server address");
    }
    save_background_listening(background_listening_);
    save_follow_up_seconds(follow_up_seconds_);
}

bool AiVoiceApp::has_server() const
{
    return server_.valid();
}

void AiVoiceApp::apply_agent_settings(system::core::AppContext &context)
{
    (void)context;

    if (!AgentHelper::is_available()) {
        BROOKESIA_LOGW("Agent manager service is not available");
        return;
    }

    const std::string base_url = server_config::base_url(server_);
    if (base_url.empty()) {
        BROOKESIA_LOGW("AI voice: server address is empty");
        return;
    }

    DeepseekHelper::Info info{
        .model = RELAY_MODEL,
        .api_key = RELAY_API_KEY,
        .base_url = base_url,
        .follow_up_timeout_ms = static_cast<uint32_t>(follow_up_seconds_) * 1000U,
    };
    auto set_info_result = AgentHelper::call_function_sync(
                               AgentHelper::FunctionId::SetAgentInfo,
                               DeepseekHelper::get_name().data(),
                               BROOKESIA_DESCRIBE_TO_JSON(info).as_object()
                           );
    if (!set_info_result) {
        BROOKESIA_LOGE("Failed to set DeepSeek agent info: %1%", set_info_result.error());
    }

    auto set_target_result = AgentHelper::call_function_sync(
                                 AgentHelper::FunctionId::SetTargetAgent,
                                 DeepseekHelper::get_name().data()
                             );
    if (!set_target_result) {
        BROOKESIA_LOGW("Failed to set target agent: %1%", set_target_result.error());
    }

    auto set_mode_result = AgentHelper::call_function_sync(
                               AgentHelper::FunctionId::SetChatMode,
                               BROOKESIA_DESCRIBE_TO_STR(AgentHelper::ChatMode::HalfDuplex)
                           );
    if (!set_mode_result) {
        BROOKESIA_LOGW("Failed to set half-duplex chat mode: %1%", set_mode_result.error());
    }
    BROOKESIA_LOGI("Using DeepSeek turn-based agent through %s", base_url.c_str());
}

void AiVoiceApp::subscribe_actions(system::core::AppContext &context)
{
    std::vector<system::core::GuiActionHandlerSubscription> subscriptions;

    subscriptions.push_back({
        .action = ACTION_SETTINGS_OPEN,
        .handler = [this](const gui::Event &) {
            if (context_ != nullptr) {
                open_settings(*context_);
            }
        },
    });
    subscriptions.push_back({
        .action = ACTION_SETTINGS_CLOSE,
        .handler = [this](const gui::Event &) {
            if (context_ != nullptr) {
                close_settings(*context_);
            }
        },
    });
    subscriptions.push_back({
        .action = ACTION_STOP,
        .handler = [this](const gui::Event &) {
            if (context_ != nullptr) {
                interrupt_conversation(*context_);
            }
        },
    });
    subscriptions.push_back({
        .action = ACTION_EDIT_HOST,
        .handler = [this](const gui::Event &) {
            if (context_ != nullptr) {
                edit_field(*context_, EditField::Host);
            }
        },
    });
    subscriptions.push_back({
        .action = ACTION_EDIT_PORT,
        .handler = [this](const gui::Event &) {
            if (context_ != nullptr) {
                edit_field(*context_, EditField::Port);
            }
        },
    });
    subscriptions.push_back({
        .action = ACTION_EDIT_FOLLOW_UP,
        .handler = [this](const gui::Event &) {
            if (context_ != nullptr) {
                edit_field(*context_, EditField::FollowUp);
            }
        },
    });
    subscriptions.push_back({
        .action = ACTION_TOGGLE_BACKGROUND,
        .handler = [this](const gui::Event &) {
            background_listening_ = !background_listening_;
            save_settings();
            BROOKESIA_LOGI(
                "AI voice background listening %s",
                background_listening_ ? "enabled" : "disabled"
            );
            if (context_ != nullptr) {
                refresh_settings_ui(*context_);
            }
        },
    });
    action_connections_ = context.gui().subscribe_actions(subscriptions);
    if (action_connections_.empty()) {
        BROOKESIA_LOGW("Failed to subscribe AI app actions");
    }
}

void AiVoiceApp::subscribe_agent_events()
{
    agent_connections_.clear();

    if (!AgentHelper::is_available()) {
        BROOKESIA_LOGW("Agent manager service is not available, skip event subscription");
        return;
    }

    auto general_event_slot = [this](
                                  const std::string &, const std::string & general_event, bool is_unexpected
                              ) {
        if (context_ == nullptr) {
            return;
        }
        if (general_event == "Stopped") {
            conversation_started_ = false;
            starting_ = false;
            speaking_ = false;
            listening_ = false;
            thinking_ = false;
            thinking_since_ms_ = 0;
            set_status_text(*context_, is_unexpected ? "连接已断开" : "已停止");
            if (restart_pending_ && has_server()) {
                restart_pending_ = false;
                start_conversation(*context_);
                return;
            }
        } else if (general_event == "Slept") {
            conversation_started_ = false;
            starting_ = false;
            speaking_ = false;
            listening_ = false;
            thinking_ = false;
            thinking_since_ms_ = 0;
            if (restart_pending_ && has_server()) {
                BROOKESIA_LOGI("Agent slept; stopping before restarting with new settings");
                stop_conversation(*context_);
                return;
            }
            if (wake_pending_ && has_server()) {
                BROOKESIA_LOGI("Agent slept; waking for the resumed app");
                wake_pending_ = false;
                start_conversation(*context_);
                return;
            }
            set_status_text(*context_, "已暂停");
        } else if (general_event == "Awake") {
            conversation_started_ = true;
            starting_ = false;
            restart_pending_ = false;
            wake_pending_ = false;
            thinking_ = false;
            thinking_since_ms_ = 0;
        } else if (general_event == "Started") {
            conversation_started_ = true;
            starting_ = false;
            restart_pending_ = false;
            wake_pending_ = false;
            thinking_ = false;
            thinking_since_ms_ = 0;
        }
        refresh_status(*context_);
    };
    auto general_event_connection =
        AgentHelper::subscribe_event(AgentHelper::EventId::GeneralEventHappened, general_event_slot);
    if (general_event_connection.connected()) {
        agent_connections_.push_back(std::move(general_event_connection));
    }

    auto speaking_slot = [this](const std::string &, bool is_speaking) {
        speaking_ = is_speaking;
        if (is_speaking) {
            thinking_ = false;
            thinking_since_ms_ = 0;
        }
        if (context_ != nullptr) {
            refresh_status(*context_);
        }
    };
    auto speaking_connection =
        AgentHelper::subscribe_event(AgentHelper::EventId::SpeakingStatusChanged, speaking_slot);
    if (speaking_connection.connected()) {
        agent_connections_.push_back(std::move(speaking_connection));
    }

    auto listening_slot = [this](const std::string &, bool is_listening) {
        listening_ = is_listening;
        if (is_listening) {
            thinking_ = false;
            thinking_since_ms_ = 0;
        }
        if (context_ != nullptr) {
            refresh_status(*context_);
        }
    };
    auto listening_connection =
        AgentHelper::subscribe_event(AgentHelper::EventId::ListeningStatusChanged, listening_slot);
    if (listening_connection.connected()) {
        agent_connections_.push_back(std::move(listening_connection));
    }

    auto agent_text_slot = [this](const std::string &, const std::string & text) {
        if (!foreground_ || context_ == nullptr || text.empty()) {
            return;
        }
        (void)context_->gui().set_binding_value(PATH_AGENT_TEXT, "ai_agent_text", text);
        /* The agent reports ASR/chat failures through the transcript channel.
         * Clear the transient thinking state immediately instead of leaving
         * the status stuck for the full timeout. */
        if ((text.rfind("语音识别失败", 0) == 0) ||
                (text.rfind("网络请求失败", 0) == 0) ||
                (text.rfind("PC 服务未连接", 0) == 0)) {
            thinking_ = false;
            thinking_since_ms_ = 0;
            refresh_status(*context_);
        }
    };
    auto agent_text_connection =
        AgentHelper::subscribe_event(AgentHelper::EventId::AgentSpeakingTextGot, agent_text_slot);
    if (agent_text_connection.connected()) {
        agent_connections_.push_back(std::move(agent_text_connection));
    }

    auto user_text_slot = [this](const std::string &, const std::string & text) {
        if (!foreground_ || context_ == nullptr || text.empty()) {
            return;
        }
        (void)context_->gui().set_binding_value(PATH_USER_TEXT, "ai_user_text", "你：" + text);
        thinking_ = true;
        thinking_since_ms_ = now_ms();
        refresh_status(*context_);
    };
    auto user_text_connection =
        AgentHelper::subscribe_event(AgentHelper::EventId::UserSpeakingTextGot, user_text_slot);
    if (user_text_connection.connected()) {
        agent_connections_.push_back(std::move(user_text_connection));
    }
}

void AiVoiceApp::start_conversation(system::core::AppContext &context)
{
    if (!AgentHelper::is_available()) {
        set_status_text(context, "代理服务不可用");
        return;
    }
    if (!has_server()) {
        set_status_text(context, "未配置");
        set_hint_text(context, "点「设置」填写电脑 IP 和端口；模型、Key 在电脑端配置");
        return;
    }
    if (conversation_started_ || starting_) {
        return;
    }

    /* Reopening the app right after leaving it can race the previous Stop.
     * The agent state machine rejects Start while it is still Stopping, which
     * used to leave the screen on "停止中" with no working wake word. Wait for
     * the Stopped event and retry from there instead. */
    auto state_result = AgentHelper::call_function_sync<std::string>(
                            AgentHelper::FunctionId::GetGeneralState
                        );
    const std::string state = state_result ? state_result.value() : std::string();
    if (state == "Started") {
        conversation_started_ = true;
        starting_ = false;
        wake_pending_ = false;
        refresh_status(context);
        return;
    }
    if (state == "Slept") {
        BROOKESIA_LOGI("Agent is asleep; waking it");
        starting_ = true;
        wake_pending_ = false;
        set_status_text(context, "唤醒中…");
        const uint32_t generation = ++start_generation_;
        auto wake_result = AgentHelper::call_function_async(
                               AgentHelper::FunctionId::TriggerGeneralAction,
                               BROOKESIA_DESCRIBE_TO_STR(AgentHelper::GeneralAction::WakeUp),
                               [this, generation](service::FunctionResult &&result) {
            if ((generation != start_generation_) || (context_ == nullptr)) {
                return;
            }
            if (!result.success) {
                BROOKESIA_LOGE("Failed to wake agent: %1%", result.error_message);
                starting_ = false;
                conversation_started_ = false;
                set_status_text(*context_, "唤醒失败");
                set_hint_text(*context_, result.error_message);
            }
            /* The Awake/Started event completes the transition. */
        }
                           );
        if (!wake_result) {
            starting_ = false;
            set_status_text(context, "唤醒失败");
        }
        return;
    }
    if (state == "Sleeping") {
        BROOKESIA_LOGI("Agent is sleeping; will wake after the Slept event");
        wake_pending_ = true;
        set_status_text(context, "休眠中…");
        return;
    }
    if (state == "WakingUp") {
        starting_ = true;
        set_status_text(context, "唤醒中…");
        return;
    }
    if (state == "Stopping") {
        BROOKESIA_LOGI("Agent is still stopping; will start after the Stopped event");
        restart_pending_ = true;
        set_status_text(context, "正在停止，稍后自动启动…");
        return;
    }
    if (state == "Starting") {
        BROOKESIA_LOGI("Agent is already starting; waiting for the Started event");
        starting_ = true;
        set_status_text(context, "启动中…");
        return;
    }

    apply_agent_settings(context);

    const uint32_t generation = ++start_generation_;
    starting_ = true;
    set_status_text(context, "启动中…");

    auto activate_result = AgentHelper::call_function_async(
                               AgentHelper::FunctionId::TriggerGeneralAction,
                               BROOKESIA_DESCRIBE_TO_STR(AgentHelper::GeneralAction::Activate),
                               [this, generation](service::FunctionResult &&result) {
        if ((generation != start_generation_) || (context_ == nullptr)) {
            return;
        }
        if (!result.success) {
            BROOKESIA_LOGE("Failed to activate agent: %1%", result.error_message);
            starting_ = false;
            conversation_started_ = false;
            if (context_ != nullptr) {
                set_status_text(*context_, "激活失败");
                set_hint_text(*context_, result.error_message);
            }
            return;
        }
        if (context_ != nullptr) {
            set_status_text(*context_, "启动中…");
        }
        auto start_result = AgentHelper::call_function_async(
                                AgentHelper::FunctionId::TriggerGeneralAction,
                                BROOKESIA_DESCRIBE_TO_STR(AgentHelper::GeneralAction::Start),
                                [this, generation](service::FunctionResult &&start) {
            if ((generation != start_generation_) || (context_ == nullptr)) {
                return;
            }
            starting_ = false;
            if (!start.success) {
                BROOKESIA_LOGE("Failed to start agent: %1%", start.error_message);
                conversation_started_ = false;
                if (context_ != nullptr) {
                    set_status_text(*context_, "启动失败");
                    set_hint_text(*context_, start.error_message);
                }
                return;
            }
            conversation_started_ = true;
        }
                            );
        if (!start_result) {
            starting_ = false;
            if (context_ != nullptr) {
                set_status_text(*context_, "启动失败");
            }
        }
    }
                           );
    if (!activate_result) {
        starting_ = false;
        set_status_text(context, "启动失败");
        return;
    }
}

void AiVoiceApp::sleep_conversation(system::core::AppContext &context)
{
    start_generation_++;
    if (AgentHelper::is_available()) {
        AgentHelper::call_function_async(
            AgentHelper::FunctionId::TriggerGeneralAction,
            BROOKESIA_DESCRIBE_TO_STR(AgentHelper::GeneralAction::Sleep)
        );
    }
    conversation_started_ = false;
    starting_ = false;
    speaking_ = false;
    listening_ = false;
    thinking_ = false;
    thinking_since_ms_ = 0;
    set_status_text(context, "已暂停");
}

void AiVoiceApp::stop_conversation(system::core::AppContext &context)
{
    start_generation_++;
    if (AgentHelper::is_available()) {
        /* Only used after the agent is already asleep, so audio/KWS are down. */
        AgentHelper::call_function_async(
            AgentHelper::FunctionId::TriggerGeneralAction,
            BROOKESIA_DESCRIBE_TO_STR(AgentHelper::GeneralAction::Stop)
        );
    }
    conversation_started_ = false;
    starting_ = false;
    speaking_ = false;
    listening_ = false;
    thinking_ = false;
    thinking_since_ms_ = 0;
    set_status_text(context, "已停止");
}

void AiVoiceApp::interrupt_conversation(system::core::AppContext &context)
{
    /* The on-screen stop button only cancels the current turn. Do not tear the
     * agent down here: stopping the audio encoder/decoder while the TTS
     * playback task is still feeding it can crash the device. The agent keeps
     * running and returns to the initial wake-word standby state, so saying
     * "Hi Miku" works again without pressing another button. */
    if (AgentHelper::is_available()) {
        AgentHelper::call_function_async(AgentHelper::FunctionId::InterruptSpeaking);
    }
    speaking_ = false;
    listening_ = false;
    thinking_ = false;
    thinking_since_ms_ = 0;
    set_status_text(context, "待唤醒（Hi Miku）");
}

void AiVoiceApp::open_settings(system::core::AppContext &context)
{
    auto result = context.gui().trigger_screen_flow(AI_FLOW_ID, FLOW_ACTION_OPEN_SETTINGS);
    if (!result) {
        BROOKESIA_LOGW("Failed to open AI settings screen: %1%", result.error());
    } else {
        BROOKESIA_LOGI("AI settings screen opened");
        refresh_settings_ui(context);
    }
}
void AiVoiceApp::close_settings(system::core::AppContext &context)
{
    auto result = context.gui().trigger_screen_flow(AI_FLOW_ID, FLOW_ACTION_CLOSE_SETTINGS);
    if (!result) {
        BROOKESIA_LOGW("Failed to close AI settings screen: %1%", result.error());
    } else {
        BROOKESIA_LOGI("AI settings screen closed");
    }

    if (has_server() && !conversation_started_ && !restart_pending_) {
        (void)context.gui().set_binding_value(
            PATH_AGENT_TEXT, "ai_agent_text", "说「Hi Miku」唤醒，之后可以连续对话"
        );
        set_hint_text(context, provider_hint_text(follow_up_seconds_));
        start_conversation(context);
    }
}

void AiVoiceApp::edit_field(system::core::AppContext &context, EditField field)
{
    if (keyboard_request_id_ != system::core::INVALID_KEYBOARD_REQUEST_ID) {
        return;
    }

    system::core::KeyboardRequestOptions options;
    switch (field) {
    case EditField::Host:
        options.title = "服务器 IP";
        options.initial_text = server_.host;
        options.max_length = 64;
        break;
    case EditField::Port:
        options.title = "端口";
        options.initial_text = std::to_string(server_.port);
        options.max_length = 5;
        break;
    case EditField::FollowUp:
        options.title = "追问等待（秒）";
        options.initial_text = std::to_string(follow_up_seconds_);
        options.max_length = 2;
        break;
    default:
        return;
    }
    options.placeholder = "请输入";
    options.mode = (field == EditField::FollowUp) ? "number" : "text";
    options.allowed_modes = {"text", "upper", "number", "special"};

    editing_field_ = field;
    auto request = context.system_service().show_keyboard(
                       std::move(options), [this](const system::core::KeyboardResult & result) {
        handle_keyboard_result(result);
    }
                   );
    if (!request) {
        editing_field_ = EditField::None;
        BROOKESIA_LOGW("Failed to show keyboard: %1%", request.error());
        return;
    }
    keyboard_request_id_ = *request;
}

void AiVoiceApp::handle_keyboard_result(const system::core::KeyboardResult &result)
{
    if (keyboard_request_id_ == system::core::INVALID_KEYBOARD_REQUEST_ID ||
            result.request_id != keyboard_request_id_) {
        return;
    }

    keyboard_request_id_ = system::core::INVALID_KEYBOARD_REQUEST_ID;
    const auto field = editing_field_;
    editing_field_ = EditField::None;

    if (!result.confirmed) {
        return;
    }

    switch (field) {
    case EditField::Host: {
        server_config::ServerConfig parsed;
        if (!server_config::parse_address(result.text, parsed, server_.port)) {
            if (context_ != nullptr) {
                set_hint_text(*context_, "IP 格式不正确，例如 192.168.5.10 或 192.168.5.10:8787");
            }
            return;
        }
        server_ = std::move(parsed);
        break;
    }
    case EditField::Port: {
        const std::string &text = result.text;
        int value = 0;
        const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
        if ((parsed.ec != std::errc()) || (parsed.ptr != text.data() + text.size()) ||
                (value <= 0) || (value > 65535)) {
            if (context_ != nullptr) {
                set_hint_text(*context_, "端口应为 1-65535，例如 8787");
            }
            return;
        }
        server_.port = static_cast<uint16_t>(value);
        break;
    }
    case EditField::FollowUp: {
        const std::string &text = result.text;
        int value = 0;
        const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
        if ((parsed.ec != std::errc()) || (parsed.ptr != text.data() + text.size()) ||
                (value < MIN_FOLLOW_UP_SECONDS) || (value > MAX_FOLLOW_UP_SECONDS)) {
            if (context_ != nullptr) {
                set_hint_text(
                    *context_,
                    "追问等待应为 " + std::to_string(MIN_FOLLOW_UP_SECONDS) + "-" +
                    std::to_string(MAX_FOLLOW_UP_SECONDS) + " 秒，例如 6"
                );
            }
            return;
        }
        follow_up_seconds_ = value;
        break;
    }
    default:
        return;
    }

    save_settings();

    if (context_ == nullptr) {
        return;
    }
    refresh_settings_ui(*context_);

    if (!has_server()) {
        set_hint_text(*context_, "请填写电脑服务器的 IP 和端口");
        return;
    }

    /* A follow-up timeout change applies to the running agent immediately; a
     * host/port change needs a restart because the HTTP base URL changed. */
    if (field == EditField::FollowUp) {
        if (conversation_started_) {
            apply_agent_settings(*context_);
        }
        return;
    }

    /* Settings changed: sleep first, then stop and start with the new server.
     * Stopping directly from Started races the audio/KWS teardown. */
    if (conversation_started_ || starting_) {
        restart_pending_ = true;
        sleep_conversation(*context_);
    }
}

void AiVoiceApp::refresh_settings_ui(system::core::AppContext &context)
{
    const std::string host = server_.host.empty() ? "未设置" : server_.host;
    (void)context.gui().set_binding_value(PATH_SETTINGS_HOST, "ai_server_host_value", host);
    (void)context.gui().set_binding_value(
        PATH_SETTINGS_PORT, "ai_server_port_value", std::to_string(server_.port)
    );
    (void)context.gui().set_binding_value(
        PATH_SETTINGS_FOLLOW_UP, "ai_follow_up_value", std::to_string(follow_up_seconds_) + " 秒"
    );
    BROOKESIA_LOGI("AI settings follow-up=%d s", follow_up_seconds_);
    /* The settings screen is not mounted while the chat screen is showing;
     * skip the update then so the GUI runtime does not log a missing-view
     * warning on every app start. */
    if (context.gui().get_view_frame(PATH_SETTINGS_BACKGROUND_STATE)) {
        (void)context.gui().set_text(
            PATH_SETTINGS_BACKGROUND_STATE,
            background_listening_ ? "已开启" : "已关闭"
        );
        (void)context.gui().set_text(
            PATH_SETTINGS_BACKGROUND_SUBTITLE,
            background_listening_ ? "已开启：离开此应用仍可唤醒"
                                  : "已关闭：离开此应用将停止唤醒"
        );
        BROOKESIA_LOGI(
            "AI settings background listening=%d", background_listening_ ? 1 : 0
        );
    }

    std::string hint = "只填电脑 IP 和端口；模型、Key、ASR 在电脑端 pc_monitor_agent.py 配置";
    if (has_server()) {
        hint = "当前服务器：" + server_config::base_url(server_) +
               "\nAI 对话和系统监控共用此地址；模型、Key 在电脑端配置";
    }
    hint += background_listening_
            ? "\n后台监听：开启（离开应用仍可唤醒）"
            : "\n后台监听：关闭（离开应用停止唤醒）";
    hint += "\n追问等待：" + std::to_string(follow_up_seconds_) + " 秒";
    (void)context.gui().set_binding_value(PATH_SETTINGS_HINT, "ai_settings_hint", hint);
}

void AiVoiceApp::refresh_status(system::core::AppContext &context)
{
    if (!foreground_ || !AgentHelper::is_available()) {
        return;
    }

    const uint32_t now = now_ms();
    if (thinking_ && (now - thinking_since_ms_ > 15000)) {
        /* A failed ASR/chat request must not leave the UI stuck in "thinking"
         * forever. The agent returns to wake-word standby without a separate
         * event, so bound the transient state here. */
        thinking_ = false;
    }

    /* Direct status updates (starting/stopping/errors) get a short hold so the
     * 500 ms poll cannot immediately overwrite them with a transient agent
     * state. */
    if (now < status_hold_until_ms_) {
        return;
    }

    auto state_result = AgentHelper::call_function_sync<std::string>(
                            AgentHelper::FunctionId::GetGeneralState
                        );
    const std::string state = state_result ? state_result.value() : std::string();

    /* Safety nets for missed events. The manager has no "Stopped" state; the
     * stable states are Ready/Activated, Slept, Started. */
    if ((state == "Started") && starting_) {
        conversation_started_ = true;
        starting_ = false;
        wake_pending_ = false;
    }
    if (restart_pending_ && !starting_ && (state == "Slept") && has_server()) {
        BROOKESIA_LOGI("Agent slept; retrying settings restart");
        stop_conversation(context);
        return;
    }
    if (wake_pending_ && !starting_ && (state == "Slept") && has_server()) {
        BROOKESIA_LOGI("Agent slept; retrying deferred wake");
        wake_pending_ = false;
        start_conversation(context);
        return;
    }
    if (restart_pending_ && !conversation_started_ && !starting_ &&
            ((state == "Ready") || (state == "Activated")) && has_server()) {
        BROOKESIA_LOGI("Agent stopped; retrying deferred start");
        restart_pending_ = false;
        start_conversation(context);
        return;
    }

    std::string text;
    if (speaking_) {
        text = "说话中";
    } else if (listening_) {
        text = "聆听中";
    } else if (thinking_) {
        text = "思考中…";
    } else if ((state == "Started") || (state == "Slept")) {
        text = "待唤醒（Hi Miku）";
    } else {
        text = general_state_text(state);
    }

    if (text == last_status_) {
        pending_status_.clear();
        return;
    }
    if (text != pending_status_) {
        pending_status_ = text;
        pending_status_since_ms_ = now;
        return;
    }
    if ((now - pending_status_since_ms_) < 250) {
        return;
    }
    apply_status_text(context, text);
}

void AiVoiceApp::apply_status_text(system::core::AppContext &context, const std::string &text)
{
    last_status_ = text;
    pending_status_.clear();
    if (!foreground_) {
        return;
    }
    (void)context.gui().set_binding_value(PATH_STATUS, "ai_status", text);
}

void AiVoiceApp::set_status_text(system::core::AppContext &context, const std::string &text)
{
    status_hold_until_ms_ = now_ms() + 800;
    apply_status_text(context, text);
}

void AiVoiceApp::set_hint_text(system::core::AppContext &context, const std::string &text)
{
    if (!foreground_) {
        return;
    }
    (void)context.gui().set_binding_value(PATH_HINT, "ai_hint", text);
}

} // namespace esp_brookesia::app::ai_voice

BROOKESIA_SYSTEM_CORE_APP_PROVIDER_REGISTER_WITH_SYMBOL(
    esp_brookesia::app::ai_voice::AiVoiceAppProvider,
    "brookesia.waveshare.ai_voice",
    app_ai_voice_provider_symbol
);
