# ESP-Brookesia 7B 桌面系统（ESP32-P4-WIFI6-Touch-LCD-7B）

[English](BROOKESIA_7B.md)

本文说明本仓库中 **ESP32-P4-WIFI6-Touch-LCD-7B** 产品固件的硬件环境、软件结构、
应用清单、分区布局、素材格式和已知限制。产品源码位于
`firmware/brookesia_master/products/system_monitor/`，基于 ESP-Brookesia 0.8.x，
裁剪掉了产品未使用的上游 Waveshare 内容，并选择性同步了上游 GUI/LVGL 与服务框架更新。

## 1. 概览

| 项目 | 说明 |
| --- | --- |
| 主芯片 | ESP32-P4NRW32，双核 RISC-V，本板 rev < 3.0，最高 360 MHz |
| 内存 / Flash | 封装内 32 MB HEX PSRAM（200 MHz）；板载 32 MB NOR Flash |
| 屏幕 | 7 英寸 1024 × 600 MIPI-DSI |
| 触摸 | GT911 电容触摸 |
| 无线 | ESP32-C6：2.4 GHz Wi-Fi 6 + BLE 5，经 ESP-Hosted SDIO 接入 P4 |
| 音频 / 外设 | 板载音频编解码与麦克风/扬声器、SD 卡、摄像头接口、电池 ADC |
| 软件基线 | ESP-IDF **6.1**、ESP-Brookesia **0.8.x**（产品树基于 0.8.3，已选择性同步上游 0.8.x 更新）、BSP 3.0.0 |
| GUI | LVGL 9 + `esp_lvgl_adapter` |

系统启动后进入 Brookesia 桌面（Super Shell）。各应用由系统统一管理，可以切换到
前台，也可以被挂起为后台任务并在状态栏显示；AI 语音应用在挂起时的行为见
[AI_VOICE_ZH.md](AI_VOICE_ZH.md)。

## 2. 目录结构

```text
.
├── README.md / README_EN.md            仓库简介
├── docs/                               本技术文档目录
└── firmware/
    ├── ESP32-P4-WIFI6-Touch-LCD-7B_FactoryOnly_20261105.bin
    ├── backups/
    │   ├── partition-table-0x8000-original.bin
    │   └── partition-table-0x8000-new.bin
    ├── README.md / README_ZH.md        固件与恢复说明
    └── brookesia_master/               ESP-Brookesia 0.8 产品树
        ├── app/                        vendored 通用应用（设置、文件管理器等）
        ├── system/                     Super Shell
        ├── gui/                        LVGL 后端
        ├── service/agent/              Agent 框架与 DeepSeek/本地唤醒实现
        ├── hal/                        板级 HAL 与 7B 板定义
        └── products/system_monitor/    本产品工程（编译入口）
            ├── main/                   启动、服务装配、C6 启动更新（默认关闭）
            ├── components/             产品应用（AI 语音、监控、音乐、相册、视频）
            ├── littlefs/               会打包进 storage 分区的运行时资源
            ├── tools/                  PC 中继、唤醒训练、发音修正、esp-sr 补丁
            ├── partitions.csv          产品分区表
            ├── flash_app.ps1           只写 app + storage 的烧录脚本
            └── sdkconfig.defaults*     产品配置与板级/芯片默认配置
```

> 产品工程必须保持在 `products/system_monitor/`，其 `main/idf_component.yml`
> 使用相对 `override_path` 指向 `firmware/brookesia_master/` 下的 vendored 组件。
> 不要把产品工程移入 `examples/`。

## 3. 应用与功能

