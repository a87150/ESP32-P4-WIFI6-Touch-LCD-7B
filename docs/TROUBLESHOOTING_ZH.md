# 故障排查与维护笔记

本文按故障域汇总本产品固件的常见现象、原因和处理方式。

## 1. 构建、烧录与串口

### 1.1 首次构建停在 esp-sr

**现象**：刚下载 `managed_components` 后 CMake 配置在 `espressif__esp-sr` 处失败或停止。

**原因**：esp-sr 的预编译库选择/旧次元重定位与 IDF 6.1、P4 rev < 3.0 不兼容，补丁在首次配置时自动运行；新下载组件需要重新触发一次配置。

**处理**：重新运行 `idf.py reconfigure` 或再次执行 `idf.py build`；必要时确认
`products/system_monitor/CMakeLists.txt` 调用的 `tools/patch_esp_sr_less_v3.py` 已执行成功。
如果报 `R_RISCV_RVC_LUI` 重定位错误，也属于该补丁未正确应用或组件被覆盖。

### 1.2 `idf.py build` 输出异常/进程返回码异常

先在同一个 ESP-IDF 环境中确认配置完成；Windows 上可进入产品 `build/` 目录直接运行
`ninja -j 4` 做增量链接。不要跳过 `CONFIG_ESP32P4_SELECTS_REV_LESS_V3`、360 MHz 或
`CONFIG_SPIRAM_XIP_FROM_PSRAM=n`。若出现 “Project build complete”，应检查 `build/system_monitor.bin`
和 `build/storage.bin` 是否都已更新。

### 1.3 烧录失败或 COM 口被占用

- 关闭串口监视器、持续日志脚本、其他 esptool/IDE 进程，确保 COM 口独占。
- 烧录前确认 `build/system_monitor.bin` 存在；`flash_app.ps1` 只有在 `storage.bin` 存在时才同时写存储分区。
- `storage.bin` 为 16 MiB，460800 波特率下耗时较长，耐心等待写入与校验结束；不要在烧录中途拔出或重启。
- 不要使用 `idf.py flash`；只通过 `flash_app.ps1` 写 `0x110000` 与 `0x1000000`。
- 测试时不要随意关闭/重启占用 USB-Serial/JTAG 的串口工具，`CHIP_USB_UART_RESET` 可能导致板子复位，
  表现为 AI 语音中断/重启。

## 2. 网络与 C6

### 2.1 `Version mismatch: Host [2.12.0] > Co-proc [0.0.0]`

这是出厂 C6 固件过旧导致的 ESP-Hosted 版本不匹配，**不是无害日志**。当前板端已经避开
`esp_wifi_sta_get_ap_info()` 以避免无效指针 panic，但这意味着 Wi-Fi 状态栏不显示 RSSI，只显示
连接图标。请按 [BUILD_FLASH_RECOVERY_ZH.md](BUILD_FLASH_RECOVERY_ZH.md) 的 UART 流程更新 C6；
在 C6 修复前：

- 不要恢复 Wi-Fi HAL 中对 `esp_wifi_sta_get_ap_info()` 的轮询；
- 不要把 `CONFIG_C6_OTA_ON_BOOT` 打开（旧 C6 不支持该 OTA RPC）；
- 不要把 Wi-Fi RSSI 缺失误判为 Wi-Fi 未连接，检查 IP/事件状态与 HTTP 代理连通性。

### 2.2 无法连接 PC 代理

1. 确认 PC 代理已启动且板端填写的 IP、端口正确（默认 `8787`）；系统监视器与 AI 语音共享该地址。
2. Windows 防火墙允许 Python 在专用网络监听端口；必要时用 `--allow-client` 限定板端 IP。
3. POST `/v1/*` 需要 `Authorization: Bearer local`（`ai_voice_app.cpp` 中写死）或
   `X-Relay-Token`；若修改过 `--relay-token`，需保持与板端一致或重新烧录。
4. PC 代理启动日志会打印本机可用局域网 IP；先访问 `http://127.0.0.1:8787/status` 检查模型/鉴权状态。

### 2.3 找不到 Wi-Fi 信号/蓝牙不能连音频设备

- 无经典蓝牙/A2DP：当前 C6 固件只提供 BLE，不支持音频投放到经典蓝牙音箱。
- 无 SD 卡启动时出现 `sdmmc_init_ocr ... 0x107` 或无卡提示属于正常探测噪声，不是启动失败。

