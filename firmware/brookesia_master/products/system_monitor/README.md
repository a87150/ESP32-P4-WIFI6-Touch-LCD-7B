# system_monitor — ESP-Brookesia 0.8 desktop system for the 7B board

ESP-Brookesia **0.8** launcher system for `ESP32-P4-WIFI6-Touch-LCD-7B`
(1024 × 600 MIPI-DSI, GT911 touch, ESP32-C6 Wi-Fi 6 / BLE over ESP-Hosted SDIO).

Full description (features, partition layout, media formats, known limitations):
[`docs/BROOKESIA_7B_ZH.md`](../../../../docs/BROOKESIA_7B_ZH.md) ·
[`docs/BROOKESIA_7B.md`](../../../../docs/BROOKESIA_7B.md)

## Apps

| Package id | Source | Notes |
| --- | --- | --- |
| `brookesia.system.super.shell` | vendored `system/brookesia_system_super` | Desktop, status bar, recents (CLEAR ALL), wallpaper, gestures |
| `brookesia.general.settings` | vendored `app/brookesia_app_settings` | Wi-Fi (IP/MAC, auto-reconnect), Bluetooth (BLE scan), display, sound, time zone, language |
| `brookesia.waveshare.system_monitor` | `components/brookesia_app_system_monitor` | Disk aggregate + 90 % alarm, CPU/GPU temperature in the ring centres, DISK I/O, `TEMP_ALARM_C = 90.0` → `HIGH!` |
| `brookesia.waveshare.ai_voice` | `components/brookesia_app_ai_voice` | Local `Hi Miku` wake, continuous Chinese / Japanese conversation, PC-side ASR / chat / Miku TTS; never starts automatically |
| `brookesia.waveshare.music` | `components/brookesia_app_music` | Opens on the player (no autoplay); a 320 dp drawer lists 5 tracks per page, WAV (PCM) and MP3, background playback, 300 dp cover + flowing waveform line, centred play / pause with volume−/+ buttons + sample rate / bit depth / bitrate / size |
| `brookesia.waveshare.gallery` | `components/brookesia_app_gallery` | Opens on the first picture (no autoplay); a 320 dp drawer lists 5 rows per page (name, resolution, size); slideshow (4 s), format / depth, set wallpaper |
| `brookesia.waveshare.video` | `components/brookesia_app_video` | Opens on the player (no autoplay); a 320 dp drawer lists 5 movies per page; MJPEG (concatenated JPEG, hardware decode, fixed 12 fps) and MP4 (H.264, container frame rate), no audio, double-tap pause, centred play / pause with volume−/+ buttons |

## Board support

The 7B board package lives in the vendored HAL tree:
`hal/brookesia_hal_boards/boards/waveshare/esp32_p4_wifi6_touch_lcd_7b/`
(copy of the Espressif P4X function-EV board with backlight on GPIO 32, camera
removed, 32 MB flash + custom partition table, 200 MHz HEX PSRAM, ESP-Hosted
SDIO C6: RST 54, CLK 18, CMD 19, D0-D3 14-17, 40 MHz 4-bit).

## Build (ESP-IDF 6.1 — required by Brookesia 0.8, `lib_utils` pins `>=6.0,<=6.2`)

```powershell
# from the ESP-IDF environment
cd firmware/brookesia_master/products/system_monitor
idf.py set-target esp32p4                       # first time only
idf.py gen-bmgr-config -b esp32_p4_wifi6_touch_lcd_7b   # first time only
idf.py build
```

Run `idf.py reconfigure` after adding a component under `components/`,
otherwise IDF does not pick it up.

## Selective upstream sync

Selected ESP-Brookesia 0.8.x updates are synced into GUI/LVGL, service
helper/manager, audio/storage services, and lib_utils. Keep the local MIPI 180°
rotation in `gui/brookesia_gui_lvgl/src/port/esp/display_source.cpp`, custom
`agent_deepseek` headers, product components under `products/system_monitor`,
and board/C6 compatibility paths; do not overwrite whole directories from
upstream. See `docs/BROOKESIA_7B.md` sections 6.1 and 7 for synced component
versions and known limitations, and `docs/TROUBLESHOOTING_ZH.md` for the
AudioPlayback URL crash and Wi-Fi DHCP recovery procedure.

