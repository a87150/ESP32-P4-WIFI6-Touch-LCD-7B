# ESP32-P4-WIFI6-Touch-LCD-7B — Miku AI 语音产品固件

简体中文 | [English](README_EN.md)

基于微雪 ESP32-P4 7 英寸触摸屏开发板的固件，集成 ESP-Brookesia 桌面、系统监视器、媒体应用，以及 **Miku AI 语音助手**。

## 功能

- Miku AI 语音：本地“Hi Miku”唤醒词、连续对话、中文 / 日文 / 英文对话、Miku TTS（英文回退到 SAPI）、可配置的追问等待时间，以及后台监听开关。
- 系统监视器：通过 PC 中继查看 CPU、内存、磁盘、网络速率、磁盘 I/O 和温度，并提供 90% 磁盘/温度告警。
- 媒体应用：音乐、视频、相册和文件管理器。
- Wi-Fi 配网、状态栏、手势、壁纸，以及标准 Brookesia 键盘。

## 硬件与软件基线

| 项目 | 值 |
| --- | --- |
| 主芯片 | ESP32-P4（本板芯片 rev < 3.0，最高 360 MHz） |
| 无线协处理器 | ESP32-C6，经 ESP-Hosted SDIO 提供 2.4 GHz Wi-Fi 6 / BLE 5 |
| 屏幕 / 触摸 | 7 英寸 1024 × 600 MIPI-DSI；GT911 电容触摸 |
| 内存 / Flash | 32 MB HEX PSRAM（200 MHz）；32 MB NOR Flash |
| 外设 | 板载音频、SD 卡、摄像头、电池 ADC |
| 软件基线 | ESP-IDF **6.1**；ESP-Brookesia **0.8.x**（产品树基于 0.8.3，已选择性同步上游 0.8.x 更新）；BSP 3.0.0 |
| GUI | LVGL 9 + `esp_lvgl_adapter` |

## 目录结构

| 路径 | 用途 |
| --- | --- |
| `firmware/ESP32-P4-WIFI6-Touch-LCD-7B_FactoryOnly_20261105.bin` | 16 MB 出厂恢复镜像（整片烧录 @ `0x0`） |
| `firmware/backups/` | 原始/新分区表备份（`0x8000`） |
| `firmware/brookesia_master/` | 裁剪后的 ESP-Brookesia 源码树 |
| `firmware/brookesia_master/products/system_monitor/` | 产品固件工程（`main/`、`components/`、`littlefs/`、`tools/`） |
| `firmware/brookesia_master/service/agent/brookesia_agent_deepseek/` | 板端 DeepSeek/本地唤醒 Agent 与 `miku_kws*` 实现 |
| `firmware/brookesia_master/products/system_monitor/tools/pc_monitor_agent.py` | PC 中继：监控、ASR、DeepSeek 代理、TTS、天气 |
| `.../products/system_monitor/tools/miku_pronunciation.py` | Miku TTS 中文多音字/同音字修正表 |
| `.../products/system_monitor/tools/train_miku_kws.py` | 本地唤醒 CNN 训练与 C++ 权重导出脚本 |
| `docs/` | 技术文档目录 |

## 技术文档

| 文档 | 内容 |
| --- | --- |
| [docs/BROOKESIA_7B_ZH.md](docs/BROOKESIA_7B_ZH.md) | 系统总览：硬件、软件基线、目录结构、应用、桌面交互、分区与素材、已知限制 |
| [docs/BROOKESIA_7B.md](docs/BROOKESIA_7B.md) | 系统总览（English） |
| [docs/AI_VOICE_ZH.md](docs/AI_VOICE_ZH.md) | 本地 `Hi Miku` 唤醒、静默校验、连续对话、ASR/对话/TTS 链路、发音修正、省略号处理与维护要点 |
| [docs/PC_AGENT_ZH.md](docs/PC_AGENT_ZH.md) | PC 中继服务：HTTP API、鉴权、启动参数、模型文件位置、监控/天气数据与安全注意事项 |
| [docs/MEDIA_APPS_ZH.md](docs/MEDIA_APPS_ZH.md) | 桌面 Shell、设置、文件管理器、系统监视器、音乐/相册/视频应用的格式与操作行为 |
| [docs/BUILD_FLASH_RECOVERY_ZH.md](docs/BUILD_FLASH_RECOVERY_ZH.md) | ESP-IDF 6.1 编译配置、`flash_app.ps1` 分区烧录、出厂恢复与 C6 更新策略 |
| [docs/TROUBLESHOOTING_ZH.md](docs/TROUBLESHOOTING_ZH.md) | 串口/烧录、Wi-Fi/C6、语音识别/TTS、内存/性能与常见故障排查 |

