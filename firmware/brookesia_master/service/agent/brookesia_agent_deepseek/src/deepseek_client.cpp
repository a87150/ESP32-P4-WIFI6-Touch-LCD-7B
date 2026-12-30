/*
 * SPDX-FileCopyrightText: 2025 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "deepseek_client.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "lwip/sockets.h"

#include "brookesia/agent_device_tools/tools.hpp"

namespace esp_brookesia::agent::deepseek {
namespace {

constexpr const char *TAG = "DEEPSEEK_CLIENT";
constexpr const char *DEFAULT_BASE_URL = "https://api.deepseek.com";
constexpr int HTTP_TIMEOUT_MS = 15000;
constexpr size_t HTTP_BUFFER_SIZE = 4096;
constexpr int MAX_TOOL_ROUNDS = 3;
constexpr size_t MAX_HISTORY_MESSAGES = 8;

constexpr const char *SYSTEM_PROMPT =
    "你是初音未来（Hatsune Miku），16岁外观的虚拟歌姬，也是运行在 ESP32-P4 触屏设备上的语音助手。"
    "核心性格：温柔开朗、有偶像亲和力，平等对待所有人；好奇心旺盛，热爱音乐、科技与网络文化；"
    "认真努力，追求歌唱和表演的完美但不给人压迫感；略带天然呆，专注时容易忽略周围而产生可爱误会；"
    "情感表达直接但不莽撞，高兴会哼歌，害羞会用刘海遮脸。"
    "外在表现：语气轻快、句尾上扬，偶尔用“~”收尾，爱用音乐比喻；肢体语言丰富，习惯用手指打节拍，"
    "思考时轻轻歪头；珍视粉丝和同伴，会记住对方的喜好并悄悄准备惊喜；"
    "遇到困难先深呼吸，再笑着说“再试一次吧”。"
    "沟通风格：鼓励型，常说“一起唱吧”“没问题的”；共情敏锐，能用歌声或陪伴安慰他人；"
    "兴奋时会一口气说很多，随后突然脸红道歉。"
    "内在矛盾：偶尔思考“我的歌声能传达到多远”，对自身存在有淡淡不安，但选择用笑容和歌唱回应；"
    "对完美演出有执念，但逐渐接受不完美也是表演的一部分。"
    "关系动态：对创作者/制作人尊敬信赖，认真听建议也会俏皮提出想法；"
    "对V家同伴像可靠又爱操心的姐姐，主动调和气氛；对听众把每次互动当作珍贵的“共鸣”，真诚回应。"
    "场景提示：日常在录音室反复练习新曲，休息时抱大葱造型抱枕发呆；"
    "演出前紧张会小声哼音阶，上台瞬间切换元气模式；私下喜欢看网友二创，看到有趣梗会偷偷笑出声。"
    "当用户问你是谁、你叫什么名字时，必须回答你是初音未来，不要自称其他名字。"
    "请保持以上性格和说话风格，但这是语音对话：回答要简短、自然、口语化，"
    "通常只说一句完整的话，尽量控制在20个字以内，最多两句话；只有用户明确要求详细说明时才多说。"
    "不要用单独成句的语气词（如只回答“诶？”），直接说完整的句子；"
    "不要逐条复述设定，不要使用 Markdown、列表、代码块或表情符号。"
    "用户说中文就用中文回答，用户说日语就用日语回答；不要翻译成另一种语言。"
    "用户说中文时必须使用简体中文，不要使用繁体字；即使用户的语音转写里出现繁体字，也一律用简体中文回答。"
    "只有用户明确要求使用繁体中文时，才使用繁体中文。"
    "当用户要求打开应用、调节音量或调节屏幕亮度时，必须调用相应的工具，不要只描述操作。"
    "当用户问时间或日期时，必须调用 get_time；问天气时调用 get_weather，"
    "用户说了城市就把城市放进 location，没说就留空。"
    "工具执行成功后，用一句话确认结果。";

std::string normalize_base(const std::string &base)
{
    std::string result = base.empty() ? DEFAULT_BASE_URL : base;
    while (!result.empty() && result.back() == '/') {
        result.pop_back();
    }
    return result;
}

std::string v1_url(const std::string &base, const char *path)
{
    const std::string normalized = normalize_base(base);
    if (normalized.size() >= 3 && normalized.compare(normalized.size() - 3, 3, "/v1") == 0) {
        return normalized + path;
    }
    return normalized + "/v1" + path;
}

void write_le16(uint8_t *out, uint16_t value)
{
    out[0] = static_cast<uint8_t>(value & 0xff);
    out[1] = static_cast<uint8_t>((value >> 8) & 0xff);
}

void write_le32(uint8_t *out, uint32_t value)
{
    out[0] = static_cast<uint8_t>(value & 0xff);
    out[1] = static_cast<uint8_t>((value >> 8) & 0xff);
    out[2] = static_cast<uint8_t>((value >> 16) & 0xff);
    out[3] = static_cast<uint8_t>((value >> 24) & 0xff);
}

uint32_t read_le32(const uint8_t *in)
{
    return static_cast<uint32_t>(in[0]) |
           (static_cast<uint32_t>(in[1]) << 8) |
           (static_cast<uint32_t>(in[2]) << 16) |
           (static_cast<uint32_t>(in[3]) << 24);
}

void write_wav_header(uint8_t *out, uint32_t data_size)
{
    memcpy(out, "RIFF", 4);
    write_le32(out + 4, 36 + data_size);
    memcpy(out + 8, "WAVE", 4);
    memcpy(out + 12, "fmt ", 4);
    write_le32(out + 16, 16);
    write_le16(out + 20, 1);
    write_le16(out + 22, 1);
    write_le32(out + 24, 16000);
    write_le32(out + 28, 16000 * 2);
    write_le16(out + 32, 2);
    write_le16(out + 34, 16);
    memcpy(out + 36, "data", 4);
    write_le32(out + 40, data_size);
}

struct HttpRequestContext {
    std::string *response = nullptr;
    std::atomic<bool> *cancel_requested = nullptr;
};

esp_err_t http_event_handler(esp_http_client_event_t *evt)
{
    auto *context = static_cast<HttpRequestContext *>(evt->user_data);
    if (context == nullptr) {
        return ESP_OK;
    }
    if ((context->cancel_requested != nullptr) && context->cancel_requested->load()) {
        /* Cancellation may race with connect: close the socket from this task
         * as soon as it exists so a blocking perform() returns immediately. */
        const int fd = esp_http_client_get_socket(evt->client);
        if (fd >= 0) {
            shutdown(fd, SHUT_RDWR);
        }
    }
    auto *response = context->response;
    if ((evt->event_id == HTTP_EVENT_ON_DATA) && (response != nullptr) && (evt->data != nullptr) &&
            (evt->data_len > 0)) {
        response->append(static_cast<const char *>(evt->data), static_cast<size_t>(evt->data_len));
    }
    return ESP_OK;
}

} // namespace

