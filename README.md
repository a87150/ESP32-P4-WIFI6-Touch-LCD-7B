# ESP32-P4-WIFI6-Touch-LCD-7B — Miku AI 语音产品固件

简体中文 | [English](README_EN.md)

基于微雪 ESP32-P4 7 英寸触摸屏开发板的固件，集成 ESP-Brookesia 桌面、系统监视器、媒体应用，以及 **Miku AI 语音助手**。

## 功能

- Miku AI 语音：本地“Hi Miku”唤醒词、连续对话、中文 / 日文 / 英文对话、Miku TTS（英文回退到 SAPI）、可配置的追问等待时间，以及后台监听开关。
- 系统监视器：通过 PC 中继查看 CPU、内存、网络、温度和进程概览。
- 媒体应用：音乐、视频、相册、录音机和文件管理器。
- Wi-Fi 配网、状态栏、手势、壁纸，以及标准 Brookesia 键盘。

## 硬件

- 微雪 ESP32-P4-WIFI6-Touch-LCD-7B（1024 × 600，GT911 触摸）
- ESP32-C6 提供 Wi-Fi 连接
- 板载音频、SD 卡和摄像头

## 目录结构

| 路径 | 用途 |
| --- | --- |
| `firmware/ESP32-P4-WIFI6-Touch-LCD-7B_FactoryOnly_20261105.bin` | 出厂恢复镜像（整片烧录 @ `0x0`） |
| `firmware/backups/` | 原始分区表备份 |
| `firmware/brookesia_master/products/system_monitor/` | 产品固件源码 |
| `firmware/brookesia_master/products/system_monitor/tools/pc_monitor_agent.py` | AI 语音与系统监控的 PC 中继服务 |
| `docs/` | 技术文档（系统总览、AI 语音、PC 中继、媒体应用、编译烧录与排障） |

## 技术文档

详细技术文档见 [docs/README.md](docs/README.md)：系统架构、`Hi Miku` 本地唤醒与静默校验、
PC 中继 API/模型配置、媒体应用格式、编译烧录恢复及常见故障排查。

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

恢复、配置和 C6 更新策略见 [firmware/README.md](firmware/README.md)。

## PC 中继

在运行大模型、ASR 和 TTS 服务的 PC 上启动中继：

```bash
python firmware/brookesia_master/products/system_monitor/tools/pc_monitor_agent.py
```

在开发板的 AI 设置里填写 PC 的局域网 IP 和端口（默认 `8787`）。模型名称、API Key、ASR 和 TTS 都保留在 PC 端。

## 恢复

如需整机恢复，使用 esptool 把 `firmware/ESP32-P4-WIFI6-Touch-LCD-7B_FactoryOnly_20261105.bin` 写到 `0x0`。日常更新请只烧录应用和存储分区。

## 备注

- 生产构建保持 `CONFIG_SPIRAM_XIP_FROM_PSRAM` 关闭。
- C6 OTA 由 `CONFIG_C6_OTA_ON_BOOT` 控制；在通过 UART 验证 C6 从机固件更新前保持关闭。
- 产品代码树维护在 `firmware/brookesia_master`，产品未使用的上游 Waveshare 内容已移除。