| 包 ID / 组件 | 源码位置 | 主要功能 |
| --- | --- | --- |
| `brookesia.system.super.shell` | `system/brookesia_system_super` | 桌面、状态栏、最近任务（CLEAR ALL）、壁纸、手势、主题/语言 |
| `brookesia.general.settings` | `app/brookesia_app_settings` | Wi-Fi（扫描/连接/断开、IP/MAC、自动重连）、BLE 扫描、显示、声音、时区/时间、语言、设备信息 |
| `brookesia.general.files` | `app/brookesia_app_files` | 文件管理器：浏览内置/SD 存储卷，创建、重命名、删除、复制、移动等操作 |
| `brookesia.waveshare.system_monitor` | `components/brookesia_app_system_monitor` | PC 状态仪表盘：CPU/内存/磁盘/网络速率/磁盘 I/O、温度，磁盘聚合使用率与 90% 告警、90 °C 温度 `HIGH!` |
| `brookesia.waveshare.ai_voice` | `components/brookesia_app_ai_voice` | 本地 `Hi Miku` 唤醒、连续中/日/英对话、Miku TTS（英文等场景有 SAPI 回退），不自动启动 |
| `brookesia.waveshare.music` | `components/brookesia_app_music` | WAV（PCM）/MP3 播放器：后台播放、进度 seek、独立音量、封面/波形、采样率/位深/码率/大小显示 |
| `brookesia.waveshare.gallery` | `components/brookesia_app_gallery` | 图片浏览：格式/位深/分辨率/大小、4 s 轮播、设为壁纸 |
| `brookesia.waveshare.video` | `components/brookesia_app_video` | MJPEG / MP4（H.264）视频播放：MJPEG 硬件 JPEG 解码、固定 12 fps；MP4 按容器帧率；无音轨、双击暂停、后台切换异步加载 |

此外 `bt_service` 组件负责通过 C6 启动 BLE 广播与扫描。

### 3.1 桌面与状态栏

- 状态栏显示时间、Wi-Fi、蓝牙、电量等状态；被挂起的应用显示在左上角（最多 3 个槽位），点按图标可恢复。
- 图标支持多页滑动；桌面快速上滑回主页，长按进入最近任务，最近任务支持一键 `CLEAR ALL`。
- 主题支持 `light` / `dark`，语言支持 `zh_CN` / `en`。
- 壁纸路径保存在 `/littlefs/system/super/wallpaper.txt`，由相册的“设为壁纸”写入。

### 3.2 应用切换与挂起

AI 语音应用通过系统的 `GetActiveApp` / `PauseApp` 流程打开或挂起其他应用，因此切换应用后
它会以 `Paused` 状态出现在状态栏，可从状态栏恢复。后台监听默认关闭；打开“后台监听”后，
离开 AI 语音应用时仅保留本地 KWS，不录音也不上传 PCM。详见
[AI_VOICE_ZH.md](AI_VOICE_ZH.md)。

## 4. 分区布局

产品使用自定义 32 MB 分区表（`products/system_monitor/partitions.csv`）：

| 名称 | 类型 | 偏移 | 大小 | 用途 |
| --- | --- | --- | --- | --- |
| `nvsfactory` | data/nvs | `0x9000` | `0x32000`（200 KiB） | 每台设备的 Wi-Fi/射频校准数据，**不要重写** |
| `nvs` | data/nvs | `0x3b000` | `0xd2000`（840 KiB） | 用户 NVS（设置、Wi-Fi 配置等） |
| `otadata` | data/ota | `0x10d000` | `0x2000`（8 KiB） | 保留为空，bootloader 回落到 `factory` |
| `phy_init` | data/phy | `0x10f000` | `0x1000`（4 KiB） | PHY 初始化数据 |
| `factory` | app/factory | `0x110000` | `0xd00000`（13 MiB） | 应用镜像（`build/system_monitor.bin`） |
| `model` | data/littlefs | `0xe10000` | `0xa0000`（640 KiB） | 预留的 esp-sr 模型包分区（当前自定义 KWS 不依赖它） |
| `storage` | data/0x82 | `0x1000000` | `0x1000000`（16 MiB） | littlefs：应用包、字体、壁纸、音乐、视频等（`build/storage.bin`） |

与官方原厂分区表的差异：