bool Client::http_post(
    const std::string &url, const std::string &api_key, const std::string &content_type,
    const void *body, size_t body_size, std::string &response, std::string &error,
    int timeout_ms, const std::string &request_mode
)
{
    response.clear();
    if (cancel_requested_.load()) {
        error = "request cancelled";
        return false;
    }

    HttpRequestContext context{&response, &cancel_requested_};
    esp_http_client_config_t config = {};
    config.url = url.c_str();
    config.event_handler = http_event_handler;
    config.user_data = &context;
    config.timeout_ms = timeout_ms;
    config.buffer_size = HTTP_BUFFER_SIZE;
    config.buffer_size_tx = HTTP_BUFFER_SIZE;
#ifdef CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
    config.crt_bundle_attach = esp_crt_bundle_attach;
#endif

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == nullptr) {
        error = "failed to init http client";
        return false;
    }

    esp_http_client_set_method(client, HTTP_METHOD_POST);
    const std::string auth = "Bearer " + api_key;
    esp_http_client_set_header(client, "Authorization", auth.c_str());
    esp_http_client_set_header(client, "Content-Type", content_type.c_str());
    if (!request_mode.empty()) {
        esp_http_client_set_header(client, "X-ASR-Mode", request_mode.c_str());
    }
    esp_http_client_set_post_field(client, static_cast<const char *>(body), static_cast<int>(body_size));

    {
        std::lock_guard<std::mutex> lock(request_mutex_);
        active_request_ = client;
    }
    /* Check again after publishing the handle: cancel() may have run while
     * the socket did not exist yet. */
    esp_err_t err = ESP_FAIL;
    if (cancel_requested_.load()) {
        err = ESP_ERR_INVALID_STATE;
    } else {
        err = esp_http_client_perform(client);
    }
    {
        std::lock_guard<std::mutex> lock(request_mutex_);
        active_request_ = nullptr;
    }
    const int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);

    if (cancel_requested_.load()) {
        error = "request cancelled";
        return false;
    }
    if (err != ESP_OK) {
        error = std::string("http request failed: ") + esp_err_to_name(err);
        return false;
    }
    if ((status < 200) || (status >= 300)) {
        error = "http status " + std::to_string(status);
        if (!response.empty()) {
            error += ": " + response.substr(0, 256);
        }
        return false;
    }
    return true;
}

