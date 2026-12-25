# ESP32-P4-WIFI6-Touch-LCD-7B 技术文档

本目录集中维护该产品固件的技术说明。产品源码位于
`firmware/brookesia_master/products/system_monitor/`，不是上游的 `examples/` 示例目录。

## 文档导航

| 文档 | 内容 |
| --- | --- |
| [BROOKESIA_7B_ZH.md](BROOKESIA_7B_ZH.md) | 系统总览：硬件、软件基线、目录结构、应用、桌面交互、分区与素材、已知限制 |
| [BROOKESIA_7B.md](BROOKESIA_7B.md) | 系统总览（English） |
| [AI_VOICE_ZH.md](AI_VOICE_ZH.md) | 本地 `Hi Miku` 唤醒、静默校验、连续对话、ASR/对话/TTS 链路、发音修正、省略号处理与维护要点 |
| [PC_AGENT_ZH.md](PC_AGENT_ZH.md) | PC 中继服务：HTTP API、鉴权、启动参数、模型文件位置、监控/天气数据与安全注意事项 |
| [MEDIA_APPS_ZH.md](MEDIA_APPS_ZH.md) | 桌面 Shell、设置、文件管理器、系统监视器、音乐/相册/视频应用的格式与操作行为 |
| [BUILD_FLASH_RECOVERY_ZH.md](BUILD_FLASH_RECOVERY_ZH.md) | ESP-IDF 6.1 编译配置、`flash_app.ps1` 分区烧录、出厂恢复与 C6 更新策略 |
| [TROUBLESHOOTING_ZH.md](TROUBLESHOOTING_ZH.md) | 串口/烧录、Wi-Fi/C6、语音识别/TTS、内存/性能与常见故障排查 |

更细的产品运行说明和调参记法仍保留在
[products/system_monitor/README.md](../firmware/brookesia_master/products/system_monitor/README.md)。

## 版本与硬件基线

| 项目 | 值 |
| --- | --- |
| 主芯片 | ESP32-P4（本板芯片 rev < 3.0，最高 360 MHz） |
| 无线协处理器 | ESP32-C6，经 ESP-Hosted SDIO 提供 2.4 GHz Wi-Fi 6 / BLE 5 |
| 屏幕 | 7 英寸 1024 × 600 MIPI-DSI；GT911 电容触摸 |
| 内存 / Flash | 32 MB HEX PSRAM（200 MHz）；32 MB NOR Flash |
| 软件基线 | ESP-IDF **6.1**；ESP-Brookesia **0.8.x**（产品树基于 0.8.3）；BSP 3.0.0 |
| GUI | LVGL 9 + `esp_lvgl_adapter` |

## 产品目录速查

| 路径 | 用途 |
| --- | --- |
| `firmware/ESP32-P4-WIFI6-Touch-LCD-7B_FactoryOnly_20261105.bin` | 16 MB 出厂恢复镜像，整片烧录 @ `0x0` |
| `firmware/backups/` | 原始/新分区表备份（`0x8000`） |
| `firmware/brookesia_master/` | 裁剪后的 ESP-Brookesia 源码树 |
| `firmware/brookesia_master/products/system_monitor/` | 产品固件工程（`main/`、`components/`、`littlefs/`、`tools/`） |
| `firmware/brookesia_master/service/agent/brookesia_agent_deepseek/` | 板端 DeepSeek/本地唤醒 Agent 与 `miku_kws*` 实现 |
| `.../products/system_monitor/tools/pc_monitor_agent.py` | PC 中继：监控、ASR、DeepSeek 代理、TTS、天气 |
| `.../products/system_monitor/tools/miku_pronunciation.py` | Miku TTS 中文多音字/同音字修正表 |
| `.../products/system_monitor/tools/train_miku_kws.py` | 本地唤醒 CNN 训练与 C++ 权重导出脚本 |

## 必须遵守的产品约束

1. **只烧应用和存储分区**：日常更新仅用 `flash_app.ps1` 写
   `factory @ 0x110000` 与 `storage @ 0x1000000`；不要使用 `idf.py flash`。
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
