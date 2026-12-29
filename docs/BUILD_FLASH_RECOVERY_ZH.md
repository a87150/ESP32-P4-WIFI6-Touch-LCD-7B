# 编译、烧录与恢复

本文说明产品固件的构建环境、关键 sdkconfig、分区烧录偏移、出厂恢复与 C6 协作处理器更新策略。

## 1. 构建环境

- **ESP-IDF 6.1**：ESP-Brookesia 0.8 的 `lib_utils` 要求 `>= 6.0, <= 6.2`。
- **产品工程目录**：

  ```powershell
  cd firmware/brookesia_master/products/system_monitor
  ```

  该目录必须保持在 `products/system_monitor/`，不要在 `examples/` 下复制一份作为产品工程。
  其 `main/idf_component.yml` 使用 `override_path: ../../../...` 引用本仓库
  `firmware/brookesia_master/` 内的 vendored 组件（相对 `main/` 解析）。
- 首次构建需要网络拉取 `managed_components` 依赖；Windows、Linux、macOS 均可。

### 1.1 首次配置与构建

```powershell
# 先进入 ESP-IDF 6.1 环境（具体路径按本机安装位置）
C:\esp\v6.1\esp-idf\export.ps1

cd firmware/brookesia_master/products/system_monitor

# 仅首次需要
idf.py set-target esp32p4
idf.py gen-bmgr-config -b esp32_p4_wifi6_touch_lcd_7b

# 编译
idf.py build
```

产物：

- `build/system_monitor.bin`：应用镜像（烧录到 `factory @ 0x110000`）
- `build/storage.bin`：由 `littlefs/` 打包的 16 MiB littlefs 镜像（烧录到 `storage @ 0x1000000`）

### 1.2 关键配置与兼容补丁

**`sdkconfig.defaults` / 板级配置要点：**

| 配置 | 值 | 说明 |
| --- | --- | --- |
| `CONFIG_SPIRAM_XIP_FROM_PSRAM` | **n** | 生产配置必须关闭；从 PSRAM 执行代码在 LittleFS 写入期间会崩溃 |
| `CONFIG_ESP32P4_SELECTS_REV_LESS_V3` | y | 本板 P4 为 rev < 3.0 |
| `CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ_360` | 360 MHz | rev < 3.0 的最高主频 |
| `CONFIG_C6_OTA_ON_BOOT` | **n**（默认） | C6 启动 OTA 开关；UART 验证前保持关闭 |
| `CONFIG_BROOKESIA_HAL_ADAPTOR_STORAGE_FILE_SYSTEM_LITTLEFS_PARTITION_LABEL` | `"storage"` | 对应原厂分区名 |
| `CONFIG_COMPILER_OPTIMIZATION_PERF` | y | 性能优化 |
| `CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG` | y | 控制台走 USB-Serial/JTAG |
| `CONFIG_LV_CACHE_DEF_SIZE` | `4194304`（4 MiB，当前 `sdkconfig`） | 壁纸/图片解码缓存，按内存余量配置 |

**esp-sr 兼容：**

- esp-sr 2.4.4 同时带有 `esp32p4`（rev >= 3.0）和 `esp32p4_less_v3` 库；本板必须使用
  `less_v3`，否则会在 `dl_esp32p4_sr_memcpy` 中触发不支持 PIE 指令的异常。
- esp-sr 的 CMake 默认拒绝在 IDF 6.x 选择 `less_v3`；`products/system_monitor/CMakeLists.txt`
  会在配置阶段调用 `tools/patch_esp_sr_less_v3.py`：
  1. 删除 CMake 中 “ESP-SR only support rev less v3 on IDF <=5.5” 的限制并选中 `esp32p4_less_v3`；
  2. 将旧归档中 `0x43` 伪重定位重标记为 `R_RISCV_ESP_LP_OFFSET_12`（`0xC1`），避免 IDF 6.x
     链接器报 `relocation truncated to fit: R_RISCV_RVC_LUI`。
- 全新下载 `espressif__esp-sr` 后的第一次 configure 可能在 esp-sr 处中止；重新运行 configure
  即可（补丁已自动重新应用）。该脚本是幂等的，组件被重新下载后也会自动再次修复。

**其他构建注意：**

- 在 `components/` 下新增组件后要运行 `idf.py reconfigure`，否则 CMake 不会自动扫描新组件。
- 若 `idf.py build` 因上层封装/终端编码出现异常输出，可先在同一个导出的 IDF 环境里确认
  `cmake` 配置成功后，直接在产品 `build/` 目录运行 `ninja -j 4` 继续增量构建。
- Windows 下 `CONFIGDEP_ENABLE` 已由 `CMakeLists.txt` 关闭，避免 configdep 对 `aux` 路径名的
  兼容问题导致每次构建重复配置。

## 2. 分区与烧录

产品分区表（`partitions.csv`）详见 [BROOKESIA_7B_ZH.md](BROOKESIA_7B_ZH.md)。日常更新只烧两个分区：

```powershell
cd firmware/brookesia_master/products/system_monitor
.\flash_app.ps1 -Port COMx
```

`flash_app.ps1` 参数：

| 参数 | 默认 | 说明 |
| --- | --- | --- |
| `-Port` | `COM3` | 板子 USB-Serial/JTAG 串口 |
| `-Python` | `python` | 已安装 `esptool` 的 Python（通常在 IDF 环境中已配置） |
| `-Baud` | `460800` | esptool 烧录波特率 |

脚本实际执行等价于：

```powershell
python -m esptool --chip esp32p4 -p COMx -b 460800 `
  --before default-reset --after hard-reset `
  write-flash 0x110000 build\system_monitor.bin `
              0x1000000 build\storage.bin
