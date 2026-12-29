# ESP-Brookesia 7B Desktop System (ESP32-P4-WIFI6-Touch-LCD-7B)

[简体中文](BROOKESIA_7B_ZH.md)

This document describes the product firmware for the **ESP32-P4-WIFI6-Touch-LCD-7B**
board: hardware baseline, product tree, applications, partition layout, bundled
assets, build constraints, and known limitations. The maintained product project
lives in `firmware/brookesia_master/products/system_monitor/` and is based on
ESP-Brookesia 0.8.x with unused upstream Waveshare content removed and selected
upstream GUI/LVGL and service updates synced.

## 1. Overview

| Item | Value |
| --- | --- |
| SoC | ESP32-P4NRW32, dual-core RISC-V; this board is chip rev < 3.0, up to 360 MHz |
| Memory / flash | 32 MB HEX PSRAM (200 MHz); 32 MB on-board NOR flash |
| Display | 7-inch 1024 × 600 MIPI-DSI |
| Touch | GT911 capacitive touch |
| Wireless | ESP32-C6 Wi-Fi 6 (2.4 GHz) + BLE 5 via ESP-Hosted SDIO |
| Audio / peripherals | On-board audio codec, microphone/speaker, SD card, camera interface, battery ADC |
| Software baseline | ESP-IDF **6.1**, ESP-Brookesia **0.8.x** (product tree based on 0.8.3 with selected upstream 0.8.x updates synced), BSP 3.0.0 |
| GUI | LVGL 9 + `esp_lvgl_adapter` |

The board boots into the Brookesia desktop (Super Shell). Applications can run in
the foreground or be paused in the background (shown in the status bar).

## 2. Layout

```text
.
├── README.md / README_EN.md
├── docs/                              Technical documentation (this folder)
└── firmware/
    ├── ESP32-P4-WIFI6-Touch-LCD-7B_FactoryOnly_20261105.bin
    ├── backups/                       Original / new partition-table backups
    ├── README.md / README_ZH.md
    └── brookesia_master/
        ├── app/                       Vendored settings/files apps
        ├── system/                    Super Shell
        ├── gui/                       LVGL backend
        ├── service/agent/             Agent framework + DeepSeek/local wake implementation
        ├── hal/                       Board HAL and 7B board definition
        └── products/system_monitor/   Product project (build entry point)
            ├── main/
            ├── components/
            ├── littlefs/
            ├── tools/
            ├── partitions.csv
            ├── flash_app.ps1
            └── sdkconfig.defaults*
```

> Keep the product project at `products/system_monitor/`: its
> `main/idf_component.yml` resolves vendored components with relative
> `override_path` entries. Do not move it under `examples/`.

## 3. Applications

| Package / component | Source | Purpose |
| --- | --- | --- |
| `brookesia.system.super.shell` | `system/brookesia_system_super` | Desktop, status bar, recents (CLEAR ALL), wallpaper, gestures, themes/languages |
| `brookesia.general.settings` | `app/brookesia_app_settings` | Wi-Fi scan/connect/IP/MAC/auto-reconnect, BLE scan, display, sound, timezone/SNTP, language, device info |
| `brookesia.general.files` | `app/brookesia_app_files` | File manager for internal/SD volumes: create, rename, delete, copy, move |
| `brookesia.waveshare.system_monitor` | `components/brookesia_app_system_monitor` | PC health dashboard: CPU/memory/disk/network/disk I/O, temperatures; 90% disk alarm, 90 °C `HIGH!` |
| `brookesia.waveshare.ai_voice` | `components/brookesia_app_ai_voice` | Local `Hi Miku` wake, continuous Chinese/Japanese/English dialogue, Miku TTS with SAPI fallback; never auto-starts |
| `brookesia.waveshare.music` | `components/brookesia_app_music` | WAV (PCM) / MP3 player: background playback, seek, volume, cover/waveform, audio metadata |
| `brookesia.waveshare.gallery` | `components/brookesia_app_gallery` | Image browser: format/depth/resolution/size, 4 s slideshow, set as wallpaper |
| `brookesia.waveshare.video` | `components/brookesia_app_video` | MJPEG / MP4 (H.264) player: MJPEG hardware JPEG decode at fixed 12 fps, MP4 at container frame rate, no audio, double-tap pause |

`bt_service` starts BLE advertising and scanning through the on-board C6.

## 4. Partition Layout

Custom 32 MB partition table (`products/system_monitor/partitions.csv`):

| Name | Type | Offset | Size | Purpose |
| --- | --- | --- | --- | --- |
| `nvsfactory` | data/nvs | `0x9000` | `0x32000` (200 KiB) | Per-device Wi-Fi/RF calibration, **never overwrite** |
| `nvs` | data/nvs | `0x3b000` | `0xd2000` (840 KiB) | User NVS |
| `otadata` | data/ota | `0x10d000` | `0x2000` (8 KiB) | Empty; bootloader falls back to `factory` |
| `phy_init` | data/phy | `0x10f000` | `0x1000` (4 KiB) | PHY initialization data |
| `factory` | app/factory | `0x110000` | `0xd00000` (13 MiB) | Application image (`build/system_monitor.bin`) |
| `model` | data/littlefs | `0xe10000` | `0xa0000` (640 KiB) | Reserved esp-sr model pack (unused by the custom KWS) |
| `storage` | data/0x82 | `0x1000000` | `0x1000000` (16 MiB) | littlefs: app packages, fonts, wallpapers, media (`build/storage.bin`) |

Differences from the stock table: `ota_0`, `ota_1` and `assets` were removed and
merged into `factory`; `storage` moved to the 16 MB boundary; all live-data
partitions kept their original offsets.

## 5. littlefs Assets

