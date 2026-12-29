# Firmware

[简体中文](README_ZH.md)

This directory contains the factory recovery image and the product firmware
source for ESP32-P4-WIFI6-Touch-LCD-7B.

## Layout

| Path | Purpose |
| --- | --- |
| `ESP32-P4-WIFI6-Touch-LCD-7B_FactoryOnly_20261105.bin` | Factory recovery image (full flash @ `0x0`) |
| `backups/` | Original and current product partition-table backups |
| `brookesia_master/products/system_monitor/` | Product firmware (ESP-Brookesia System Monitor + AI Voice) |

## Recovery Image Integrity

The factory-only binary is an immutable delivery artifact with SHA-256:

```text
8eb423480642feef658d80ac9e796e66f212cbd94f0e9e38b8a3ac2862af3e7e
```

Use the recovery image only for a full-factory restore at `0x0`. It is not
rebuilt or repackaged by the product build. Its partition table uses the
legacy factory layout (`storage @0x1af0000`), so after restoring it, flash the
product partition table, app and storage again before running this firmware.

## Product Firmware

`brookesia_master/products/system_monitor/` is the maintained product tree. It
is based on ESP-Brookesia 0.8.3 and is adapted for:

- `waveshare/esp32_p4_wifi6_touch_lcd_7b` BSP 3.0.0
- 1024 x 600 display resolution
- GT911 touch
- ESP32-C6 hosted Wi-Fi
- Board audio, SD card, camera, and the LVGL/Brookesia app flow
- The Miku AI Voice app and the PC relay (`tools/pc_monitor_agent.py`)

Build:

```bash
cd firmware/brookesia_master/products/system_monitor
idf.py build
```

Flash only the application and storage partitions:

```powershell
.\flash_app.ps1 -Port COM3
```

`flash_app.ps1` writes the application at `0x110000` and the littlefs storage
image at `0x1000000`. Do **not** use `idf.py flash`; the bootloader, partition
table, NVS, and factory assets are intentionally left untouched.

`CONFIG_SPIRAM_XIP_FROM_PSRAM` must remain disabled in the production
configuration. Keep the C6 OTA path gated by `CONFIG_C6_OTA_ON_BOOT`; production
builds leave it disabled until the C6 slave firmware update is validated over
UART.
