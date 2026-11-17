/*
 * SPDX-License-Identifier: Apache-2.0
 */
#include "brookesia/app_ai_voice/ai_voice_app.hpp"

#include <algorithm>
#include <cctype>
#include <string>
#include <utility>
#include <vector>

#include "nvs.h"
#include "nvs_flash.h"

#include "brookesia/service_helper/agent/deepseek.hpp"
#include "brookesia/service_helper/agent/manager.hpp"
#include "brookesia/service_helper/agent/openai.hpp"
#include "private/utils.hpp"

namespace esp_brookesia::app::ai_voice {

using namespace esp_brookesia::system;

using AgentHelper = service::helper::AgentManager;
using DeepseekHelper = service::helper::Deepseek;
using OpenaiHelper = service::helper::Openai;

namespace {

constexpr const char *APP_ID = "brookesia.waveshare.ai_voice";
constexpr const char *APP_NAME = "AI Voice";
constexpr const char *APP_NAME_ZH_CN = "AI 语音助手";
constexpr const char *APP_ICON_ID = "launcher_icon";
constexpr const char *GUI_ROOT = "res/root.json";
constexpr const char *AI_FLOW_ID = "ai_voice_flow";
constexpr const char *UI_TIMER_NAME = "ai_status";
constexpr int32_t UI_PERIOD_MS = 500;

constexpr const char *NVS_NAMESPACE = "ai_voice";
constexpr const char *NVS_KEY_MODEL = "model";
constexpr const char *NVS_KEY_API_KEY = "api_key";
constexpr const char *NVS_KEY_BASE_URL = "base_url";
constexpr const char *NVS_KEY_VOICE = "voice";

/* Shared with the System Monitor app. The AI app writes this only while the
 * local PC relay is selected, so both apps use the same address. */
constexpr const char *PC_AGENT_NVS_NAMESPACE = "pc_agent";
constexpr const char *PC_AGENT_NVS_KEY_BASE_URL = "base_url";
constexpr const char *DEFAULT_RELAY_PORT = "8787";

constexpr const char *DEFAULT_MODEL = "gpt-realtime";
constexpr const char *DEFAULT_BASE_URL = "https://api.openai.com";
constexpr const char *DEFAULT_VOICE = "alloy";
constexpr const char *DEFAULT_DEEPSEEK_BASE_URL = "https://api.deepseek.com";
constexpr const char *DEFAULT_DEEPSEEK_MODEL = "deepseek-flash";

constexpr const char *PATH_STATUS = "/ai_voice/page/header/status";
constexpr const char *PATH_USER_TEXT = "/ai_voice/page/card/user_text";
constexpr const char *PATH_AGENT_TEXT = "/ai_voice/page/card/agent_text";
constexpr const char *PATH_HINT = "/ai_voice/page/card/hint";

constexpr const char *PATH_SETTINGS_MODEL = "/ai_settings/page/card/model/value_box/value";
constexpr const char *PATH_SETTINGS_API_KEY = "/ai_settings/page/card/api_key/value_box/value";
constexpr const char *PATH_SETTINGS_BASE_URL = "/ai_settings/page/card/base_url/value_box/value";
constexpr const char *PATH_SETTINGS_VOICE = "/ai_settings/page/card/voice/value_box/value";
constexpr const char *PATH_SETTINGS_HINT = "/ai_settings/page/hint";

constexpr const char *ACTION_SETTINGS_OPEN = "ai.settings.open";
constexpr const char *ACTION_SETTINGS_CLOSE = "ai.settings.close";
constexpr const char *ACTION_EDIT_MODEL = "ai.edit.model";
constexpr const char *ACTION_EDIT_API_KEY = "ai.edit.api_key";
constexpr const char *ACTION_EDIT_BASE_URL = "ai.edit.base_url";
constexpr const char *ACTION_EDIT_VOICE = "ai.edit.voice";

constexpr const char *FLOW_ACTION_OPEN_SETTINGS = "open_settings";
constexpr const char *FLOW_ACTION_CLOSE_SETTINGS = "close_settings";

bool contains_ci(const std::string &text, const char *needle)
{
    if (text.empty() || (needle == nullptr) || (needle[0] == '\0')) {
        return false;
    }
    std::string haystack = text;
    std::string target = needle;
    auto lower = [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    };
    std::transform(haystack.begin(), haystack.end(), haystack.begin(), lower);
    std::transform(target.begin(), target.end(), target.begin(), lower);
    return haystack.find(target) != std::string::npos;
}

bool looks_like_deepseek(const std::string &text)
{
    return contains_ci(text, "deepseek");
}

/**
 * @brief True for a plain-HTTP LAN relay, not for an official cloud endpoint.
 *
 * The device cannot type a long API key comfortably, so a PC relay on the LAN
 * terminates DeepSeek auth. Anything that is HTTP and is not the official
 * DeepSeek/OpenAI host is treated as that relay.
 */
bool looks_like_local_relay(const std::string &url)
{
    if (url.size() <= 7) {
        return false;
    }
    const std::string scheme = url.substr(0, 7);
    if ((scheme != "http://") && (scheme != "HTTP://")) {
        return false;
    }

    std::string host = url.substr(7);
    const auto slash = host.find('/');
    if (slash != std::string::npos) {
        host.resize(slash);
    }
    const auto colon = host.find(':');
    if (colon != std::string::npos) {
        host.resize(colon);
    }
    if (host.empty()) {
        return false;
    }
    return !contains_ci(host, "deepseek.com") && !contains_ci(host, "openai.com");
}

/* Accept both "192.168.1.10:8787" and "http://192.168.1.10", and make the
 * default relay port explicit so the user only has to type an IP address. */
std::string normalize_base_url_value(std::string value)
{
    auto is_space = [](unsigned char ch) {
        return std::isspace(ch) != 0;
    };
    while (!value.empty() && is_space(static_cast<unsigned char>(value.front()))) {
        value.erase(value.begin());
    }
    while (!value.empty() && is_space(static_cast<unsigned char>(value.back()))) {
        value.pop_back();
    }
    if (value.empty()) {
        return value;
    }

    std::string lower = value;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    if ((lower.rfind("http://", 0) != 0) && (lower.rfind("https://", 0) != 0)) {
        value = "http://" + value;
        lower = "http://" + lower;
    } else if (lower.rfind("http://", 0) == 0) {
        value.replace(0, 7, "http://");
    } else {
        value.replace(0, 8, "https://");
    }

    while (!value.empty() && value.back() == '/') {
        value.pop_back();
    }
    if (!looks_like_local_relay(value)) {
        return value;
    }

    constexpr size_t SCHEME_LEN = 7;
    std::string host_port = value.substr(SCHEME_LEN);
    const auto slash = host_port.find('/');
    if (slash != std::string::npos) {
        host_port.resize(slash);
    }
    if (!host_port.empty() && (host_port.find(':') == std::string::npos)) {
        value.insert(SCHEME_LEN + host_port.size(), std::string(":") + DEFAULT_RELAY_PORT);
    }
    return value;
}

std::string general_state_text(const std::string &state)
{
    if (state == "TimeSyncing") {
        return "同步时间…";
    }
    if (state == "Ready") {
        return "待机";
    }
    if (state == "Activating") {
        return "激活中…";
    }
    if (state == "Activated") {
        return "已激活";
    }
    if (state == "Starting") {
        return "连接中…";
    }
    if (state == "Started") {
        return "对话中";
    }
    if (state == "Sleeping") {
        return "休眠中…";
    }
    if (state == "Slept") {
        return "等待唤醒（Hi ESP）";
    }
    if (state == "WakingUp") {
        return "唤醒中…";
    }
    if (state == "Stopping") {
        return "停止中…";
    }
    return state.empty() ? "未知" : state;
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

    context_ = &context;
    foreground_ = true;
    conversation_started_ = false;
    restart_pending_ = false;
    speaking_ = false;
    listening_ = false;
    last_status_.clear();
    editing_field_ = EditField::None;
    keyboard_request_id_ = system::core::INVALID_KEYBOARD_REQUEST_ID;

    load_settings();
    /* Publish the relay address for the System Monitor even when the user does
     * not edit a field in this session (for example after a firmware update). */
    save_pc_agent_base_url(is_local_relay() ? settings_.base_url : std::string());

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

    if (!has_credentials()) {
        set_status_text(context, "未配置");
        (void)context.gui().set_binding_value(
            PATH_AGENT_TEXT, "ai_agent_text", "请先配置 API 地址（本机中转可留空 Key）"
        );
        set_hint_text(context, "点「设置」填写 API 地址；本机中转填 http://电脑IP:8787");
        open_settings(context);
    } else {
        (void)context.gui().set_binding_value(
            PATH_AGENT_TEXT, "ai_agent_text", "说「Hi ESP」开始说话"
        );
        set_hint_text(context, provider_hint());
        start_conversation(context);
    }

    return {};
}

std::expected<void, std::string> AiVoiceApp::on_stop(system::core::AppContext &context)
{
    BROOKESIA_LOGI("AI voice app stopped");

    foreground_ = false;
    restart_pending_ = false;
    if (conversation_started_) {
        stop_conversation(context);
    }
    conversation_started_ = false;
    action_connections_.clear();
    agent_connections_.clear();
    agent_binding_ = service::ServiceBinding();
    context_ = nullptr;
    return {};
}

std::expected<void, std::string> AiVoiceApp::on_pause(system::core::AppContext &context)
{
    BROOKESIA_LOGI("AI voice app paused, keeping the conversation alive in background");
    (void)context;

    /* Keep the realtime session running so the wake word and tool calls still
     * work while the user is in another app. Closing the app stops it. */
    foreground_ = false;
    return {};
}

std::expected<void, std::string> AiVoiceApp::on_resume(system::core::AppContext &context)
{
    BROOKESIA_LOGI("AI voice app resumed");

    foreground_ = true;
    refresh_settings_ui(context);
    refresh_status(context);

    if (!conversation_started_ && has_credentials()) {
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
    settings_.model = DEFAULT_MODEL;
    settings_.api_key.clear();
    settings_.base_url = DEFAULT_BASE_URL;
    settings_.voice = DEFAULT_VOICE;

    nvs_handle_t handle;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle) != ESP_OK) {
        return;
    }