- 删除了 `ota_0`、`ota_1` 与 `assets` 分区，空间并入 `factory`，为 Brookesia 应用增长留空间；
- `storage` 移动到 16 MB 边界 `0x1000000`，原厂 `model` 分区位置保留；
- 所有承载设备/用户数据的分区偏移保持不变。

分区表备份位于 `firmware/backups/`。只有修改 `partitions.csv` 时才需要单独烧录
`0x8000` 分区表；日常更新见 [BUILD_FLASH_RECOVERY_ZH.md](BUILD_FLASH_RECOVERY_ZH.md)。

## 5. littlefs 素材布局

`products/system_monitor/littlefs/` 下的内容在构建时打包为 `build/storage.bin`，修改后需要
重新烧录 `storage` 分区。

| 路径 | 内容 |
| --- | --- |
| `apps/<package id>/res/` | 运行时应用界面包（JSON/图片/流程等，构建时由组件资源生成） |
| `system/super/shell/` | Shell 界面包；当前壁纸路径见 `system/super/wallpaper.txt` |
| `system/fonts/` | `NotoSansSC-Regular.subset.ttf`（覆盖 GB2312、常用繁体、JIS X 0208 与假名的静态子集）与 `Telex-Regular.ttf` |
| `pictures/` | 相册内置示例图片 |
| `sounds/` | 音乐应用内置示例 WAV/MP3、告警音等 |
| `videos/` | 内置示例 MJPEG/MP4（含 `976 × 432` 示例） |

媒体应用也可以读取 SD 卡上的 `/sdcard`、`/sdcard/pictures`、`/sdcard/music`、
`/sdcard/videos`。详细格式和操作见 [MEDIA_APPS_ZH.md](MEDIA_APPS_ZH.md)。

## 6. 编译与配置要点

```powershell
# 先进入 ESP-IDF 6.1 环境（示例）
# C:\esp\v6.1\esp-idf\export.ps1

cd firmware/brookesia_master/products/system_monitor
idf.py set-target esp32p4                                # 首次
idf.py gen-bmgr-config -b esp32_p4_wifi6_touch_lcd_7b    # 首次
idf.py build
```

关键配置与兼容处理：

- 本板 P4 为 rev < 3.0，`CONFIG_ESP32P4_SELECTS_REV_LESS_V3=y`、CPU 频率 360 MHz；
  `esp-sr` 需使用 `esp32p4_less_v3` 预编译库，`tools/patch_esp_sr_less_v3.py` 会在 CMake
  配置阶段自动修正库选择并重标记旧重定位；全新下载组件后的首次配置可能在 `esp-sr`
  处停下，重新运行配置即可。
- 保持 `CONFIG_SPIRAM_XIP_FROM_PSRAM=n`；应用 XIP 自 Flash，避免在 LittleFS 写入期间
  执行 PSRAM 代码触发崩溃。
- 任务栈默认保留在内部 RAM；LVGL 任务会边渲染边访问文件系统。
- 在 `components/` 下新增组件后必须重新运行 `idf.py reconfigure` 或重新配置，否则
  IDF 不会自动发现它。
- C6 启动 OTA 由 `CONFIG_C6_OTA_ON_BOOT` 控制，默认关闭；在 UART 验证 C6 更新前
  保持关闭。

完整步骤、烧录偏移、恢复镜像和 C6 更新流程见
[BUILD_FLASH_RECOVERY_ZH.md](BUILD_FLASH_RECOVERY_ZH.md)。

### 6.1 选择性上游同步与本地保留

当前代码已选择性同步上游 ESP-Brookesia 更新，涉及组件版本：

| 组件 | 同步后版本 |
| --- | --- |
| `brookesia_gui_interface` | `0.8.8` |
| `brookesia_gui_lvgl` | `0.8.11` |
| `brookesia_service_helper` | `0.8.7` |
| `brookesia_service_manager` | `0.8.3` |
| `brookesia_service_audio` | `0.8.3` |
| `brookesia_service_storage` | `0.8.4` |
| `brookesia_lib_utils` | `0.8.5` |

