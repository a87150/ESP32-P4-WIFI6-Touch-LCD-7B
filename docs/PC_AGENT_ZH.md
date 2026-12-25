# PC 中继服务（pc_monitor_agent.py）技术说明

`firmware/brookesia_master/products/system_monitor/tools/pc_monitor_agent.py` 用同一个
HTTP 进程为板端提供 **系统监视器数据** 和 **AI 语音中继**。板子只需要配置 PC 的局域网 IP
和端口（默认 `8787`）；DeepSeek Key、模型和语音资源都留在 PC 上。

## 1. 启动与依赖

```powershell
pip install psutil faster-whisper
# 可选：中文转简体的 OpenCC、Miku TTS 的 gsv-tts-lite 等按控制台提示安装

cd firmware/brookesia_master/products/system_monitor
python tools\pc_monitor_agent.py
```

默认配置：

| 项目 | 默认值 |
| --- | --- |
| HTTP 监听 | `0.0.0.0:8787` |
| 重启方式 | 修改 PC 端逻辑/模型只重启代理，无需重烧固件 |
| 上游 AI | `https://api.deepseek.com`，默认模型 `deepseek-flash` |
| 主 ASR | 本地 `faster-whisper` + `large-v3`（CUDA / `int8_float16`） |
| 唤醒校验 ASR | `small.en`（单独英文小模型） |
| TTS | `auto`：优先 Miku（GSV-TTS-Lite），不可用时 SAPI |
| 中继鉴权 | POST `/v1/*` 默认要求 Bearer Token `local` |

启动后会打印可填到板端“AI 语音助手 → 设置 → 服务器 IP/端口”的局域网地址、当前 ASR/TTS
后端与模型状态；Windows 防火墙需允许 Python 在专用网络监听 TCP `8787`（或自定义端口）。

### 1.1 DeepSeek Key 配置

任选一种（不要提交到仓库）：

```powershell
# 环境变量
$env:DEEPSEEK_API_KEY = "sk-..."

# 或命令行
python tools\pc_monitor_agent.py --api-key sk-...

# 或写入脚本旁的 deepseek_key.txt（已在 .gitignore 中忽略）
Set-Content tools\deepseek_key.txt "sk-..."
```

其他环境变量覆盖：`ASR_MODEL`、`WAKE_ASR_MODEL`、`MIKU_REF`、`MIKU_GPT`、`MIKU_SOVITS`、
`PC_AGENT_TOKEN`、`WEATHER_LOCATION`。

### 1.2 模型与本地资源位置

| 资源 | 默认路径 | 覆盖参数 / 环境变量 |
| --- | --- | --- |
| 主 ASR 模型 | `%LOCALAPPDATA%\esp32-p4-ai\faster-whisper-large-v3` | `--asr-model` / `ASR_MODEL` |
| 唤醒校验模型 | `%LOCALAPPDATA%\esp32-p4-ai\faster-whisper-small.en`（或 HF 缓存） | `--wake-asr-model` / `WAKE_ASR_MODEL`（`same` 复用主模型） |
| GSV-TTS-Lite 基础模型 | `%LOCALAPPDATA%\esp32-p4-ai\gsv` | `--miku-models` |
| Miku 微调权重 | `%LOCALAPPDATA%\esp32-p4-ai\miku\miku-e10.ckpt`、`miku_e10_s260.pth` | `--miku-gpt` / `--miku-sovits` |
| Miku 参考音频 | `%LOCALAPPDATA%\esp32-p4-ai\miku\miku_ref_cn.wav` | `--miku-ref` |

私有 Miku 权重和参考音频不随仓库分发，请遵守声音/角色权利方的使用要求。

## 2. HTTP API

### 2.1 鉴权与 CORS

- `GET /`、`GET /health`、`GET /status`、`GET /config`、`GET /v1/config`、`GET /monitor`、
  `GET /v1/monitor` **不要求** Token，供状态页和系统监视器轮询。
- `POST /v1/*` **全部要求**默认 Token `local`，请求头二选一：
  - `Authorization: Bearer local`
  - `X-Relay-Token: local`
- 空 Token（`--relay-token ""`）会关闭鉴权；板端 `ai_voice_app.cpp` 中的 `RELAY_API_KEY` 目前固定为
  `"local"`，修改 Token 时需同步修改固件并重烧。