    auto read_string = [&handle](const char *key, std::string &out) {
        size_t length = 0;
        if (nvs_get_str(handle, key, nullptr, &length) != ESP_OK || length == 0) {
            return;
        }
        std::string value(length, '\0');
        if (nvs_get_str(handle, key, value.data(), &length) != ESP_OK) {
            return;
        }
        if (!value.empty() && value.back() == '\0') {
            value.pop_back();
        }
        out = std::move(value);
    };

    read_string(NVS_KEY_MODEL, settings_.model);
    read_string(NVS_KEY_API_KEY, settings_.api_key);
    read_string(NVS_KEY_BASE_URL, settings_.base_url);
    read_string(NVS_KEY_VOICE, settings_.voice);
    nvs_close(handle);

    if (settings_.model.empty()) {
        settings_.model = DEFAULT_MODEL;
    }
    if (settings_.base_url.empty()) {
        settings_.base_url = DEFAULT_BASE_URL;
    } else {
        settings_.base_url = normalize_base_url_value(settings_.base_url);
    }
    if (settings_.voice.empty()) {
        settings_.voice = DEFAULT_VOICE;
    }
}

void AiVoiceApp::save_settings() const
{
    nvs_handle_t handle;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle) != ESP_OK) {
        BROOKESIA_LOGW("Failed to open NVS namespace '%1%'", NVS_NAMESPACE);
        return;
    }
    nvs_set_str(handle, NVS_KEY_MODEL, settings_.model.c_str());
    nvs_set_str(handle, NVS_KEY_API_KEY, settings_.api_key.c_str());
    nvs_set_str(handle, NVS_KEY_BASE_URL, settings_.base_url.c_str());
    nvs_set_str(handle, NVS_KEY_VOICE, settings_.voice.c_str());
    nvs_commit(handle);
    nvs_close(handle);

    /* The System Monitor polls the same PC agent, so publish the relay address
     * only while the local relay is selected. Switching back to a cloud
     * endpoint removes it and the monitor falls back to UDP. */
    save_pc_agent_base_url(is_local_relay() ? settings_.base_url : std::string());
}