### 2.4 Wi-Fi 已连接但停在 DHCP 获取阶段

**现象**：`Wifi.GetGeneralState` 返回 `Connected`，但 Device 网络状态仍显示 `Connecting`、`ip_state=Acquiring`，
或没有有效 IP；系统监视器和 PC 代理均显示不可达。

**原因**：板端重启或异常重启后，Wi-Fi 服务与 ESP-Hosted/DHCP 收尾不同步，链路已连接但地址尚未获取；
不是 C6 完全掉线。

**处理**：

1. 不要重烧固件；先执行 `Wifi TriggerGeneralAction` 的 `Stop → Start → Connect`，每步等待状态稳定。
2. 等待 Device 状态变为 `LocalNetworkReady`、`ip_state=Ready` 并取得局域网 IP（例如 `192.168.5.4`），
   随后验证 `http://<PC_IP>:8787/status`。
3. 只执行 `Disconnect → Connect` 有时不足以重新触发 DHCP；若多次仍失败，保留串口日志再排查 C6/Hosted。
4. 不要用 `idf.py flash` 或随意复位 USB-Serial 来“修复”网络，避免打断当前会话和引入新的重连问题。

## 3. AI 语音：唤醒、ASR 与回声

### 3.1 背景声音被误唤醒/误回复

产品设计为本地 KWS 先门控，再经 PC `small.en` 静默校验，未验证不播放提示音、不显示“聆听中”、
不录音；校验失败时日志会出现 `Ignoring local KWS candidate ...` 且无 UI/音频反馈。如果出现真实误触发：

- 确认没有绕过静默验证直接播放提示音/开麦；检查 `agent_deepseek.cpp` 中 `wake_verify_pending_` 路径。
- 本地阈值 `KWS_WAKE_THRESHOLD=0.45` 与语音长度/RMS 门限位于 `miku_kws.hpp/.cpp` 和 `agent_deepseek.cpp`；
  调整前先确认静默校验模型 `small.en` 是否可用，而不是单纯提高本地阈值导致正常唤醒变少。
- `KWS_SUPPRESS_AFTER_TURN_US = 1 s` 用于 TTS 尾音防回声；`CUE_PLAYBACK_SETTLE_MS = 560 ms`、
  `VAD_ONSET_GUARD_MS = 300 ms`、`WAKE_ONSET_GUARD_MS = 220 ms` 用于提示音/说话人尾音；不要单独删掉。
- 可用 `ESP32_ASR_DEBUG_DIR` 保存 PC 端最近 raw clips 分析是否存在提示音回声或环境噪声；
  该功能默认关闭且只在本地保留文件。

### 3.2 唤醒后没有提示音/没有进入录音

- 纯唤醒词会先等 `320 ms` 的命令起始宽限；若仍无命令语音，才播放本地 Miku 提示音并等待 `560 ms` 后开追问窗口。
  如果用户马上开始说话，会跳过“纯唤醒”提示并直接进入命令；这是为了避免截断句首。
- 唤醒校验失败时不会播放提示音也不会显示状态，请查看串口 `Wake verify` 与 PC `ASR local ... wake_mode=True`。
- 确认 PC `small.en` 模型可用（`%LOCALAPPDATA%\esp32-p4-ai\faster-whisper-small.en` 或 HF 缓存）；
  必要时用 `--wake-asr-model same` 让校验复用主模型排查。PC 端改动只需重启代理。
- 如果仅在离开 AI 应用后无法唤醒：后台监听默认关闭，在 AI 设置中开启“后台监听”
  （NVS `bg_listen2`；旧键 `bg_listen` 不生效）。

### 3.3 中文问题被识别成日文后答非所问/空转写

PC 端已有修正逻辑：

- 中文/英文判定置信度低时才用日文重解码；含普通话虚词的中文跳过日文重试；日文结果需有假名且置信度可比，
  纯汉字日文还需过绝对置信度门限；低分日文寒暄幻觉直接拒绝。
- 安静音频峰值归一化到 `0.008`（最多 80×）；低平均 logprob 中文保留到 `-1.35`；`zh`/`ja` 自动重试。
- 若仍出现明确语种错误，临时重启 PC 代理加 `--asr-language ja` 或 `zh` 验证，再回来修正自动判定规则；
  该修改无需烧录板子。日志出现 `UnicodeEncodeError` 通常说明运行的不是当前已做 UTF-8 stdio 处理的代理版本。

