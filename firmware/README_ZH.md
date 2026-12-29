# 固件

[English](README.md)

本目录包含 ESP32-P4-WIFI6-Touch-LCD-7B 的出厂还原镜像与产品固件源码。

## 目录内容

| 路径 | 用途 |
| --- | --- |
| `ESP32-P4-WIFI6-Touch-LCD-7B_FactoryOnly_20261105.bin` | 出厂还原镜像（整片烧录 @ `0x0`） |
| `backups/` | 原厂与当前产品分区表备份 |
| `brookesia_master/products/system_monitor/` | 产品固件（ESP-Brookesia System Monitor + AI Voice） |

## 还原镜像完整性

出厂专用二进制是不可变的交付制品，其 SHA-256 为：

```text
8eb423480642feef658d80ac9e796e66f212cbd94f0e9e38b8a3ac2862af3e7e
```

该镜像仅用于 `0x0` 整片恢复；产品构建不会重建或重新打包它。镜像内仍是原厂分区布局
（`storage @0x1af0000`），整片恢复后如需回到本产品固件，必须重新烧回产品分区表、应用和
存储分区。

## 产品固件

`brookesia_master/products/system_monitor/` 是当前维护的产品工程，基于
ESP-Brookesia 0.8.3，适配：

- `waveshare/esp32_p4_wifi6_touch_lcd_7b` BSP 3.0.0
- 1024 x 600 显示分辨率
- GT911 触摸
- ESP32-C6 Hosted Wi-Fi
- 板载音频、SD 卡、摄像头以及 LVGL/Brookesia 应用流程
- Miku AI Voice 应用与电脑端中继（`tools/pc_monitor_agent.py`）

构建：

```bash
cd firmware/brookesia_master/products/system_monitor
idf.py build
```

只烧录应用和存储分区：

```powershell
.\flash_app.ps1 -Port COM3
```

`flash_app.ps1` 只写 `0x110000` 的应用和 `0x1000000` 的 littlefs 存储镜像。
不要使用 `idf.py flash`；bootloader、分区表、NVS 和出厂资源保持不变。

生产配置必须保持 `CONFIG_SPIRAM_XIP_FROM_PSRAM` 关闭。C6 OTA 继续由
`CONFIG_C6_OTA_ON_BOOT` 控制；在通过 UART 验证 C6 slave 固件更新前，生产构建
保持关闭。