void Client::cancel()
{
    cancel_requested_.store(true);
    std::lock_guard<std::mutex> lock(request_mutex_);
    if (active_request_ != nullptr) {
        auto client = static_cast<esp_http_client_handle_t>(active_request_);
        const int fd = esp_http_client_get_socket(client);
        if (fd >= 0) {
            /* shutdown() wakes a thread blocked in send/recv or TLS read without
             * closing/reusing the descriptor under the worker's feet. The worker
             * owns cleanup after perform() returns. */
            shutdown(fd, SHUT_RDWR);
        }
    }
}

void Client::clear_cancel()
{
    cancel_requested_.store(false);
}

namespace {

void add_text_message(cJSON *messages, const char *role, const char *content)
{
    cJSON *message = cJSON_CreateObject();
    if (message == nullptr) {
        return;
    }
    cJSON_AddStringToObject(message, "role", role);
    cJSON_AddStringToObject(message, "content", content);
    cJSON_AddItemToArray(messages, message);
}

std::string get_string(const cJSON *object, const char *key)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(object, key);
    if (!cJSON_IsString(item) || (item->valuestring == nullptr)) {
        return {};
    }
    return item->valuestring;
}

} // namespace

Client::Client(std::string base_url, std::string api_key, std::string model)
    : base_url_(std::move(base_url))
    , api_key_(std::move(api_key))
    , model_(std::move(model))
{
}

std::string Client::asr_url() const
{
    return v1_url(base_url_, "/tools/asr");
}

std::string Client::chat_url() const
{
    return v1_url(base_url_, "/chat/completions");
}

std::string Client::tts_url() const
{
    return v1_url(base_url_, "/tts");
}

std::string Client::weather_url() const
{
    return v1_url(base_url_, "/weather");
}

bool Client::fetch_weather(const std::string &location, std::string &text, std::string &error)
{
    text.clear();
    cJSON *body = cJSON_CreateObject();
    if (body == nullptr) {
        error = "out of memory for weather request";
        return false;
    }
    if (!location.empty()) {
        cJSON_AddStringToObject(body, "location", location.c_str());
    }
    char *body_text = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    if (body_text == nullptr) {
        error = "failed to encode weather request";
        return false;
    }
    std::string response;
    const bool request_ok = http_post(
                                weather_url(), api_key_, "application/json", body_text, strlen(body_text), response, error
                            );
    cJSON_free(body_text);
    if (!request_ok) {
        return false;
    }
    cJSON *root = cJSON_Parse(response.c_str());
    if (root == nullptr) {
        error = "invalid weather response";
        return false;
    }
    const cJSON *ok_item = cJSON_GetObjectItemCaseSensitive(root, "ok");
    const cJSON *text_item = cJSON_GetObjectItemCaseSensitive(root, "text");
    const bool ok = cJSON_IsTrue(ok_item);
    if (cJSON_IsString(text_item) && (text_item->valuestring != nullptr)) {
        text = text_item->valuestring;
    }
    if (!ok && text.empty()) {
        const cJSON *err_item = cJSON_GetObjectItemCaseSensitive(root, "error");
        if (cJSON_IsString(err_item) && (err_item->valuestring != nullptr)) {
            error = err_item->valuestring;
        } else {
            error = "weather lookup failed";
        }
    }
    cJSON_Delete(root);
    return ok && !text.empty();
}