### 3.4 Miku TTS 发音错误

- 多音字问题在 `tools/miku_pronunciation.py` 中修复：
  - 整词可匹配的添加到 `ZH_PRONUNCIATION_OVERRIDES` 或 `QU3_WORDS`；
  - jieba 拆词、整词匹配不到的添加到 `ZH_HOMOPHONE_REPLACEMENTS`（仅改送入 TTS 的私有文本，
    显示和日志保留原文）。
- 修改后只需重启 `pc_monitor_agent.py`，无需重烧固件。

### 3.5 TTS 在省略号处含糊/拖长

`normalize_miku_text()` 在 TTS 私有文本中把 `……`、`...`、`。。。` 等连续省略号替换成逗号或末尾句号，
避免 GSV-TTS-Lite 的停顿 phone 被微调模型念坏。板端显示原文不变。新增标点问题在 PC 端
`normalize_miku_text()` 处理，不要改显示文本。

### 3.6 TTS 声音小或缺失

- 板端对 16 kHz PCM 做峰值归一化到约 98%（最大 4×），编解码器音量是另一套控制；先把系统音量调到合适值。
- 若 Miku 不可用/预热未完成/合成过短，会自动回退 SAPI（中文 Huihui、日文 Haruka、英文 Zira）；
  查看代理启动日志和 `TTS [SAPI ...]` 选择。Miku 私有模型缺失不影响 SAPI 兜底，但不会得到 Miku 音色。
- 控制台中文/日文乱码通常是终端编码问题，不是 TTS 数据乱码；WAV 以二进制返回，不应经过文本编码转换。

### 3.7 连续对话/静音等待异常

- 追问等待由 AI 设置保存在 NVS `ai_voice / follow_up_s`（默认 6 s，有效 3–30 s）；若超时立即结束检查设置值。
- 静音切句 `SILENCE_MS=700 ms`、起始门限 `SPEECH_RMS_THRESHOLD=72`、迟滞门限 `55`、
  最小语音 `300 ms`、最长录音 `8000 ms`；改门限后要同时测试轻声短命令和背景噪声。
- 追问窗口开头 `300 ms` 会忽略 VAD 起始，避免上一轮 TTS 尾音被当成用户语音；若用户开口过早被吞，
  可让其稍等提示音结束再说话，或评估缩短提示音/等待参数，但要保持回声隔离。
- Wi-Fi 短暂中断时录音会等待重试最多 `10 × 2 s`；总会话仍有 60 s 无新有效指令保护。
- 停止按钮应只中断当前播放/回合并回到 `待唤醒（Hi Miku）`，不应停止 Agent 或卸载本地 KWS；
  如果停止后无法再次唤醒，检查 Agent 是否被销毁或 KWS 未被重新启用。

## 4. 内存与性能

### 4.1 KWS 内部 RAM 工作区

启动日志：

```text
Workspace 126080 bytes allocated in internal RAM (free <before> -> <after>, largest <largest>)
```

- 优先分配内部 RAM；成功后内部空闲堆可能只剩约 90–100 KB。当前应用/音频/Wi-Fi 可正常运行，
  但增加长期占用内部 RAM 的模块前要先看此日志。
- 若出现 `Workspace ... fell back to PSRAM` 警告，KWS 仍能工作但延迟会变差；若出现
  `Failed to allocate KWS workspace`，检查启动顺序/内部内存碎片与任务栈分配。
- 不要把 `State`（约 96 KB，含 4 s 预录环/窗口）不必要地改回内部 RAM 挤占栈/系统堆；
  优化优先保持热工作区在内部 RAM。

### 4.2 唤醒/识别延迟偏高

- 当前实测 `kws_age` 约 0.36 s；旧实现约 0.7 s。PC 高内存/CPU 负载会让 `small.en` 从约 0.2 s 拖到近 0.5 s。
- 板端 `Wake verify` 的 `asr_ms` 还包含上传约 75 KB WAV 的 Wi-Fi 时间；结合 PC 日志中
  `ASR local: ... ms` 可区分板端传输/排队与模型推理耗时。
- PC 代理启动时会等待 Miku TTS `prewarm_event` 再加载 CTranslate2，避免 CUDA 启动竞争；预热期间
  请求变慢属正常，完成后恢复。代理运行时会持续采样 PC 状态；不要在同一端口重复启动代理。
