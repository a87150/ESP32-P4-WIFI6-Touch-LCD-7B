# ESP32-P4-WIFI6-Touch-LCD-7B — Miku AI Voice Product Firmware

[简体中文](README.md) | English

Waveshare ESP32-P4 7-inch touch board firmware with an ESP-Brookesia desktop,
system monitor, media apps, and the **Miku AI Voice** assistant.

## Features

- Miku AI Voice: local “Hi Miku” wake word, continuous conversation, Chinese /
  Japanese / English turns, Miku TTS with English fallback, configurable
  follow-up wait, and a background-listening switch.
- System Monitor: CPU, memory, disk, network, disk I/O, and temperature from
  the PC relay, with 90% disk/temperature alarms.
- Media apps: music, video, gallery, and file manager.
- Wi-Fi provisioning, status bar, gestures, wallpaper, and the standard
  Brookesia keyboard.

## Hardware

- Waveshare ESP32-P4-WIFI6-Touch-LCD-7B (1024 × 600, GT911 touch)
- ESP32-C6 hosted Wi-Fi
- On-board audio, SD card, and camera
- ESP-IDF 6.1; ESP-Brookesia 0.8.x (product tree based on 0.8.3 with selected upstream 0.8.x updates synced)

## Layout

| Path | Purpose |
| --- | --- |
| `firmware/ESP32-P4-WIFI6-Touch-LCD-7B_FactoryOnly_20261105.bin` | Factory recovery image (full flash @ `0x0`) |
| `firmware/backups/` | Original partition-table backups |
| `firmware/brookesia_master/products/system_monitor/` | Product firmware source |
| `firmware/brookesia_master/products/system_monitor/tools/pc_monitor_agent.py` | PC relay for AI Voice and system monitoring |
| `docs/` | Technical documentation (system overview, voice stack, PC relay, media apps, build/flash/recovery, troubleshooting) |

## Documentation

See [docs/BROOKESIA_7B.md](docs/BROOKESIA_7B.md) for the system overview and the
[Chinese README](README.md) for the full documentation index (system architecture,
local `Hi Miku` wake with silent verification, PC relay API/model setup, media
formats, build/flash/recovery, and troubleshooting).

## Build and Flash

```bash
cd firmware/brookesia_master/products/system_monitor
idf.py build
```

Flash only the application and storage partitions:

```powershell
.\flash_app.ps1 -Port COM3
```

`flash_app.ps1` writes the application at `0x110000` and the littlefs storage
image at `0x1000000`. **Do not use `idf.py flash`**: the bootloader, partition
table, NVS, and factory assets must stay untouched.

See [firmware/README.md](firmware/README.md) for recovery, configuration, and
the C6 update policy.

## PC Relay

Run the relay on the PC that hosts the LLM, ASR, and TTS services:

```bash
python firmware/brookesia_master/products/system_monitor/tools/pc_monitor_agent.py
```

Configure the board’s AI settings with the PC’s LAN IP and port (default
`8787`). Model names, API keys, ASR, and TTS stay on the PC.

## Recovery

For a full-factory restore, write
`firmware/ESP32-P4-WIFI6-Touch-LCD-7B_FactoryOnly_20261105.bin` at `0x0` with esptool.
Use application/storage flashing for normal updates.

## Notes

- Production builds keep `CONFIG_SPIRAM_XIP_FROM_PSRAM` disabled.
- C6 OTA is gated by `CONFIG_C6_OTA_ON_BOOT` and remains disabled until the C6
  slave firmware update is validated over UART.
- The product tree is maintained in `firmware/brookesia_master`; upstream
  Waveshare content that is not used by the product has been removed.
- Selected upstream ESP-Brookesia 0.8.x updates are synced without merging the
  whole upstream tree; keep the MIPI 180° display rotation, custom agent headers,
  product components, and board/C6 compatibility fixes.