- `--allow-client 192.168.5.2` 可重复指定，只允许这些来源 IP 发 POST；GET 不受其限制。
- 仅用于局域网 HTTP，不含 TLS；建议在可信内网使用并配合防火墙/来源 IP 限制。

### 2.2 端点一览

| 方法与路径 | 请求 | 响应 | 说明 |
| --- | --- | --- | --- |
| `GET /`、`/index.html` | — | HTML 状态页 | 显示板端可填写的地址和当前配置 |
| `GET /health`、`/status` | — | JSON | `monitor_ready`、Key 是否配置、ASR/TTS 后端、模型、鉴权状态等 |
| `GET /config`、`/v1/config` | — | JSON | provider、model、asr、tts、各路径（`/v1/chat/completions`、`/v1/tools/asr`、`/v1/tts`） |
| `GET /monitor`、`/v1/monitor` | — | JSON | CPU、内存、磁盘使用率/总量、网络速率、磁盘 I/O、CPU/GPU 温度、GPU 利用率等；采样未就绪返回 503 |
| `POST /v1/tools/asr` | WAV 二进制（RIFF/WAVE） | `{"text": "..."}` | 默认用主 ASR；带请求头 `X-ASR-Mode: wake` 时用 `small.en` 快速校验 |
| `POST /v1/tts` | JSON 字符串、`{"text":"...","voice":"..."}` 或纯文本 | 16 kHz 单声道 WAV 二进制，响应头 `X-TTS-Voice` | 文本为空返回 400；Miku 合成文本上限 200 字符，超限或失败时回退 SAPI；单次请求体上限 32 MB |
| `POST /v1/weather` | `{"location":"上海"}` 或空对象/空体 | `{"ok":true,"text":"..."}`；失败为 `{"ok":false,"error":"..."}`（HTTP 200） | 默认地点为北京或 `WEATHER_LOCATION`；通过 wttr.in 查询 |
| `POST /v1/chat/completions`（以及其余 `/v1/*`） | OpenAI 兼容 JSON（或任意上游路径体） | 透传上游响应 | 转发到 `--base-url` 后的相对路径；Key 由 PC 插入；`--model` / `--system-prompt` 会覆盖或追加 |

示例（PowerShell 使用 `curl.exe`）：

```powershell
# 状态页/健康检查
curl.exe http://127.0.0.1:8787/status

# TTS 合成（返回二进制 WAV，保存到 out.wav）
curl.exe -X POST http://127.0.0.1:8787/v1/tts `
  -H "Authorization: Bearer local" `
  -H "Content-Type: application/json" `
  -d '{"text":"你好，我是初音未来"}' --output out.wav

# 模拟板端静默唤醒校验
curl.exe -X POST http://127.0.0.1:8787/v1/tools/asr `
  -H "Authorization: Bearer local" `
  -H "Content-Type: audio/wav" `
  -H "X-ASR-Mode: wake" `
  --data-binary "@wake_clip.wav"
```

### 2.3 ASR 与 TTS 响应细节

- ASR 请求体上限 `32 MB`；必须包含有效的 RIFF/WAVE 数据。板端通常上传 16 kHz 单声道 PCM WAV。
- `wake_mode` 使用 `small.en`、强制英文解码并限制 `max_new_tokens=24`，只用于确认是否说了
  “Hi Miku”；常规命令仍由主模型 `large-v3` 多语言识别。
- `/v1/tts` 会先执行 Miku 多音字/省略号规范化；多音字与省略号只改送入 TTS 的文本，不改板端显示或日志。
- 本地 ASR 与 TTS 模型在后台异步预热。为避免 CUDA 启动冲突，`LocalASR` 会等待 Miku TTS
  的 `prewarm_event`（最长约 60 s）再加载 CTranslate2 模型；预热期间请求可能稍慢，预热完成后恢复。

## 3. 命令行参数速查

### 3.1 HTTP、监控与安全