## Flash

Only the `factory` app and the `storage` (littlefs) data partition are written;
bootloader, partition table, NVS and the factory assets are never touched.

```powershell
.\flash_app.ps1 -Port COMx
# equals: write-flash 0x110000 build\system_monitor.bin 0x1000000 build\storage.bin
```

| Partition | Offset | Size |
| --- | --- | --- |
| `factory` (app) | `0x110000` | 13 MiB (`0xD00000`) |
| `storage` (littlefs) | `0x1000000` | 16 MB |

The partition table at `0x8000` only needs flashing when `partitions.csv`
changes (backups in `firmware/backups/`). Factory restore: flash
`firmware/ESP32-P4-WIFI6-Touch-LCD-7B_FactoryOnly_20261105.bin` at `0x0`.

## C6 coprocessor update (Wi-Fi / BLE)

The factory C6 reports version `0.0.0`; the host logs
`Version mismatch: Host [2.12.0] > Co-proc [0.0.0]`. This is **not** harmless.
`esp_wifi_sta_get_ap_info()` uses an RPC response layout that the old C6 does
not populate, so the host can dereference a bogus pointer immediately after
Wi-Fi link-up and panic/reboot the P4. The Wi-Fi HAL therefore no longer polls
that RPC; link/IP state comes from local events, and the status bar shows the
full Wi-Fi glyph because RSSI is unknown. Update the C6 to restore RSSI. The
factory C6 does **not** implement the 2.12.x SDIO OTA RPC, so it cannot be
updated over ESP-Hosted. Update it over the H4 UART header instead:

- H4 is `SH1.0 4P`: pin 1 `C6_IO9`, pin 2 `GND`, pin 3 `C6_U0RXD`,
  pin 4 `C6_U0TXD`.
- Use a **3.3 V** USB-TTL adapter. Connect adapter `TXD` → pin 3,
  adapter `RXD` → pin 4, adapter `GND` → pin 2. Never connect the adapter's
  power pin.
- Hold `C6_IO9` (pin 1) to `GND` only while flashing the C6. Put the P4 in
  download mode (hold `BOOT`, plug power / reset, then release) so it does not
  boot the UI.
- Flash the C6 with the UART script from the C6 update bundle; do not run
  `idf.py flash` on the whole chip.

## Assets

Everything under `littlefs/` is packed into `build/storage.bin`, so reflash
`storage` after changing it.

| Path | Content |
| --- | --- |
| `apps/<package id>/res/` | Runtime app packages, generated at build time |
| `system/super/shell/` | Shell UI package, wallpaper path in `system/super/wallpaper.txt` |
| `system/fonts/` | `NotoSansSC-Regular.subset.ttf` (static Regular subset covering GB2312, common traditional Chinese, JIS X 0208 and kana), `Telex-Regular.ttf` |
| `pictures/` | Sample pictures for the Gallery app |
| `sounds/` | Sample WAV/MP3 files for the Music app |
| `videos/` | Sample MJPEG/MP4 movies (including a `976 × 432` sample) |

Media can also be read from an SD card (`/sdcard`, `/sdcard/pictures`,
`/sdcard/music`, `/sdcard/videos`). Videos may be either plain concatenated
JPEG frames (`.mjpeg` / `.mjpg` / `.mjp`) or H.264 video in an MP4/M4V/MOV
container; audio tracks are ignored. The repository does not include a media
conversion script, so prepare files with external tools before copying them to
the SD card or rebuilding `storage.bin`.

## PC stats for the System Monitor and AI Voice apps

`tools/pc_monitor_agent.py` serves both apps over HTTP. Enter the PC IP and
port (default `8787`) in either app's settings; the address is shared. The
System Monitor polls `/monitor` for CPU / memory / disk / GPU / network data.
GPU values need an NVIDIA card (`nvidia-smi`).