更细的产品运行说明和调参记法见
[products/system_monitor/README.md](firmware/brookesia_master/products/system_monitor/README.md)。

## 产品约束

1. **只烧应用和存储分区**：日常更新仅用 `flash_app.ps1` 写 `factory @ 0x110000` 与
   `storage @ 0x1000000`；不要使用 `idf.py flash`。
2. **保留出厂校准与分区表**：`nvsfactory`、`nvs`、bootloader、`otadata`、
   `phy_init` 不要随日常更新重写；只有修改 `partitions.csv` 时才在备份后单独更新
   `0x8000` 分区表。
3. **生产配置保持 `CONFIG_SPIRAM_XIP_FROM_PSRAM=n`**：应用代码从 Flash XIP，
   避免该板在 LittleFS 写入期间从 PSRAM 执行导致崩溃。
4. **C6 OTA 保持关闭**：`CONFIG_C6_OTA_ON_BOOT` 默认 `n`，在通过 UART 验证 C6
   从机固件更新前不要启用。
5. **产品代码不放在 `examples/`**：产品工程固定维护在
   `firmware/brookesia_master/products/system_monitor/`，组件 `override_path`
   依赖该目录层级。
6. **私有模型与密钥不入库**：DeepSeek Key（`deepseek_key.txt` / 环境变量）以及
   Miku 微调权重、参考音频等本地资产不提交到仓库。
7. **唤醒保持静默校验**：本地 KWS 候选必须经 PC ASR 验证为 `Hi Miku` 后才允许
   出声、显示状态或打开命令录音；未验证的背景声音应静默丢弃。
8. **选择性同步上游**：不要整体合并上游或覆盖产品树；保留 MIPI 显示旋转 180、
   定制 Agent 头文件/产品组件及 C6 兼容处理。详见
   [docs/BROOKESIA_7B_ZH.md](docs/BROOKESIA_7B_ZH.md)。

## 编译和烧录

```bash
cd firmware/brookesia_master/products/system_monitor
idf.py build
```

只烧录应用和存储分区：

```powershell
.\flash_app.ps1 -Port COM3
```

`flash_app.ps1` 会把应用写到 `0x110000`，把 littlefs 存储镜像写到 `0x1000000`。**不要使用 `idf.py flash`**：bootloader、分区表、NVS 和出厂资源必须保持不动。

恢复、配置和 C6 更新策略见 [firmware/README.md](firmware/README.md) 与
[docs/BUILD_FLASH_RECOVERY_ZH.md](docs/BUILD_FLASH_RECOVERY_ZH.md)。

## PC 中继

在运行大模型、ASR 和 TTS 服务的 PC 上启动中继：

```bash
python firmware/brookesia_master/products/system_monitor/tools/pc_monitor_agent.py
```

在开发板的 AI 设置里填写 PC 的局域网 IP 和端口（默认 `8787`）。模型名称、API Key、ASR 和 TTS 都保留在 PC 端。

## 恢复

如需整机恢复，使用 esptool 把 `firmware/ESP32-P4-WIFI6-Touch-LCD-7B_FactoryOnly_20261105.bin` 写到 `0x0`。日常更新请只烧录应用和存储分区。