本次同步内容包括 GUI/LVGL 资源包、稀疏解析与内存/性能稳定性更新，通用安全日志脱敏，
Service Manager 事件/函数生命周期修复，Storage helper/服务 API 扩展，以及 AudioPlayback
音量/静音持久化与 `only_if_idle` 播放准入。

以下本地内容必须在后续上游同步中保留，**不要用上游文件整目录覆盖**：

- `gui/brookesia_gui_lvgl/src/port/esp/display_source.cpp`：MIPI 面板使用
  `ESP_LV_ADAPTER_ROTATE_180`，否则屏幕会上下颠倒；上游更新曾覆盖该行，合并后需检查。
- `service/agent/brookesia_agent_deepseek`：保留本地定制的 `deepseek.hpp` 与本地 `openai.hpp`
  以及现有唤醒/连续对话实现。
- 产品代码保持在 `products/system_monitor/`；`system_super`、`app_settings`、`app_files`、
  产品应用组件、`hal`（含 7B 板定义与 C6 兼容处理）和 `service_wifi` 的功能/恢复路径不做
  整体替换。
- AudioPlayback 控件状态保存在 Storage 的 `AudioPlayback` 命名空间（`Volume` / `Mute`）；
  `Play`/`PlayUrls` 的 `Config.only_if_idle=true` 只能用于 `interrupt=false` 且服务空闲时，
  忙时会返回 `Audio playback is busy`，与 `interrupt=true` 组合会返回
  `Only-if-idle playback cannot interrupt`。该 URL 播放路径当前有已知崩溃，见第 7 节。

## 7. 已知限制与注意事项

- 当前 C6 出厂固件报告版本 `0.0.0`，会触发 ESP-Hosted 主机/协处理器版本不匹配；在通过
  UART 更新 C6 前，板端已避免调用不兼容的 `esp_wifi_sta_get_ap_info()` RPC，因此 Wi-Fi
  状态栏只显示连接图标、不显示真实 RSSI。详见 [TROUBLESHOOTING_ZH.md](TROUBLESHOOTING_ZH.md)。
- C6 固件提供 BLE，不提供经典蓝牙/A2DP，因此不支持把音频投放到经典蓝牙音箱。
- 视频无音轨：MJPEG 固定 12 fps，MP4（H.264）按容器帧率播放；建议素材按 `976 × 432` 或其他缩放后尺寸制作。
- 相册、音乐、视频进入后先显示主播放/浏览区域，不自动播放；右侧 320 dp 抽屉列出
  5 行/页，点选列表项后才加载；自动下一首/轮播默认关闭。
- 未插入 SD 卡时启动日志中的 `sdmmc_init_ocr ... 0x107` 属于正常的无卡探测噪声。
- Waveshare 官方的其他 AI 固件会替换本产品分区表和资源，不能与本固件一键切换；需要
  恢复时使用出厂恢复镜像整片烧录。
- **AudioPlayback 服务 URL 播放已知崩溃**：音频 HAL/GMF 管线已初始化后，直接调用
  `AudioPlayback.Play` / `PlayUrls` 可能触发 `assert failed: spinlock_acquire`
  （`lock->count == 0`）并自动重启。媒体应用使用自己的 CodecPlayer 路径，不依赖该服务
  播放路径；排查与规避见 [TROUBLESHOOTING_ZH.md](TROUBLESHOOTING_ZH.md) 第 5.1 节。
- **Wi-Fi 重连后可能停在 DHCP 获取阶段**：`Wifi` 状态可能已是 `Connected`，但 Device
  连接状态仍为 `Connecting` / `Acquiring` 且无 IP。执行 `Wifi TriggerGeneralAction`
  的 `Stop → Start → Connect` 可重新获取 IP，详见
  [TROUBLESHOOTING_ZH.md](TROUBLESHOOTING_ZH.md) 第 2.4 节。