The AI Voice app is a thin shell: the board only owns the UI, microphone,
speaker and HTTP client. ASR, DeepSeek chat and speech synthesis all happen on
the PC agent. The microphone is used locally by a small log-mel CNN keyword
spotter trained for `Hi Miku`; it runs on the AFE's direct 16 kHz stream and
replaces WakeNet. No PCM is recorded or uploaded until that local wake word is
detected. The session stays open after the reply, so follow-up questions work
without repeating the wake word; say `再见` / `さようなら` / `goodbye`
(or another explicit exit phrase) to end it. If only the wake word was heard, a
command window is opened; its length is the follow-up wait configured in the
AI app's Settings (default 6 s, adjustable 3–30 s), and silence ends it quietly.
Audio is uploaded only for an active turn. Chinese and Japanese are detected
automatically: Whisper transcribes the utterance and DeepSeek replies in the
same language. Miku TTS speaks both Chinese and Japanese so the voice stays
consistent; the Japanese SAPI voice is only a failure fallback, and English
uses the English SAPI voice. The PC agent uses local models by default:

- **ASR**: `faster-whisper large-v3` on CUDA. The model lives at
  `%LOCALAPPDATA%\esp32-p4-ai\faster-whisper-large-v3`; override it with
  `--asr-model` or `ASR_MODEL`. Silent wake verification uses a separate fast
  English-only `small.en` model (~0.2–0.5 s instead of ~0.8–1.0 s for
  large-v3); it is resolved automatically from the Hugging Face cache or
  `--wake-asr-model` / `WAKE_ASR_MODEL` (`same` reuses the main model). Command
  transcription still uses the main model. `--asr-language auto` is the
  default, so each utterance is detected as Chinese or Japanese; use `zh`/`ja`
  only to force one language. Use `--asr deepseek` only if you want the old
  cloud fallback.
  Short Japanese commands are sometimes auto-detected as Chinese (for example,
  “今、何時？” can come back as “現在幾點？”), which used to make the reply
  Chinese. When the Chinese decision is below 0.80 confidence, or the English
  decision is below 0.55, the PC agent re-decodes the same audio as Japanese and
  prefers the result when it contains kana and a comparable confidence score.
  If a language is still misdetected, restart the agent with `--asr-language ja`
  (or `zh`) to force it. Changing this PC-side logic only needs an agent restart,
  not a board flash.
  Quiet board audio is peak-normalized down to peak 0.008 with up to 80× gain,
  and a Chinese segment with a low average logprob is kept down to −1.35 instead
  of being dropped. Chinese text that already contains unmistakable Mandarin
  function words skips the Japanese retry, and a kanji-only Japanese retry also
  has to pass an absolute confidence threshold. This prevents a correct, quiet
  Chinese question from becoming an empty transcript and then being overwritten
  by a garbage Japanese decode. Low-confidence bare Japanese greetings/outros
  (“こんにちは。” at score −0.66 or “ご視聴ありがとうございました”) are rejected
  as Whisper noise hallucinations instead of producing a spoken reply. Chinese
  transcripts are converted Traditional→Simplified with OpenCC before the
  local command matcher; Japanese is never converted. Set
  `ESP32_ASR_DEBUG_DIR` to keep the latest raw board clips locally for VAD/echo
  diagnostics; it is off by default and never uploads anything.
- **PC-agent access**: every `POST /v1/*` request must carry
  `Authorization: Bearer local` (the board sends this automatically). Keep
  `--relay-token`/`PC_AGENT_TOKEN` at `local` unless you also change
  `RELAY_API_KEY` in `ai_voice_app.cpp`; an empty token disables the check. For
  a fixed board address, add `--allow-client 192.168.5.2` (repeatable). `GET
  /monitor` and the status page stay open so the System Monitor can poll
  without credentials.
