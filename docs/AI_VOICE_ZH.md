# AI 语音助手与本地唤醒

本文说明板端 `brookesia.waveshare.ai_voice`、DeepSeek Agent 组件与 PC 中继之间的协作方式，
重点是本地 `Hi Miku` 唤醒、静默校验、连续对话、ASR/TTS 链路及维护约束。

## 1. 总体链路

```text
板载麦克风
  └─ AFE 16 kHz 直接音频流
       ├─ 本地 log-mel CNN KWS（Hi Miku，常驻本地，不把 PCM 上传）
       │    └─ 候选命中 → 截取预录音频 → POST /v1/tools/asr（X-ASR-Mode: wake）
       │         └─ PC small.en 判断是否包含 "Hi Miku" 语音
       │              ├─ 未通过：静默丢弃，无提示音/无状态文字/不录音
       │              └─ 通过：播放唤醒提示音或直接进入命令录音
       └─ 命令录音（VAD 切句）→ POST /v1/tools/asr（主模型 large-v3）
            → 本地规则/时间/天气或 POST /v1/chat/completions（DeepSeek）
            → POST /v1/tts（GSV-TTS-Lite Miku，失败回退 Windows SAPI）
            → 板端 16 kHz PCM 归一化播放
```

板端只是 UI、麦克风、扬声器和 HTTP 客户端；ASR、对话、TTS 和按键/密钥都在 PC。
**本地 KWS 未命中前不录音上传**；命中后也必须先经过静默 ASR 校验才允许进入命令回合。

## 2. 使用流程

1. 在 AI 语音助手中点“设置”，填写 PC 的局域网 IP 与端口（默认 `8787`，与系统监视器共享同一地址）。
2. 模型、Key、ASR、TTS 均在 PC 端 `pc_monitor_agent.py` 配置，板端不需要烧录或保存密钥。
3. 说 `Hi Miku`。本地 KWS 命中并静默校验通过后：
   - 若只说了唤醒词：等待 `320 ms` 命令起始宽限仍无命令，则播放本地 Miku 短提示音；随后经过 `560 ms` 静音等待再打开追问麦克风窗口（避免提示音尾音被当成命令）。
   - 若已经接着说了命令：校验后直接开始/继续命令录音，不额外切掉句首。
4. 回答结束后会话保持打开，进入“追问窗口”：
   - 默认等待 `6 s`，可在设置中调整为 **3–30 s**，保存在 NVS `ai_voice / follow_up_s`；
   - 窗口内可直接继续提问，无需再次说唤醒词；
   - 静默超时后安静关闭会话，回到 `待唤醒（Hi Miku）`；
   - 追问窗口内再次说出唤醒词，会用“我在”确认并重新打开监听；
   - 会话有 60 s 无新有效指令的总空闲保护，防止噪声环境无限续窗。
5. 说出明确的结束语（如 `再见` / `さようなら` / `goodbye` 等）可结束会话。
6. **停止**：中断当前播放/回合并返回 `待唤醒（Hi Miku）`，不会破坏应用或结束本地 KWS；下一次 `Hi Miku` 可直接工作，无需重新点“开始”。

### 2.1 切换应用与后台监听

- 打开其他应用时，AI 语音通过 `GetActiveApp` / `PauseApp` 先挂起自己，随后可在状态栏看到并点按恢复。
- 后台监听默认**关闭**（NVS 键 `bg_listen2`；旧的 `bg_listen` 键会被忽略，避免老设备迁移后误开）。
- 关闭后台监听时，挂起会暂停会话并停止本地 KWS；开启时只保留本地 KWS 在后台等待唤醒，仍不会上传 PCM。
- AI 语音应用从不自动启动。

## 3. 本地唤醒 KWS

### 3.1 模型与特征