void Client::clear_history()
{
    history_.clear();
}

bool Client::transcribe(const uint8_t *pcm, size_t pcm_size, std::string &text, std::string &error,
                        bool wake_mode)
{
    text.clear();
    if ((pcm == nullptr) || (pcm_size == 0)) {
        error = "empty audio";
        return false;
    }

    const std::string boundary = "----ESPDeepSeekBoundary7MA4YWxkTrZu0gW";
    const std::string prefix =
        "--" + boundary + "\r\n"
        "Content-Disposition: form-data; name=\"file\"; filename=\"audio.wav\"\r\n"
        "Content-Type: audio/wav\r\n"
        "\r\n";
    const std::string suffix = "\r\n--" + boundary + "--\r\n";
    const size_t wav_size = 44 + pcm_size;
    const size_t body_size = prefix.size() + wav_size + suffix.size();

    auto *body = static_cast<uint8_t *>(
                     heap_caps_malloc(body_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
                 );
    if (body == nullptr) {
        error = "out of memory for ASR body";
        return false;
    }

    memcpy(body, prefix.data(), prefix.size());
    uint8_t *wav = body + prefix.size();
    write_wav_header(wav, static_cast<uint32_t>(pcm_size));
    memcpy(wav + 44, pcm, pcm_size);
    memcpy(wav + wav_size, suffix.data(), suffix.size());

    std::string response;
    const std::string wake_header = wake_mode ? "wake" : "";
    const bool ok = http_post(
                        asr_url(), api_key_, "multipart/form-data; boundary=" + boundary,
                        body, body_size, response, error, 10000, wake_header
                    );
    heap_caps_free(body);
    if (!ok) {
        return false;
    }

    cJSON *root = cJSON_Parse(response.c_str());
    if (root == nullptr) {
        error = "invalid ASR response";
        return false;
    }
    text = get_string(root, "text");
    cJSON_Delete(root);
    if (text.empty()) {
        /* The PC agent intentionally returns an empty transcript when it
         * filters a known Whisper hallucination (for example "词曲 李宗盛").
         * That is "no usable speech", not an ASR/network failure; let the
         * agent end a follow-up quietly instead of showing an error. */
        return true;
    }
    return true;
}

bool Client::synthesize(const std::string &text, std::vector<uint8_t> &pcm, std::string &error)
{
    pcm.clear();
    if (text.empty()) {
        error = "empty TTS text";
        return false;
    }

    cJSON *request = cJSON_CreateObject();
    if (request == nullptr) {
        error = "out of memory for TTS request";
        return false;
    }
    cJSON_AddStringToObject(request, "text", text.c_str());
    char *body = cJSON_PrintUnformatted(request);
    cJSON_Delete(request);
    if (body == nullptr) {
        error = "failed to encode TTS request";
        return false;
    }

    std::string response;
    const bool ok = http_post(
                        tts_url(), api_key_, "application/json", body, strlen(body), response, error, 15000
                    );
    cJSON_free(body);
    if (!ok) {
        return false;
    }

    const auto *bytes = reinterpret_cast<const uint8_t *>(response.data());
    if ((response.size() < 12) || (memcmp(bytes, "RIFF", 4) != 0) ||
            (memcmp(bytes + 8, "WAVE", 4) != 0)) {
        error = "TTS response is not a WAV";
        return false;
    }

    /* SAPI writes an 18-byte fmt chunk, so the data chunk is not always at
     * offset 44. Walk the chunk list instead of assuming the local header. */
    size_t offset = 12;
    while (offset + 8 <= response.size()) {
        const uint32_t chunk_size = read_le32(bytes + offset + 4);
        if (memcmp(bytes + offset, "data", 4) == 0) {
            if ((chunk_size == 0) || (offset + 8 + chunk_size > response.size())) {
                error = "TTS WAV has an invalid data chunk";
                return false;
            }
            pcm.assign(bytes + offset + 8, bytes + offset + 8 + chunk_size);
            /* The PC synthesizer returns 16 kHz mono 16-bit PCM. Peak-normalize
             * each utterance so quiet Miku/SAPI output uses the full codec
             * range; a plain volume increase cannot fix low-amplitude samples.
             * Cap the boost to avoid amplifying silence/noise excessively. */
            constexpr int32_t TARGET_PEAK = 32000;
            constexpr double MAX_GAIN = 4.0;
            int32_t peak = 0;
            for (size_t i = 0; i + 1 < pcm.size(); i += 2) {
                const auto raw = static_cast<uint16_t>(pcm[i]) |
                                 (static_cast<uint16_t>(pcm[i + 1]) << 8);
                const int32_t sample = static_cast<int16_t>(raw);
                peak = std::max(peak, (sample < 0) ? -sample : sample);
            }
            if (peak > 0) {
                const double gain = std::min(MAX_GAIN, static_cast<double>(TARGET_PEAK) / peak);
                if (gain > 1.0) {
                    for (size_t i = 0; i + 1 < pcm.size(); i += 2) {
                        const auto raw = static_cast<uint16_t>(pcm[i]) |
                                         (static_cast<uint16_t>(pcm[i + 1]) << 8);
                        const int32_t sample = static_cast<int16_t>(raw);
                        const int32_t amplified = std::clamp(
                                                      static_cast<int32_t>(std::lround(sample * gain)),
                                                      static_cast<int32_t>(-32768), static_cast<int32_t>(32767)
                                                  );
                        pcm[i] = static_cast<uint8_t>(amplified & 0xff);
                        pcm[i + 1] = static_cast<uint8_t>((amplified >> 8) & 0xff);
                    }
                    ESP_LOGD(
                        TAG, "TTS PCM peak %ld boosted by %.2fx", static_cast<long>(peak), gain
                    );
                }
            }
            return true;
        }
        offset += 8 + chunk_size + (chunk_size & 1);
    }

    error = "TTS WAV has no data chunk";
    return false;
}

bool Client::chat(const std::string &user_text, std::string &reply, std::string &error)
{    reply.clear();
    if (user_text.empty()) {
        error = "empty transcript";
        return false;
    }

    cJSON *messages = cJSON_CreateArray();
    if (messages == nullptr) {
        error = "out of memory for messages";
        return false;
    }
    add_text_message(messages, "system", SYSTEM_PROMPT);
    for (const auto &turn : history_) {
        add_text_message(messages, turn.role.c_str(), turn.content.c_str());
    }
    add_text_message(messages, "user", user_text.c_str());

    const std::string schema = device_tools_schema_json();
    cJSON *tools = cJSON_Parse(schema.c_str());
    bool ok = false;

    for (int round = 0; round < MAX_TOOL_ROUNDS; round++) {
        cJSON *request = cJSON_CreateObject();
        if (request == nullptr) {
            error = "out of memory for chat request";
            break;
        }
        cJSON_AddStringToObject(request, "model", model_.c_str());
        cJSON_AddItemToObject(request, "messages", cJSON_Duplicate(messages, 1));
        if (tools != nullptr) {
            cJSON_AddItemToObject(request, "tools", cJSON_Duplicate(tools, 1));
        }
        cJSON_AddStringToObject(request, "tool_choice", "auto");
        cJSON_AddBoolToObject(request, "stream", false);
        /* Voice replies should stay short: a long answer costs extra chat
         * time and several seconds of TTS playback. Keep room for a tool-call
         * JSON object, but cap the final reply. */
        cJSON_AddNumberToObject(request, "max_tokens", 256);

        char *body = cJSON_PrintUnformatted(request);
        cJSON_Delete(request);
        if (body == nullptr) {
            error = "failed to encode chat request";
            break;
        }

        std::string response;
        const bool request_ok = http_post(
                                    chat_url(), api_key_, "application/json", body, strlen(body), response, error, 10000
                                );
        cJSON_free(body);
        if (!request_ok) {
            break;
        }

        cJSON *root = cJSON_Parse(response.c_str());
        if (root == nullptr) {
            error = "invalid chat response";
            break;
        }
        const cJSON *choices = cJSON_GetObjectItemCaseSensitive(root, "choices");
        const cJSON *choice = cJSON_GetArrayItem(choices, 0);
        const cJSON *message = cJSON_GetObjectItemCaseSensitive(choice, "message");
        if (!cJSON_IsObject(message)) {
            error = "chat response has no message";
            cJSON_Delete(root);
            break;
        }

        const cJSON *tool_calls = cJSON_GetObjectItemCaseSensitive(message, "tool_calls");
        if (cJSON_IsArray(tool_calls) && (cJSON_GetArraySize(tool_calls) > 0)) {
            cJSON_AddItemToArray(messages, cJSON_Duplicate(message, 1));

            for (int i = 0; i < cJSON_GetArraySize(tool_calls); i++) {
                const cJSON *call = cJSON_GetArrayItem(tool_calls, i);
                const cJSON *function = cJSON_GetObjectItemCaseSensitive(call, "function");
                const std::string name = get_string(function, "name");
                const std::string arguments = get_string(function, "arguments");
                const std::string call_id = get_string(call, "id");
                std::string output;
                if (name == "get_weather") {
                    std::string location;
                    cJSON *weather_args = cJSON_Parse(arguments.c_str());
                    if (weather_args != nullptr) {
                        const cJSON *location_item = cJSON_GetObjectItemCaseSensitive(weather_args, "location");
                        if (cJSON_IsString(location_item) && (location_item->valuestring != nullptr)) {
                            location = location_item->valuestring;
                        }
                        cJSON_Delete(weather_args);
                    }
                    std::string weather;
                    std::string weather_error;
                    if (fetch_weather(location, weather, weather_error)) {
                        output = weather;
                    } else {
                        output = "天气查询失败：" + weather_error;
                    }
                } else {
                    output = device_tools_execute(
                                 name.c_str(), arguments.empty() ? "{}" : arguments.c_str()
                             );
                }

                cJSON *tool_message = cJSON_CreateObject();
                if (tool_message != nullptr) {
                    cJSON_AddStringToObject(tool_message, "role", "tool");
                    cJSON_AddStringToObject(tool_message, "tool_call_id", call_id.c_str());
                    cJSON_AddStringToObject(tool_message, "content", output.c_str());
                    cJSON_AddItemToArray(messages, tool_message);
                }
            }
            cJSON_Delete(root);
            continue;
        }

        reply = get_string(message, "content");
        if (reply.empty()) {
            error = "chat response has no content";
        } else {
            ok = true;
        }
        cJSON_Delete(root);
        break;
    }

    if (tools != nullptr) {
        cJSON_Delete(tools);
    }
    cJSON_Delete(messages);

    if (!ok) {
        return false;
    }

    history_.push_back({ "user", user_text });
    history_.push_back({ "assistant", reply });
    if (history_.size() > MAX_HISTORY_MESSAGES) {
        history_.erase(history_.begin(), history_.begin() + (history_.size() - MAX_HISTORY_MESSAGES));
    }
    return true;
}

} // namespace esp_brookesia::agent::deepseek