- **TTS**: open-source `GSV-TTS-Lite` with a local Miku fine-tune and a Chinese
  reference clip. The files live at
  `%LOCALAPPDATA%\esp32-p4-ai\miku\` (`miku-e10.ckpt`,
  `miku_e10_s260.pth`, `miku_ref_cn.wav`) and the GSV base models at
  `%LOCALAPPDATA%\esp32-p4-ai\gsv\`. Replies are converted to 16 kHz mono WAV
  for the board.
- **Polyphones**: before Miku synthesis the agent installs a curated pypinyin
  phrase table from `tools/miku_pronunciation.py` (for example
  `新曲 / 主题曲 / 曲风 -> qǔ`, `重来 -> chóng`, `踏实 -> tā shi`,
  `说客 -> shuì kè`). Words jieba splits into separate tokens, and `曲 = qǔ`
  compounds such as `曲作者`, get a TTS-only homophone rewrite; the board and
  logs keep the original characters. Add new cases to the tables in that file.
- **Ellipses**: GSV-TTS-Lite maps `…` to a pause phone that makes the Miku
  fine-tune sound garbled or stretched. On the private TTS copy only, `……`,
  `...` and `。。。` are rewritten to an ordinary comma (or a final period);
  the reply shown on the board and in the logs stays unchanged.
- If the Miku model is missing, still warming up, or produces an implausibly
  short clip, the agent automatically falls back to Windows SAPI
  (`Microsoft Huihui Desktop` by default). `--tts auto` prefers Miku,
  `--tts miku` requires it, and `--tts sapi` forces SAPI. The SAPI voice is
  selected with `--tts-voice`.
- **TTS loudness**: the Miku WAV can peak at only about 49 % of full scale, so
  the board normalizes each reply's 16 kHz PCM to about 98 % before playback
  (bounded to avoid amplifying silence; no extra gain when the clip is already
  loud). This is separate from the codec volume: setting the volume to 100
  cannot recover headroom that is missing from the WAV itself.
- **Switching apps**: when the AI Voice app opens another app, it first pauses
  itself. The paused app appears in the Shell's top status bar; tap its icon to
  resume it. Background listening is **off by default** (NVS key `bg_listen2`;
  the old `bg_listen` value is intentionally ignored so existing boards migrate
  to the safe default). With it off, pausing also sleeps the conversation and
  the local KWS stops. Turn it on in Settings to keep “Hi Miku” working from
  another app.

The Miku engine and base models are open source, but the fine-tuned voice
weights and reference clip are local voice-model assets and are **not**
committed to this repository. Use them only in accordance with the rights of
the voice/character owners. Swapping voices or ASR models does not require
reflashing the board. The assistant can answer local time (`get_time`) and weather
(`/v1/weather` on the PC). Weather defaults to Beijing; say a city such as
“上海天气” to use another city, or start the agent with `WEATHER_LOCATION=城市`.
The wake-word model is generated by
`tools/train_miku_kws.py` and compiled into the DeepSeek agent component, so it
does not use the `model` partition or WakeNet. To retrain it, run the script and
rebuild the firmware; see the script header for the expected SAPI voices and
local Miku TTS endpoint.

### AI Voice maintenance notes

- The local KWS is the wake gate. A full `Hi Miku` phrase is accepted directly;
  a short turn without the phrase needs sufficient KWS confidence and plausible
  speech length, which rejects most background-media false wakes. The normal
  wake threshold is `0.45`; single-window paths also require speech-length
  checks (`>= 0.85` strong or `>= 0.48` medium with `>= 12` frames and RMS
  `>= 70`), and KWS input is suppressed for 1 s after a turn/TTS tail to avoid
  echo re-wakes. The 1 s log-mel CNN uses a 150 ms cadence (back-to-back if an
  inference overruns it), fused convolution/ReLU/pooling and an internal-RAM
  workspace; measured candidate delay (`kws_age`) dropped from ~0.71 s to
  ~0.36 s. Every local candidate is still verified silently by the PC ASR
  (`small.en`) before any cue, status text or recording command turn starts;
  unrelated sounds therefore stay silent. Wake-only turns acknowledge with the
  local Miku cue only after that verification and a short command-start grace
  (`320 ms`); the cue is followed by the `560 ms` settle before the follow-up
  microphone window opens.
- Capture VAD uses a `72 / 55` RMS onset/hysteresis pair: once speech starts,
  quiet-but-voiced frames still count as speech and only frames below 55
  advance the silence timer. The old `100 / 80` pair discarded soft commands as
  “short VAD blip”/“No speech”. The follow-up window still ignores onsets for
  the first 300 ms to reject the speaker tail. On a wake turn the cue is queued
  and then the mic stays muted for a 300 ms settle window (the decoder queue
  drains before the speaker/I2S finishes, so `is_stream_drained()` alone is not
  enough), followed by a 220 ms onset guard. This keeps the beep echo out of
  both VAD and the uploaded clip; previously its decay tail could pass the
  lowered silence gate and be uploaded as a bogus turn.
- The PC ASR normalizes quiet uploads down to peak `0.008` (up to 80× gain) and
  retries `zh`/`ja` when auto language detection lands outside `zh/ja/en`
  (quiet Chinese is often mislabelled as Korean/Nynorsk). This is needed
  because the AFE can deliver a valid command at peak 0.018–0.03.
- **Stop** interrupts speech/current turn and returns the app to
  `待唤醒（Hi Miku）`; it does not tear down the app, so the local KWS stays
  active and the next “Hi Miku” works without pressing `开始`.
- The Wi-Fi status poll intentionally leaves `signal_dbm` unset while the C6 is
  on the old RPC (`0.0.0`). Do not restore `esp_wifi_sta_get_ap_info()` in
  `hal/brookesia_hal_adaptor/src/wifi/backend.cpp` until the C6 is updated; the
  old response can contain a bogus `out_list` pointer and panic the P4.
- The follow-up wait is stored in NVS (`ai_voice` / `follow_up_s`) and passed to
  the agent as `follow_up_timeout_ms` (3–30 s, default 6 s). A wake phrase heard
  during a follow-up is acknowledged with “我在” and reopens listening.
- Opening another app from AI Voice goes through `GetActiveApp` and `PauseApp`
  before `StartApp`. This is what makes the AI app a `Paused` background task
  visible in the status bar; starting an app directly left it `Running` and
  unreachable.
- With background listening off, `on_pause` sleeps the conversation. With it on,
  only the local KWS remains active; no PCM is uploaded until a wake.
- TTS PCM is peak-normalized on the board before decoding (16 kHz mono 16-bit,
  target ≈98 %, maximum 4×). The codec volume setting is a separate control.
- Do not close or kill the COM port while the user is testing: `CHIP_USB_UART_RESET`
  can reset the board and look like an AI Voice failure.
- Flash only `factory @0x110000` and `storage @0x1000000` with `flash_app.ps1`.
  Do not use `idf.py flash`.

## Notes

- No SD card inserted → `sdmmc_init_ocr ... 0x107` noise at boot, expected.
- No classic Bluetooth / A2DP (the C6 firmware ships BLE only).
- Video has no audio playback: MJPEG is fixed at 12 fps, while MP4 (H.264)
  follows the container frame rate. Author at `976 × 432` for full-screen
  playback at native scale.
- Gallery, music and video open on their main view; a 320 dp drawer (five rows
  per page) slides over the right side and nothing is loaded or played until a
  row is tapped, and "refresh" only rescans.
- The action bars put the "list" toggle on the far right, next to the drawer.
  Auto-next (music / video) is an optional switch, off by default; the gallery
  slideshow is off by default as well.
- Waveshare publishes a XiaoZhi AI image for this board (✅ in the wiki table),
  but it replaces this firmware and partition table; the two cannot be switched
  in one click. Restore with `firmware/ESP32-P4-WIFI6-Touch-LCD-7B_FactoryOnly_20261105.bin`.