```

| 内容 | 偏移 | 何时烧录 |
| --- | --- | --- |
| `build/system_monitor.bin` | `0x110000` | 修改应用/固件代码后每次 |
| `build/storage.bin` | `0x1000000` | 修改 `littlefs/` 或界面资源后 |
| 分区表 `partition-table.bin` 备份 | `0x8000` | **仅在修改 `partitions.csv` 后**，先备份 |
| 出厂整片镜像 | `0x0` | 需要恢复原厂演示/整机时 |

**不要使用 `idf.py flash`**：它会尝试写入 bootloader、分区表、应用等多个分区，可能破坏
`nvsfactory` 校准数据、NVS 和原厂约定。

### 2.1 烧录与串口操作注意

- 烧录前停止串口监视器和持续串口日志脚本，避免 COM 口独占导致 esptool 失败。
- esptool 必须串行执行，不要同时启动多个烧录进程。
- `storage.bin` 为 16 MiB；在 `460800` 波特率下写入/校验可能需要较长等待时间，不要在中途误判卡死而中断。
- 测试期间不要随意关闭/重启占用 USB-Serial/JTAG 的串口工具：控制台触发
  `CHIP_USB_UART_RESET` 可能复位板子，看起来像语音/应用故障。
- 烧录完成后脚本使用 `--after hard-reset` 复位运行；若需保持测试状态，避免额外复位操作。

## 3. 出厂恢复

- 镜像：`firmware/ESP32-P4-WIFI6-Touch-LCD-7B_FactoryOnly_20261105.bin`
- 大小：`16777216` 字节（16 MiB）
- SHA-256：
  `8eb423480642feef658d80ac9e796e66f212cbd94f0e9e38b8a3ac2862af3e7e`
- 此为不可变的交付制品，产品构建不会重新生成它；原厂分区表备份位于
  `firmware/backups/partition-table-0x8000-original.bin`，当前产品表备份为
  `firmware/backups/partition-table-0x8000-new.bin`。

整片恢复示例（**会覆盖分区表、NVS 和所有应用/资源**）：

```powershell
python -m esptool --chip esp32p4 -p COMx -b 460800 `
  --before default-reset --after hard-reset `
  write-flash 0x0 firmware\ESP32-P4-WIFI6-Touch-LCD-7B_FactoryOnly_20261105.bin
```

- 该恢复镜像内部仍是原厂分区布局（`factory`/OTA/`assets`，`storage` 在 `0x1af0000`），
  与本产品的 `storage @0x1000000` 布局不同；整片恢复后若回到本产品固件，需要重新烧回产品
  分区表、应用和存储分区，不能只烧 `system_monitor.bin`。
- Waveshare 发布的其他 AI 固件同样会替换本产品分区表和资源，不能在同一分区表上直接切换；
  切回本产品或恢复原厂演示都应使用对应的整片镜像。

## 4. C6 协处理器（Wi-Fi / BLE）更新

### 4.1 现状与原因

- 出厂 C6 报告版本 `0.0.0`，主机 ESP-Hosted 版本约 `2.12.0`，启动日志出现
  `Version mismatch: Host [2.12.0] > Co-proc [0.0.0]`。
- 旧 C6 返回的 `esp_wifi_sta_get_ap_info()` RPC 结构不完整，主机若直接调用可能解引用无效
  `out_list` 指针并在 Wi-Fi 连上后 panic/重启。因此当前 Wi-Fi HAL 已移除该轮询，改用本地事件
  维护连接/IP 状态，状态栏 RSSI 显示为未知（完整 Wi-Fi 图标）。
- 旧 C6 固件**没有** 2.12.x 的 SDIO OTA RPC，无法通过 ESP-Hosted 在线升级，必须走 UART。

### 4.2 通过 UART 更新 C6

- 接口：板上 `H4`，`SH1.0 4P` 连接器：

  | 引脚 | 信号 | 说明 |
  | --- | --- | --- |
  | 1 | `C6_IO9` | 仅烧录 C6 时拉低到 GND |
  | 2 | `GND` | 地与 USB-TTL 共地 |
  | 3 | `C6_U0RXD` | 接 USB-TTL 的 `TXD` |
  | 4 | `C6_U0TXD` | 接 USB-TTL 的 `RXD` |

- 使用 **3.3 V** USB-TTL 适配器：
  - 适配器 `TXD` → 板 `pin 3`（`C6_U0RXD`）
  - 适配器 `RXD` → 板 `pin 4`（`C6_U0TXD`）
  - 适配器 `GND` → 板 `pin 2`（`GND`）
  - **不要连接适配器电源引脚**。
- 烧录时仅将 `C6_IO9`（pin 1）短接到 GND；可将 P4 置于下载模式（按住 `BOOT`、
  上电/复位后松开），避免 P4 启动 UI 干扰 C6 烧录。
- 使用 C6 更新包自带的 UART 烧录脚本/镜像，不要对整块 P4 使用 `idf.py flash`。
- 更新完成后恢复 `C6_IO9` 悬空，重启板子，确认 ESP-Hosted 版本一致且 Wi-Fi RSSI 恢复正常。

### 4.3 `CONFIG_C6_OTA_ON_BOOT` 策略

- `main/Kconfig.projbuild` 中 `CONFIG_C6_OTA_ON_BOOT` 默认 `n`。
- 启用后 `main/c6_ota_boot.cpp` 会在启动时在 littlefs 根目录寻找 `*.bin` 并通过 ESP-Hosted
  OTA 写给 C6，成功则重启；未找到/失败则继续正常启动。
- 该路径仅用于将来 C6 已升级并具备 OTA RPC 后的过渡方案；在通过 UART 验证 C6 固件更新前，
  生产构建保持默认关闭。