Everything under `products/system_monitor/littlefs/` is packed into `build/storage.bin`
and requires reflashing the `storage` partition after changes:

- `apps/<package id>/res/` — generated runtime app UI packages
- `system/super/shell/` — shell UI; wallpaper path in `system/super/wallpaper.txt`
- `system/fonts/` — `NotoSansSC-Regular.subset.ttf`, `Telex-Regular.ttf`
- `pictures/`, `sounds/`, `videos/` — sample gallery, WAV/MP3 music, and MJPEG/MP4 video content

Media apps also read `/sdcard`, `/sdcard/pictures`, `/sdcard/music`, `/sdcard/videos`.

## 6. Build and Flash Rules

```powershell
# Inside the ESP-IDF 6.1 environment:
cd firmware/brookesia_master/products/system_monitor
idf.py set-target esp32p4
idf.py gen-bmgr-config -b esp32_p4_wifi6_touch_lcd_7b
idf.py build
.\flash_app.ps1 -Port COMx
```

- `flash_app.ps1` writes **only** `system_monitor.bin @ 0x110000` and
  `storage.bin @ 0x1000000`. Never run `idf.py flash` for normal updates.
- Production builds keep `CONFIG_SPIRAM_XIP_FROM_PSRAM=n` and
  `CONFIG_C6_OTA_ON_BOOT=n`.
- P4 rev < 3.0 requires the `esp-sr` `less_v3` libraries; the build invokes
  `tools/patch_esp_sr_less_v3.py` automatically. A first configure after a fresh
  component download may stop in `esp-sr`; run configure again.
- Full-factory restore writes
  `firmware/ESP32-P4-WIFI6-Touch-LCD-7B_FactoryOnly_20261105.bin` at `0x0`
  (overwrites the partition table and NVS; use only for recovery).

See [BUILD_FLASH_RECOVERY_ZH.md](BUILD_FLASH_RECOVERY_ZH.md) for details,
[AI_VOICE_ZH.md](AI_VOICE_ZH.md) and [PC_AGENT_ZH.md](PC_AGENT_ZH.md) for the
voice stack, and [MEDIA_APPS_ZH.md](MEDIA_APPS_ZH.md) for media app behavior.

### 6.1 Selective upstream sync and local preservation

Selected upstream ESP-Brookesia updates are synced at these component versions:

| Component | Version after sync |
| --- | --- |
| `brookesia_gui_interface` | `0.8.8` |
| `brookesia_gui_lvgl` | `0.8.11` |
| `brookesia_service_helper` | `0.8.7` |
| `brookesia_service_manager` | `0.8.3` |
| `brookesia_service_audio` | `0.8.3` |
| `brookesia_service_storage` | `0.8.4` |
| `brookesia_lib_utils` | `0.8.5` |

The sync covers GUI/LVGL asset bundles, sparse parsing, memory/performance and
stability updates, generic security log redaction, Service Manager event/function
lifetime fixes, Storage helper/service API additions, and AudioPlayback
volume/mute persistence plus `only_if_idle` admission.

Keep these local changes during future upstream syncs; do not overwrite whole
directories from upstream:

- `gui/brookesia_gui_lvgl/src/port/esp/display_source.cpp`: the MIPI panel must
  use `ESP_LV_ADAPTER_ROTATE_180`; otherwise the display is upside down. An
  upstream update previously overwrote this line, so verify it after merging.
- `service/agent/brookesia_agent_deepseek`: keep the custom local `deepseek.hpp`,
  local `openai.hpp`, and existing wake/continuous-dialog implementation.
- Keep product code under `products/system_monitor/`; do not wholesale replace
  `system_super`, `app_settings`, `app_files`, product app components, `hal`
  (including 7B board definitions and C6 compatibility fixes), or `service_wifi`
  functional/recovery paths.
- AudioPlayback control state is persisted in Storage namespace `AudioPlayback`
  (`Volume` / `Mute`). For `Play`/`PlayUrls`, `Config.only_if_idle=true` requires
  `interrupt=false` and an idle service; busy calls return
  `Audio playback is busy`, and combining it with `interrupt=true` returns
  `Only-if-idle playback cannot interrupt`. That URL playback path has a known
  crash; see Section 7.

## 7. Known Limitations

- The factory C6 reports version `0.0.0`; the host avoids the incompatible
  `esp_wifi_sta_get_ap_info()` RPC until C6 is updated over UART, so Wi-Fi RSSI
  is not shown.
- C6 provides BLE only; there is no classic Bluetooth / A2DP audio.
- Video has no audio playback: MJPEG is fixed at 12 fps, while MP4 (H.264) follows the container frame rate.
- Gallery/music/video open on the main view without autoplay; the right-side
  320 dp drawer lists 5 rows per page and loads items only when selected.
- Without an SD card, `sdmmc_init_ocr ... 0x107` at boot is expected noise.
- Other Waveshare firmware images replace this product's partition table and
  assets; use the factory recovery image for a full restore.
- **Known AudioPlayback service URL playback crash**: after the audio HAL/GMF
  pipeline is initialized, calling `AudioPlayback.Play` / `PlayUrls` directly
  can assert with `spinlock_acquire` (`lock->count == 0`) and reboot the board.
  Media apps use their own CodecPlayer path and are not affected by this service
  path; see Section 5.1 of `TROUBLESHOOTING_ZH.md` for recovery and workarounds.
- **Wi-Fi may remain in DHCP acquisition after reconnect**: `Wifi` can report
  `Connected` while Device still reports `Connecting` / `Acquiring` with no IP.
  Recover with `Wifi TriggerGeneralAction` `Stop → Start → Connect`; see Section
  2.4 of `TROUBLESHOOTING_ZH.md`.
