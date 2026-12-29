# 桌面、系统应用与媒体应用

本文说明产品固件内置应用的实际行为、支持格式和文件位置。各应用源码位于
`firmware/brookesia_master/products/system_monitor/components/`（通用设置与文件管理器位于
`firmware/brookesia_master/app/`），运行时界面资源位于 `littlefs/apps/`。

## 1. 桌面 Shell（`brookesia.system.super.shell`）

- **状态栏**：显示时间、Wi-Fi、蓝牙、电量等；被挂起的应用显示在左上角（最多 3 个槽位），点按图标可恢复。
- **桌面图标**：从左到右排列，支持多页和左右滑动。
- **手势**：任意页快速上滑回桌面；长按（按住）进入最近任务。
- **最近任务**：卡片预览，支持 `CLEAR ALL` 清理。
- **壁纸**：由相册“设为壁纸”写入 `/littlefs/system/super/wallpaper.txt`；桌面启动时读取，文件缺失时使用默认背景。
- **主题与语言**：支持 `light` / `dark` 主题和 `zh_CN` / `en` 语言切换。
- **应用切换**：AI 语音应用打开其他应用前先通过 `GetActiveApp` / `PauseApp` 挂起自己，保证它不是仍显示为 `Running` 的状态，可从状态栏恢复。

## 2. 设置（`brookesia.general.settings`）

- **Wi-Fi**：扫描、连接、断开，显示 IP 与 MAC，掉线自动重连。
  - 当前 C6 固件版本较旧（报告 `0.0.0`）时，Wi-Fi HAL 不调用不兼容的 RSSI RPC，
    状态栏只显示连接图标，不显示真实信号强度。详见 [TROUBLESHOOTING_ZH.md](TROUBLESHOOTING_ZH.md)。
- **蓝牙**：C6 BLE 广播与扫描；关闭扫描后恢复广播。当前 C6 固件仅支持 BLE，不支持经典蓝牙/A2DP。
- **显示**：亮度、主题。
- **声音**：系统音量。
- **时间**：时区与 SNTP 校时。
- **语言**：界面语言切换。
- **设备信息**：设备状态与版本信息。

## 3. 文件管理器（`brookesia.general.files`）

- 浏览内置存储（littlefs，`/littlefs`）与 SD 卡等可用存储卷。
- 支持目录进入/返回、新建、重命名、复制、移动、删除以及文件操作确认/选择界面。
- 用于管理用户媒体/文件；不要删除 `/littlefs/system/`、`/littlefs/apps/` 下的系统资源，
  否则对应桌面应用或界面可能无法启动。系统资源应通过重新编译并烧录 `storage` 分区恢复。

## 4. 系统监视器（`brookesia.waveshare.system_monitor`）

板端不直接采集 PC 数据，而是轮询同一 PC 代理的 HTTP `/monitor` 接口（默认端口 `8787`）：

- 显示 PC 的 CPU / 内存 / 磁盘 / GPU 仪表环、网络下行/上行、磁盘读写速率；
- CPU 与 GPU 温度显示在对应仪表环中心，来自 PC 代理（优先 LibreHardwareMonitor，Windows 可回退 ACPI 热区）；
- 磁盘环中心使用所有卷的**聚合**容量统计，同时列出各卷使用率；单个卷 `>= 90%` 时标注 `!`；
- 任一项 CPU、内存、聚合/单卷磁盘、GPU 使用率或 CPU/GPU 温度达到 **90**（`>= 90`，温度 `>= 90.0 °C`）时，
  对应环变红、温度显示追加 `HIGH!`，并每 `2.5 s` 播放 `/littlefs/sounds/alarm.wav` 告警音（有冷却时间与播放失败保护）；
- 无 NVIDIA GPU 或未运行 `nvidia-smi` 时 GPU 利用率显示 `N/A`，温度显示 `GPU -- C`；
- 板端 HTTP 请求超时约 `2.5 s`，连接未就绪时显示等待状态。

PC 代理安装与 `/monitor` 字段说明见 [PC_AGENT_ZH.md](PC_AGENT_ZH.md)。

## 5. 音乐（`brookesia.waveshare.music`）

- **支持格式**：WAV（PCM）和 MP3（MPEG Layer III）；其他格式不会出现在可播放列表中。
- **打开行为**：进入应用后停留在播放器主视图，**不自动播放**。
- **列表抽屉**：右侧 320 dp 抽屉，每页 5 首；列表按钮位于最右侧、靠近抽屉；点击曲目后才加载并播放。
- **播放功能**：独立后台播放线程，离开应用后继续播放；切歌/重新进入保留状态；显示采样率、位深、码率、文件大小；
  有 300 dp 封面区、流动波形线、居中的播放/暂停与音量调节按钮。