void AiVoiceApp::save_pc_agent_base_url(const std::string &base_url) const
{
    nvs_handle_t handle;
    if (nvs_open(PC_AGENT_NVS_NAMESPACE, NVS_READWRITE, &handle) != ESP_OK) {
        return;
    }
    if (base_url.empty()) {
        nvs_erase_key(handle, PC_AGENT_NVS_KEY_BASE_URL);
    } else {
        nvs_set_str(handle, PC_AGENT_NVS_KEY_BASE_URL, base_url.c_str());
    }
    nvs_commit(handle);
    nvs_close(handle);
}

bool AiVoiceApp::is_deepseek() const
{
    return is_local_relay() || looks_like_deepseek(settings_.base_url) ||
           looks_like_deepseek(settings_.model);
}

bool AiVoiceApp::is_local_relay() const
{
    return looks_like_local_relay(settings_.base_url);
}

bool AiVoiceApp::has_credentials() const
{
    /* A LAN relay keeps the real key on the PC; the device may leave it empty.
     * When a token was configured on the relay, the user can still put that
     * short token in the key field. */
    return is_local_relay() || !settings_.api_key.empty();
}

std::string AiVoiceApp::provider_hint() const
{
    if (is_local_relay()) {
        return "本机中转（DeepSeek），本地语音合成；说「Hi ESP」唤醒";
    }
    if (is_deepseek()) {
        return "DeepSeek 回合制对话，本地语音合成；说「Hi ESP」唤醒";
    }
    return "打开应用即自动连接；说「Hi ESP」唤醒后直接说话";
}