- 使用自定义小型 log-mel CNN，在 AFE 的 16 kHz 单声道直接流上运行，**替代 WakeNet**。
- 模型权重生成在 `firmware/brookesia_master/service/agent/brookesia_agent_deepseek/src/miku_kws_model.cpp/.hpp`，由 `miku_kws.cpp` 调用；不依赖 `model` 分区或 WakeNet 模型包。
- 输入参数：16 kHz、25 ms 窗（400 点）、10 ms 帧移（160 点）、512 点 FFT、40 个 mel 滤波器、1 s 分析窗口；模型使用约 0.8 s（80 帧）窗口。
- 网络结构（由生成的 `miku_kws_model.hpp` 常量定义）：3 层 3×3 卷积，通道 `1 → 24 → 32 → 32`，卷积后接 ReLU、2×2 最大池化，全局平均池化，FC `32 → 64 → 1`。
- 唤醒阈值 `KWS_WAKE_THRESHOLD = 0.45`。板端检测逻辑区分完整短语与短窗路径：
  - 完整 `Hi Miku` 短语可直接接受；
  - 单窗/短回合需要足够置信度与可信语音长度：强路径 `>= 0.85`，或中等路径 `>= 0.48` 且至少 12 个语音帧、RMS `>= 70`；
  - 数字静音/极低电平窗口不会被高分误触发（有电平门限保护）。
- 回放 TTS 结束时抑制 KWS 输入 `1 s`（`KWS_SUPPRESS_AFTER_TURN_US`），避免回答尾音/回声再次唤醒。

### 3.2 推理加速实现

`miku_kws.cpp` 中已实现：

- 卷积、ReLU 与 2×2 池化融合在单次遍历中完成，避免为中间卷积结果反复读写 PSRAM；
- 工作区 `Workspace`（约 `126080` 字节）优先使用内部 RAM 分配；若内部堆不足则自动回退到 PSRAM，并打印警告；
- 固定的 KWS 状态/窗口保持在 PSRAM，热路径 mel/卷积缓冲在内部 RAM；
- mel 滤波器边界预先计算，减少重复搜索；
- RMS 使用 64 位累加，避免长帧溢出；
- 调度周期 `kInferencePeriodMs = 150 ms`；若一次推理超过周期则连续执行下一窗口（back-to-back），不再逐阶段 `vTaskDelay(1)`。

实测参考（同一块 7B 板、PC 负载不同会波动）：

| 指标 | 旧实现 | 新实现 |
| --- | --- | --- |
| 板端候选延迟 `kws_age` | 中位约 `713 ms`（范围约 `656–770 ms`） | 实测约 `361–368 ms` |
| 静默唤醒校验 PC 推理 | `large-v3` 约 `0.8–1.0 s` | `small.en` 约 `0.2–0.5 s`（系统高负载时约 `0.38–0.49 s`） |
| 板端唤醒校验往返 `asr_ms` | 约 `1.2–1.3 s` | 约 `1.04–1.08 s` |

> 唤醒校验总延迟仍包含板端上传约 75 KB WAV 的 Wi-Fi 传输时间；在内部 RAM 工作区分配后，
> 启动日志示例为 `Workspace 126080 bytes allocated in internal RAM (...)`，内部空闲堆约剩 96 KB，
> 未出现回退 PSRAM。修改内存布局时请同时观察该日志和系统稳定性。

### 3.3 预录与静默校验

- 板端在 PSRAM 环形缓冲保留 `4 s` 预录音频。
- KWS 在窗口结束后的推理完成时才通知 Agent；`seed_preroll()` 会从唤醒窗口结束前最多 **2.0 s** 开始截取到当前最新音频，确保慢速/跨窗的 “Hi Miku” 开头不被截断，同时仍上传完整的唤醒词。
- 验证请求走 `POST /v1/tools/asr`，带 `X-ASR-Mode: wake` 请求头；PC 端对 wake 模式只使用 `small.en`，并限制 `max_new_tokens=24`。
- 验证未通过时：
  - 不上屏“聆听中”或错误状态；
  - 不播放提示音；
  - 不进入命令录音回合，丢弃候选并回到待唤醒。
- 验证通过且为 pure wake-only 时，代码先等 `COMMAND_START_GRACE_US = 320 ms` 检查是否已有命令语音开始；没有则播放提示音并进入提示音后的静音等待。普通唤醒命令宽限常数 `WAKE_COMMAND_GRACE_MS = 900 ms` 用于完整回合起始阶段，防止用户自然停顿导致首句被提前结束。

## 4. 命令录音与 VAD

核心参数位于 `service/agent/brookesia_agent_deepseek/src/agent_deepseek.cpp`：