- **自动下一首**：可选开关，默认关闭。
- **文件来源**：`/littlefs/sounds`、SD 卡 `/sdcard/music`、`/sdcard`（以及兼容目录）。

## 6. 相册（`brookesia.waveshare.gallery`）

- **打开行为**：进入后显示第一张可用图片，**不自动轮播**。
- **列表抽屉**：右侧 320 dp 抽屉，每页 5 行，显示文件名、分辨率、文件大小；点选才切换图片。
- **图片信息**：显示格式、色彩深度/尺寸等信息。
- **幻灯片**：可选自动轮播，间隔 4 s，默认关闭。
- **设为壁纸**：写入 `/littlefs/system/super/wallpaper.txt`，返回桌面后生效。
- **内存管理**：切换图片时复用固定图片 ID 并释放上一张解码缓存，避免长时间浏览累积占用。
- **文件来源**：`/littlefs/pictures`、`/sdcard/pictures`、`/sdcard` 等。

## 7. 视频（`brookesia.waveshare.video`）

- **支持格式**：MJPEG（连续拼接的 JPEG 帧；`.mjpeg` / `.mjpg` / `.mjp`）以及 H.264 视频的
  MP4/M4V/MOV 容器；两者均**无音轨播放**（MP4 中的音频轨会被忽略）。
- **打开行为**：进入后显示播放器主视图并停在首帧，**不自动播放**。
- **列表抽屉**：右侧 320 dp 抽屉，每页 5 部视频；点选后加载切换。
- **播放参数**：MJPEG 固定 `12 fps`、使用硬件 JPEG 解码到 RGB565；MP4 按容器帧率播放并使用软件
  H.264 解码。均采用双缓冲逐帧显示，播完可自动下一部（自动下一首开关默认关闭）。
- **控制**：居中的播放/暂停按钮、双击画面暂停/继续；支持切换上一部/下一部。
- **分辨率建议**：内置示例为 `976 × 432`；素材大于屏幕显示区域时会缩放显示，建议按目标显示尺寸预先制作，
  避免在不支持的缩放大尺寸下损失帧率。
- **文件来源**：`/littlefs/videos`、`/sdcard/videos`、`/sdcard` 等。

## 8. 通用操作与媒体制作

- 音乐/相册/视频进入后均先打开主视图，不自动播放；右侧抽屉每页 5 项。
- 媒体优先放 SD 卡便于更新；放入 littlefs 时必须重新构建并烧录 `storage` 分区。
- 制作 MJPEG 只需把多张 JPEG 帧按顺序直接拼接为一个文件，保持固定分辨率；MP4 需使用外部工具生成
  H.264 视频（音频轨可保留但不会播放）。当前产品源码目录只内置示例视频和运行资源，不包含额外的
  媒体转换脚本。
- 所有文本界面使用 `NotoSansSC-Regular.subset.ttf` 静态子集与 `Telex-Regular.ttf`；包含中文常用字、
  常用繁体、日文 JIS 常用汉字与假名。生成回复或界面文字时避免字体子集未覆盖的生僻符号。

## 9. 音频服务与界面回归注意

- **音量/静音持久化**：AudioPlayback 服务把 `Volume` / `Mute` 保存在 Storage 的 `AudioPlayback`
  命名空间（KV 形式如 `{"Mute":false,"Volume":75}`），重启后恢复。不要把它与各媒体播放器的播放状态或
  硬件 codec 音量混为同一状态。
- **`only_if_idle` 准入**：`Play` / `PlayUrls` 的 `Config.only_if_idle` 默认 `false`；设为 `true`
  时必须同时 `interrupt=false` 且服务空闲。与 `interrupt=true` 组合返回
  `Only-if-idle playback cannot interrupt`；服务忙时返回 `Audio playback is busy`。该检查不改变现有
  URL 播放实现，而该 URL 路径存在已知崩溃，规避方法见
  [TROUBLESHOOTING_ZH.md](TROUBLESHOOTING_ZH.md) 第 5.1 节。
- **应用切换与界面回归**：`SystemCore.StartApp` 不会自动停止当前应用；不要同时让多个应用保持
  `Running`，否则会出现页面叠加、异常巨大控件等假象。测试脚本应先 `StopApp` 再启动下一个，并等待
  前台状态稳定。
- **上游同步后的回归**：GUI/LVGL 与服务组件已选择性同步 0.8.x 上游更新；显示方向、本地 Agent 与
  产品应用保留项以 [BROOKESIA_7B_ZH.md](BROOKESIA_7B_ZH.md) 第 6.1 节为准，更新后需回归桌面、
  单应用启动和桌面手势/键盘。