| 参数 | 默认 | 说明 |
| --- | --- | --- |
| `--http-host` | `0.0.0.0` | HTTP 绑定地址 |
| `--http-port` | `8787` | 板端配置的 HTTP 端口 |
| `--relay-token` | `PC_AGENT_TOKEN` 或 `local` | POST `/v1/*` 共享 Token；空值关闭鉴权 |
| `--allow-client IP` | 空 | POST 来源 IP 白名单，可重复 |
| `--interval` | `1.0` | 采样与旧版 UDP 广播周期（秒） |
| `--lhm-url` | `http://127.0.0.1:8085/data.json` | LibreHardwareMonitor 数据地址；空字符串禁用 |
| `--disk` | `C:\`（Windows）/ `/` | 无固定卷时的回退磁盘路径 |
| `--host`、`--port`、`--no-udp` | `255.255.255.255`、`9999`、关闭广播 | 旧版系统监视器 UDP 广播设置；HTTP 监控不需要 UDP |
| `--check-temps` | — | 打印检测到的 CPU/GPU 温度后退出 |

温度/GPU 说明：CPU 温度优先读 LibreHardwareMonitor，失败时回退 Windows ACPI 热区（较粗）；
GPU 利用率来自 `nvidia-smi`，无 NVIDIA 卡时返回 `-1`，板端显示 `N/A`。

### 3.2 ASR 与对话

| 参数 | 默认 | 说明 |
| --- | --- | --- |
| `--asr` | `local` | `local` / `deepseek` / `auto`（auto 在本地未就绪且配置 Key 时临时走云端） |
| `--asr-model` | 本地 `large-v3` 路径或模型名 | 主识别模型 |
| `--asr-device` | `cuda` | `auto` / `cpu` / `cuda` |
| `--asr-compute-type` | `int8_float16` | `int8` / `int8_float16` / `float16` / `float32` |
| `--asr-language` | `auto` | 自动中/日/英；`zh` / `ja` 可强制语言 |
| `--wake-asr-model` | `small.en` | 仅唤醒校验模型；`same` 复用主模型 |
| `--base-url` | `https://api.deepseek.com` | 兼容 OpenAI 的上游地址 |
| `--model` | `deepseek-flash` | 聊天上游模型名，由 PC 覆盖请求 |
| `--system-prompt` | 空 | 追加到系统提示的额外指令；空则只保留板端提示 |
| `--api-key` / `--api-key-file` | 环境变量或 `deepseek_key.txt` | DeepSeek Key 配置方式 |
| `--upstream-timeout` | `120.0` | 上游 AI 请求超时秒数 |

### 3.3 TTS

| 参数 | 默认 | 说明 |
| --- | --- | --- |
| `--tts` | `auto` | `auto` 优先 Miku / `miku` 强制 / `sapi` 强制 |
| `--tts-voice` | `Microsoft Huihui Desktop` | SAPI 默认中文声音 |
| `--miku-ref`、`--miku-prompt` | Miku 目录下参考 WAV 与文本 | 参考音频和其对应文本 |
| `--miku-models` | `%LOCALAPPDATA%\esp32-p4-ai\gsv` | GSV-TTS-Lite 基础模型目录 |
| `--miku-gpt`、`--miku-sovits` | Miku 目录下 `.ckpt` / `.pth` | 可选的微调权重 |
| `--miku-device` | `cuda` | `cuda` 或 `cpu` |

## 4. 运行日志与排障提示

常见日志行：

- `ASR local: <毫秒> ms, wake_mode=True/False, text='...'`：每次识别结果与耗时（正常命令
  通常约 0.8–1.5 s，wake 校验约 0.2–0.5 s，取决于 GPU 与系统负载）。
- `TTS [Miku]` / `TTS [SAPI (...)]`：实际使用的合成后端和耗时/字节数。
- `Weather: ...`：天气查询结果；查询失败不会让代理退出。
- `Local ASR failed: ...`：本地识别异常；`--asr local` 下返回 500，`auto` 模式会尝试云端回退。

Windows 控制台曾因 GBK 编码打印日文/中文抛出 `UnicodeEncodeError`，代理已用 UTF-8
`errors="replace"` 配置标准输出/错误流；若在旧终端仍看到乱码，可先 `chcp 65001` 或用
UTF-8 重定向日志。代理已捕获 keep-alive 连接被板端/脚本强制关闭产生的
`ConnectionResetError`/`BrokenPipeError`，不会刷堆栈。