| 参数 | 值 | 作用 |
| --- | --- | --- |
| `SPEECH_RMS_THRESHOLD` / `SILENCE_RMS_THRESHOLD` | `72 / 55` | 起始门限/迟滞门限；软声命令发出后不会因低于 72 立即丢失 |
| `MIN_SPEECH_MS` | `300 ms` | 拒绝单帧噪声/提示音尾音，同时不截断很短的中文命令 |
| `SILENCE_MS` | `700 ms` | 静音切句；旧值 800 ms 偏长/易与上传重叠，700 ms 用于自然停顿 |
| `MAX_RECORD_MS` | `8000 ms` | 单回合最长录音 |
| `PRE_ROLL_BYTES` / `PREROLL_MS` | `200 ms` / `1200 ms` | 预录与上传中包含唤醒词上下文，便于验证 |
| `VAD_ONSET_GUARD_MS` | `300 ms` | 追问/提示音后的起始保护，忽略说话人尾音和提示音衰减 |
| `WAKE_ONSET_GUARD_MS` | `220 ms` | 唤醒回合起始保护 |
| `CUE_PLAYBACK_SETTLE_MS` | `560 ms` | 提示音播放后的麦克风静音等待 |
| `TTS_TAIL_MS` | `350 ms` | TTS 结束后等待扬声器/I2S 尾音 |
| `ENCODER_STALL_TIMEOUT_US` | `1500 ms` | 编码流异常中断时恢复待唤醒，避免卡在 listening |
| `NETWORK_RETRY_COUNT` / 间隔 | `10 × 2000 ms` | Wi-Fi 瞬断时等待链路恢复后重传当前音频 |
| `SESSION_IDLE_TIMEOUT_US` | `60 s` | 长时间无有效新指令的总保护 |

PC 上传前还会对极安静的板端音频做归一化：峰值低至 `0.008` 时最多放大 `80×`；中文片段低平均 logprob 最多保留到 `-1.35`，避免正确但轻声的中文问题被丢弃。改变这些门限前请同时检查正常命令捕获率和回声误触发率。

## 5. PC ASR 与多语言判定

- 主 ASR：`faster-whisper large-v3`，默认 CUDA、`int8_float16`，模型位于
  `%LOCALAPPDATA%\esp32-p4-ai\faster-whisper-large-v3`（可由 `--asr-model` 或 `ASR_MODEL` 覆盖）。
- 唤醒校验：独立英文模型 `small.en`，自动从
  `%LOCALAPPDATA%\esp32-p4-ai\faster-whisper-small.en` 或 Hugging Face 缓存解析；
  `--wake-asr-model` / `WAKE_ASR_MODEL` 可指定路径，值为 `same` 时复用主模型。
  命令识别仍使用主模型，因此切换校验模型不需要重新烧录板子。
- `--asr-language auto` 默认开启，按话语检测中文/日文/英文；也可用 `zh` / `ja` 强制语言。
- 语言混淆修正：中文判定低于 `0.80` 或英文判定低于 `0.55` 时，PC 会用日文重解码同一音频，
  若结果包含假名且置信度可比则优先采用，避免短日文命令被识别成中文后得到中文回答。
  中文中若已有明确普通话虚词则跳过日文重试；只有汉字的日文重试还需通过绝对置信度门限。
  低声常见的日文寒暄/幻觉（例如低分 `こんにちは。` 或 `ご視聴ありがとうございました`）会被拒绝，
  不生成错误回复。
- 中文转写结果会经 OpenCC（或内置回退表）从繁体转为简体，用于板端命令匹配；**日文不做转换**。
- 安静音频会被峰值归一化到至少峰值 `0.008`（最多 `80×` 放大），必要时在 `zh`/`ja` 之间重试。
- `ESP32_ASR_DEBUG_DIR` 可让 PC 端保留最近的板端原始音频片段用于 VAD/回声诊断，默认关闭且不上传。

## 6. 对话、显示与 TTS

### 6.1 对话与系统工具

- PC 代理默认把聊天请求转发到 DeepSeek（默认模型 `deepseek-flash`，API Key 只保存在 PC）；
  `--model` / `--system-prompt` 由 PC 强制覆盖请求内容。
- 回复语言跟随用户当前回合（简体中文 / 日文 / 英文）；尽量保持短句，避免生僻字或字体子集
  不包含的字符，防止板端出现缺字 `x`。板端字体子集覆盖 GB2312、常用繁体、JIS X 0208 与假名。
- 本地能力：
  - `get_time`：板端本地时间；
  - 天气：通过 PC `POST /v1/weather` 获取；默认北京，说出“上海天气”等城市名可覆盖；
    PC 端也可用 `WEATHER_LOCATION` 设置默认城市。

### 6.2 Miku TTS 与回退