std::string AiVoiceApp::normalize_base_url(std::string value)
{
    return normalize_base_url_value(std::move(value));
}

void AiVoiceApp::apply_agent_settings(system::core::AppContext &context)
{
    (void)context;

    if (!AgentHelper::is_available()) {
        BROOKESIA_LOGW("Agent manager service is not available");
        return;
    }

    if (is_deepseek()) {
        /* The relay ignores this value unless --token was used, but the agent
         * requires a non-empty key. "local" keeps the device configuration
         * valid without exposing the real DeepSeek key. */
        const std::string api_key =
            (settings_.api_key.empty() && is_local_relay()) ? "local" : settings_.api_key;
        DeepseekHelper::Info info{
            .model = settings_.model,
            .api_key = api_key,
            .base_url = settings_.base_url,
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
        BROOKESIA_LOGI(
            "Using DeepSeek turn-based agent (%s)",
            is_local_relay() ? "local PC relay" : "cloud"
        );
        return;
    }

    OpenaiHelper::Info info{
        .model = settings_.model,
        .api_key = settings_.api_key,
        .base_url = settings_.base_url,
        .voice = settings_.voice,
    };
    auto set_info_result = AgentHelper::call_function_sync(
                               AgentHelper::FunctionId::SetAgentInfo,
                               OpenaiHelper::get_name().data(),
                               BROOKESIA_DESCRIBE_TO_JSON(info).as_object()
                           );
    if (!set_info_result) {
        BROOKESIA_LOGE("Failed to set OpenAI agent info: %1%", set_info_result.error());
    }

    auto set_target_result = AgentHelper::call_function_sync(
                                 AgentHelper::FunctionId::SetTargetAgent,
                                 OpenaiHelper::get_name().data()
                             );
    if (!set_target_result) {
        BROOKESIA_LOGW("Failed to set target agent: %1%", set_target_result.error());
    }

    auto set_mode_result = AgentHelper::call_function_sync(
                               AgentHelper::FunctionId::SetChatMode,
                               BROOKESIA_DESCRIBE_TO_STR(AgentHelper::ChatMode::RealTime)
                           );
    if (!set_mode_result) {
        BROOKESIA_LOGW("Failed to set realtime chat mode: %1%", set_mode_result.error());
    }
    BROOKESIA_LOGI("Using OpenAI realtime agent");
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
        .action = ACTION_EDIT_MODEL,
        .handler = [this](const gui::Event &) {
            if (context_ != nullptr) {
                edit_field(*context_, EditField::Model);
            }
        },
    });
    subscriptions.push_back({
        .action = ACTION_EDIT_API_KEY,
        .handler = [this](const gui::Event &) {
            if (context_ != nullptr) {
                edit_field(*context_, EditField::ApiKey);
            }
        },
    });
    subscriptions.push_back({
        .action = ACTION_EDIT_BASE_URL,
        .handler = [this](const gui::Event &) {
            if (context_ != nullptr) {
                edit_field(*context_, EditField::BaseUrl);
            }
        },
    });
    subscriptions.push_back({
        .action = ACTION_EDIT_VOICE,
        .handler = [this](const gui::Event &) {
            if (context_ != nullptr) {
                edit_field(*context_, EditField::Voice);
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
            speaking_ = false;
            listening_ = false;
            set_status_text(*context_, is_unexpected ? "连接已断开" : "已停止");
            if (restart_pending_ && has_credentials()) {
                restart_pending_ = false;
                start_conversation(*context_);
                return;
            }
        } else if (general_event == "Started") {
            conversation_started_ = true;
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
        (void)context_->gui().set_binding_value(PATH_USER_TEXT, "ai_user_text", "");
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
    if (!has_credentials()) {
        set_status_text(context, "未配置");
        set_hint_text(context, "点「设置」填写 API 地址；本机中转填 http://电脑IP:8787");
        return;
    }
    if (conversation_started_) {
        return;
    }

    apply_agent_settings(context);

    set_status_text(context, "激活中…");

    auto activate_result = AgentHelper::call_function_async(
                               AgentHelper::FunctionId::TriggerGeneralAction,
                               BROOKESIA_DESCRIBE_TO_STR(AgentHelper::GeneralAction::Activate),
                               [this](service::FunctionResult &&result) {
        if (!result.success) {
            BROOKESIA_LOGE("Failed to activate agent: %1%", result.error_message);
            conversation_started_ = false;
            if (context_ != nullptr) {
                set_status_text(*context_, "激活失败");
                set_hint_text(*context_, result.error_message);
            }
            return;
        }
        if (context_ != nullptr) {
            set_status_text(*context_, "连接中…");
        }
        auto start_result = AgentHelper::call_function_async(
                                AgentHelper::FunctionId::TriggerGeneralAction,
                                BROOKESIA_DESCRIBE_TO_STR(AgentHelper::GeneralAction::Start),
                                [this](service::FunctionResult &&start) {
            if (!start.success) {
                BROOKESIA_LOGE("Failed to start agent: %1%", start.error_message);
                conversation_started_ = false;
                if (context_ != nullptr) {
                    set_status_text(*context_, "启动失败");
                    set_hint_text(*context_, start.error_message);
                }
            }
        }
                            );
        if (!start_result) {
            if (context_ != nullptr) {
                set_status_text(*context_, "启动失败");
            }
        }
    }
                           );
    if (!activate_result) {
        set_status_text(context, "启动失败");
        return;
    }

    conversation_started_ = true;
}

void AiVoiceApp::stop_conversation(system::core::AppContext &context)
{
    if (AgentHelper::is_available()) {
        AgentHelper::call_function_async(
            AgentHelper::FunctionId::TriggerGeneralAction,
            BROOKESIA_DESCRIBE_TO_STR(AgentHelper::GeneralAction::Stop)
        );
    }
    conversation_started_ = false;
    speaking_ = false;
    listening_ = false;
    (void)context.gui().set_binding_value(PATH_STATUS, "ai_status", "已停止");
}

void AiVoiceApp::open_settings(system::core::AppContext &context)
{
    auto result = context.gui().trigger_screen_flow(AI_FLOW_ID, FLOW_ACTION_OPEN_SETTINGS);
    if (!result) {
        BROOKESIA_LOGW("Failed to open AI settings screen: %1%", result.error());
    } else {
        BROOKESIA_LOGI("AI settings screen opened");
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

    if (has_credentials() && !conversation_started_) {
        (void)context.gui().set_binding_value(
            PATH_AGENT_TEXT, "ai_agent_text", "说「Hi ESP」开始说话"
        );
        set_hint_text(context, provider_hint());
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
    case EditField::Model:
        options.title = "模型";
        options.initial_text = settings_.model;
        options.max_length = 64;
        break;
    case EditField::ApiKey:
        options.title = "API Key";
        options.initial_text = settings_.api_key;
        options.max_length = 128;
        options.password = true;
        break;
    case EditField::BaseUrl:
        options.title = "API 地址";
        options.initial_text = settings_.base_url;
        options.max_length = 128;
        break;
    case EditField::Voice:
        options.title = "语音";
        options.initial_text = settings_.voice;
        options.max_length = 32;
        break;
    default:
        return;
    }
    options.placeholder = "请输入";
    options.mode = "text";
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
    case EditField::Model:
        settings_.model = result.text.empty() ? DEFAULT_MODEL : result.text;
        if (is_local_relay()) {
            if (!looks_like_deepseek(settings_.model)) {
                settings_.model = DEFAULT_DEEPSEEK_MODEL;
            }
        } else if (looks_like_deepseek(settings_.model) &&
                   (settings_.base_url == DEFAULT_BASE_URL)) {
            settings_.base_url = DEFAULT_DEEPSEEK_BASE_URL;
        }
        break;
    case EditField::ApiKey:
        settings_.api_key = result.text;
        break;
    case EditField::BaseUrl:
        settings_.base_url = normalize_base_url(result.text);
        if (settings_.base_url.empty()) {
            settings_.base_url = DEFAULT_BASE_URL;
        }
        if (is_local_relay()) {
            /* The PC relay speaks the DeepSeek API. Keep the user on a model
             * that endpoint can serve, even if the previous one was OpenAI. */
            if (!looks_like_deepseek(settings_.model)) {
                settings_.model = DEFAULT_DEEPSEEK_MODEL;
            }
        } else if (looks_like_deepseek(settings_.base_url)) {
            if (settings_.model == DEFAULT_MODEL) {
                settings_.model = DEFAULT_DEEPSEEK_MODEL;
            }
        } else if (settings_.model == DEFAULT_DEEPSEEK_MODEL) {
            settings_.model = DEFAULT_MODEL;
        }
        break;
    case EditField::Voice:
        settings_.voice = result.text.empty() ? DEFAULT_VOICE : result.text;
        break;
    default:
        return;
    }

    save_settings();

    if (context_ == nullptr) {
        return;
    }
    refresh_settings_ui(*context_);

    if (!has_credentials()) {
        set_hint_text(*context_, "请填写 API Key，或把 API 地址设为 http://电脑IP:8787");
        return;
    }

    if (!conversation_started_ && is_local_relay() && settings_.api_key.empty()) {
        set_hint_text(*context_, "本机中转已配置，Key 可留空");
        return;
    }

    /* Settings changed: restart the session so the new model/voice applies. */
    if (conversation_started_) {
        restart_pending_ = true;
        stop_conversation(*context_);
    }
}

void AiVoiceApp::refresh_settings_ui(system::core::AppContext &context)
{
    (void)context.gui().set_binding_value(PATH_SETTINGS_MODEL, "ai_model_value", settings_.model);
    const std::string key_display = settings_.api_key.empty()
                                    ? (is_local_relay() ? "可留空（本机中转）" : "未设置")
                                    : mask_api_key(settings_.api_key);
    (void)context.gui().set_binding_value(PATH_SETTINGS_API_KEY, "ai_api_key_value", key_display);
    (void)context.gui().set_binding_value(PATH_SETTINGS_BASE_URL, "ai_base_url_value", settings_.base_url);
    (void)context.gui().set_binding_value(PATH_SETTINGS_VOICE, "ai_voice_value", settings_.voice);

    const std::string provider = is_local_relay()
                                 ? "本机中转（DeepSeek 回合制）"
                                 : (is_deepseek() ? "DeepSeek 回合制（本地语音）" : "OpenAI Realtime");
    std::string hint = "当前：" + provider + "。点击任意一项编辑，修改后自动保存";
    if (is_local_relay()) {
        hint = "本机中转：" + settings_.base_url +
               "；Key 可留空（电脑端设了 token 时填 token），系统监控也使用该地址";
    } else if (is_deepseek()) {
        hint = "当前：DeepSeek 回合制。API 地址 https://api.deepseek.com，模型 deepseek-flash";
    }
    (void)context.gui().set_binding_value(PATH_SETTINGS_HINT, "ai_settings_hint", hint);
}

void AiVoiceApp::refresh_status(system::core::AppContext &context)
{
    if (!foreground_ || !AgentHelper::is_available()) {
        return;
    }

    auto state_result = AgentHelper::call_function_sync<std::string>(
                            AgentHelper::FunctionId::GetGeneralState
                        );
    const std::string state = state_result ? state_result.value() : std::string();

    std::string text;
    if (speaking_) {
        text = "说话中";
    } else if (listening_) {
        text = "聆听中";
    } else if (is_deepseek() && (state == "Started")) {
        text = "待唤醒（Hi ESP）";
    } else {
        text = general_state_text(state);
    }

    if (text != last_status_) {
        last_status_ = text;
        set_status_text(context, text);
    }
}

void AiVoiceApp::set_status_text(system::core::AppContext &context, const std::string &text)
{
    last_status_ = text;
    if (!foreground_) {
        return;
    }
    (void)context.gui().set_binding_value(PATH_STATUS, "ai_status", text);
}

void AiVoiceApp::set_hint_text(system::core::AppContext &context, const std::string &text)
{
    if (!foreground_) {
        return;
    }
    (void)context.gui().set_binding_value(PATH_HINT, "ai_hint", text);
}

std::string AiVoiceApp::mask_api_key(const std::string &key)
{
    if (key.empty()) {
        return "未设置";
    }
    if (key.size() <= 8) {
        return "********";
    }
    return "****" + key.substr(key.size() - 4);
}

} // namespace esp_brookesia::app::ai_voice

BROOKESIA_SYSTEM_CORE_APP_PROVIDER_REGISTER_WITH_SYMBOL(
    esp_brookesia::app::ai_voice::AiVoiceAppProvider,
    "brookesia.waveshare.ai_voice",
    app_ai_voice_provider_symbol
);