- 若需修改唤醒 CNN，运行 `tools/train_miku_kws.py` 后必须重新编译并烧录应用分区；不要只改生成的权重文件而不重建。

## 5. 显示、媒体与恢复

- 媒体应用进入后不自动播放，右侧 320 dp 抽屉每页 5 行是设计行为；点选列表项才会加载。
- 音乐支持 PCM WAV 和 MP3；视频支持连续 JPEG 的 MJPEG（固定 12 fps）和 H.264 的 MP4/M4V/MOV（按容器帧率），均无音轨播放；分辨率/格式不匹配时先转换素材。
- 相册设壁纸后若桌面未变化，检查 `/littlefs/system/super/wallpaper.txt` 路径对应图片是否存在，以及图片格式/内存是否足够。
- 修改 `littlefs/` 下任意资源后必须重新构建并烧录 `storage @ 0x1000000`；只烧 app 看不到资源变化。
- 无法启动/桌面损坏时，先确认是否误删 `/littlefs/apps` 或 `/littlefs/system`；重新烧录 `storage.bin` 可恢复。
- 需要完全还原原厂演示或分区表被其他固件替换时，只能把
  `firmware/ESP32-P4-WIFI6-Touch-LCD-7B_FactoryOnly_20261105.bin` 写回 `0x0`；
  恢复前确认 SHA-256 与 [BUILD_FLASH_RECOVERY_ZH.md](BUILD_FLASH_RECOVERY_ZH.md) 中记录一致。
  该镜像使用原厂旧分区布局；整片恢复后若回到本产品固件，需重新烧回产品分区表、应用和 `storage` 分区。

### 5.1 AudioPlayback 服务 URL 播放崩溃（已知问题）

**现象**：音频 HAL/GMF 已初始化后，通过 AudioPlayback 服务调用 `Play` / `PlayUrls` 播放 URL，
可能触发 `assert failed: spinlock_acquire ... (lock->count == 0)`，随后板子自动重启；串口栈落在
`AudioPlayback::play_playlist_url_at_index` → `AudioProcessorCore::play` → `esp_audio_simple_player`
→ `esp_gmf_oal_mutex_lock`。当前启动日志中若出现新的 `ESP-ROM` / reset 记录，应优先检查是否为此崩溃。

**现状**：本次选择性上游更新只在 `audio_playback.cpp` 增加了 `only_if_idle` 准入检查，没有改动 URL
播放/GMF 管线；崩溃位于未改动的播放路径，尚未修复。冷启动且音频 HAL 尚未初始化时调用可能返回
`ok=true` 但无声音，因此不能用“本次没崩溃”判断该路径正常。

**处理**：

- 暂时不要把 `AudioPlayback.Play` / `PlayUrls` URL 播放当作稳定能力，也不要在回归脚本中反复调用。
- 音乐等媒体应用的播放使用独立 CodecPlayer 路径；回归优先用媒体应用和 AI 语音验证声音。
- 若需要修复，应在受控环境单独复现并检查 `esp_audio_simple_player` / GMF mutex 的生命周期，
  不要把问题归因于 `only_if_idle`。
- 崩溃重启后若 Wi-Fi 卡在 `Acquiring`，按 2.4 节恢复 DHCP。

### 5.2 应用叠加与异常巨大的控件

**现象**：桌面或应用页面出现巨大的“设置”按钮或界面层叠；通过 USB 连续启动多个应用后更明显。

**原因/处理**：`SystemCore.StartApp` 不会自动停止当前应用，只把新应用切到前台；若测试脚本逐个
`StartApp` 而不 `StopApp`，多个应用会保持 `Running` 并叠加渲染，是出现层叠/异常布局的主要原因之一。

- 手工和自动化都遵循“一次只保留一个目标应用”：`StartApp` 后等待 `GetActiveApp` 指向目标，
  操作/测试完先 `StopApp(app_id)`，确认不再是 `Running` 后再启动下一个。
- 已叠加时，列出应用并停止除 Shell 外的多余 `Running` 应用，再重新打开目标应用确认；
  不要把多个应用同时留在前台作为正常验收状态。
- 若只保留单个应用后仍有巨大控件，再检查 LVGL 样式与资源版本，并按 6.1 节核对本地显示改动。