- 首选本地开源 `GSV-TTS-Lite` + Miku 微调模型（`miku-e10.ckpt`、`miku_e10_s260.pth`、
  `miku_ref_cn.wav`），文件位于 `%LOCALAPPDATA%\esp32-p4-ai\miku\`，基础模型位于
  `%LOCALAPPDATA%\esp32-p4-ai\gsv\`。
- PC 合成后转成 **16 kHz 单声道 WAV** 返回板端；模型缺失、预热未完成、异常或结果过短时，
  自动回退 Windows SAPI：
  - 中文默认 `Microsoft Huihui Desktop`；
  - 日文 `Microsoft Haruka Desktop`；
  - 英文 `Microsoft Zira Desktop`。
- `--tts auto` 优先 Miku、`--tts miku` 要求 Miku、`--tts sapi` 强制 SAPI；`--tts-voice` 控制
  SAPI 中文默认声音。
- 板端在播放前对 16 kHz PCM 做峰值归一化（目标约 98%，最大 4×，静音不放大），避免 Miku
  输出头寸不足导致音量偏小；这与编解码器音量设置是两套独立控制。

### 6.3 中文多音字

`tools/miku_pronunciation.py` 维护三张表：

1. `ZH_PRONUNCIATION_OVERRIDES` / `QU3_WORDS`：给 pypinyin 注册整词拼音覆盖（保留原字符做 BERT 特征），
   例如 `新曲 / 主题曲 / 曲风 → qǔ`、`重来 → chóng`、`踏实 → tā shi`、`说客 → shuì kè`；
2. `ZH_HOMOPHONE_REPLACEMENTS`：针对 jieba 会拆成单字、导致整词条无法匹配的词，或 `曲作者` 等
   多音组合，仅在送入 TTS 的私有文本中替换为无歧义同音字（如 `重来 → 崇来`、`曲作者 → 取作者`），
   板端显示和日志保留原始字符。

新发现问题时在对应表中增加条目即可，属于 PC 端逻辑，只需重启代理，无需烧录板子。

### 6.4 省略号处理

GSV-TTS-Lite 会把 `…` 等省略号映射成停顿 phone，导致微调模型念得含糊或拖长。`normalize_miku_text()`
在**仅限 TTS 的文本副本**中，把连续省略号（`……`、`...`、`。。。` 等）替换为普通逗号（末尾则替换为句号），
送入语音合成；板端显示和日志文本不变。新增符号/标点问题时先检查该函数，不要直接修改显示文本。

## 7. 本地唤醒模型训练与调试

- 训练脚本：`firmware/brookesia_master/products/system_monitor/tools/train_miku_kws.py`
- 数据：脚本用本地 Windows SAPI 声音（Zira / Haruka / Huihui）和正在运行的 PC 代理
  `/v1/tts` 生成合成正/负样本，并做增强；训练后在 `build/miku_kws/report.txt` 输出评估结果。
- 输出：覆盖 `service/agent/brookesia_agent_deepseek/src/miku_kws_model.cpp/.hpp`，随后需重新编译。
- 运行时常用日志字段：
  - `Workspace ... allocated in internal RAM (free ... -> ..., largest ...)`：观察内部 RAM 是否成功分配；
  - `Pre-roll seeded: ... verify=... kws_age=... ms speech_frames=... max rms ...`：`kws_age` 为窗口快照到候选排队延迟；
  - `Wake verify: wake_only=... command_after=... pcm_len=... asr_ms=...`：唤醒校验结果与耗时；
  - `Ignoring local KWS candidate without verified wake word ...` / `Ignoring local KWS candidate ...`：静默拒绝路径；
  - `Wake-only acknowledged`、`Follow-up window open`、`Conversation ended; waiting for local wake word` 描述正常流程状态。

## 8. 维护约束

- 不要把唤醒提示音、状态文字或“聆听中”提前到静默 ASR 校验之前，否则背景声音会造成误唤醒反馈。
- Stop 必须只结束当前回合/播放并回到本地待唤醒，不能销毁 Agent 或卸载本地 KWS。
- 更改唤醒相关参数后至少验证：真实唤醒、纯唤醒提示音、唤醒后立即短命令、背景媒体/无关说话静默拒绝、
  连续追问和多语言回复。
- 私有 Miku 权重、参考音频不属于本仓库；替换模型或声音只改 PC 端文件与参数，不需要重烧板子。
- 更细的 PC 中继接口和启动参数见 [PC_AGENT_ZH.md](PC_AGENT_ZH.md)。
