# 构建、刷入与测试指南

本指南面向固件开发者和需要串口手动恢复的用户。本指南覆盖工程 `miaopaper_e2_e2s`（路径 `firmware/e2_e2s_mp`）与配套 Android 应用（路径 `app/E2SFlash`），适配 Paperang E2 和 Paperang E2S。

日常刷入只需要在手机端使用配套 Android 应用，用户操作步骤见 [`README.md`](../README.md)。

## 目标硬件概要

| 项目 | 规格与参数 |
|---|---|
| 主控芯片 | ESP32-S3，8 MiB Flash，240 MHz 主频，启用 DFS 与自动轻睡 |
| 电子纸面板 | 250×122 像素逻辑帧，1 bpp（行宽 32 B，bit 1 为白），兼容 BOE 与 OED |
| 内置存储 | 焊在板上的 SD NAND，挂载于 `/sdcard`，无外部卡槽 |
| 物理按键 | 五键低有效，GPIO 2（左 `◀`）、GPIO 6（右 `▶`）、GPIO 4（胶囊 `▭`）、GPIO 7（取消 `×`）、GPIO 8（确认 `○`） |
| 蓝牙协议栈 | NimBLE，No_Security 无配对无加密，支持关蓝牙时彻底停栈断电射频 |
| 应用分区槽 | `ota_0` 起始地址 `0x20000`，`ota_1` 起始地址 `0x210000`，单槽容量 `0x1F0000`（2,031,616 B） |

## 源码目录结构

```
firmware/e2_e2s_mp/
├── CMakeLists.txt             # 声明 project(miaopaper_e2_e2s) 与 PROJECT_VER
├── partitions.csv             # 与真机一致的 8 MiB 分区表
├── sdkconfig.defaults         # 8 MB / DIO / 80 MHz / -Os / PM / 32.768 kHz XTAL / NimBLE 配置
├── main/                      # 11 个显式列出的源文件、头文件与 fonts/
│   ├── CMakeLists.txt
│   ├── main.c                 # 唤醒早检、外设初始化、DFS 配置与启动入口
│   ├── mp_app.c / .h          # 主状态机、按键归约、BLE 请求分发、刷新与深睡管理
│   ├── mp_ui.c / .h           # 250×122 1 bpp 渲染器与视图模型
│   ├── mp_hints.c / .h        # 底栏键帽位图、逐屏提示与居中排版
│   ├── mp_page.c / .h         # TXT 分页、换行与百分比定位引擎
│   ├── mp_toc.c / .h          # 中英文章节自动识别与 SD 缓存索引
│   ├── mp_store.c / .h        # /sdcard/mp 目录、书籍、锁屏图、进度、统计与时钟快照
│   ├── mp_ble.c / .h          # NimBLE GATT、广播、收包队列、Notify 与重开 PHY 自愈
│   ├── mp_backlight.c / .h    # AW2023 I2C 背光驱动与 E2 / E2S 自动探测
│   ├── mp_ota.c / .h          # 原生 BLE 原地自更新引擎（0x50..0x54）与 IRAM 覆写
│   └── mp_font.c / .h         # Inter、Dialog 与 HZK16 位图字体适配
├── components/                # 内聚的 8 个本地组件（不再依赖外部目录）
│   ├── common/                # 公共配置（reader_cfg.h）与板级引脚表（board.h）
│   ├── display/               # 异步刷新任务与周期页内合并 GC
│   ├── e2s_epd/               # BOE 与 OED 双面板驱动、波形 LUT 与硬件深睡
│   ├── input/                 # 按键消抖、长按检测与中断唤醒
│   ├── power/                 # ADC 电池采样、插拔中断与充放电滤波（power_filter.c）
│   ├── recovery/              # 双重校验后写 otadata 切回原厂固件
│   ├── storage/               # SDMMC 挂载、电源开关 GPIO34 与轻睡引脚锁存
│   └── text/                  # 内嵌 HZK16（261,696 B）与 GB2312 映射表
├── sim/                       # 本机模拟器、30 帧黄金哈希、ASan 固件回归与 EPD 回归
└── tools/                     # build.sh、flash_app.sh、check_copy.sh、截图合成脚本
```

## 构建固件与配套应用

### 1. 构建阅读器固件

前置条件是 ESP-IDF v6.1.1。加载 IDF 环境后运行以下构建脚本（默认读取 `IDF_PATH` 环境变量或 `~/esp/esp-idf-v6.1.1`）：

```sh
cd firmware/e2_e2s_mp
./tools/build.sh
```

`tools/build.sh` 支持将常规子命令透传给 `idf.py`（例如 `./tools/build.sh size` 或 `./tools/build.sh fullclean build`）。脚本会核对当前工程名为 `miaopaper_e2_e2s`，并拦截所有向设备写入数据的 `idf.py` 子命令（`flash`、`app-flash`、`bootloader-flash`、`partition-table-flash`、`otadata-flash`、`erase-flash`、`erase-otadata`、`read-otadata` 和 `dfu`），检测到即以退出码 3 拒绝执行。

`main/CMakeLists.txt` 显式列出了全部 11 个 `.c` 源文件。版本号（当前 `1.2.2`）定义在 `firmware/e2_e2s_mp/CMakeLists.txt` 的 `PROJECT_VER` 中。版本 `1.2.2` 构建产物 `build/miaopaper_e2_e2s.bin` 体积为 980,496 B（`0xef610`），单槽 `0x1F0000` 剩余 1,051,120 B（约 51.7%）。

IDF 在构建末尾会按例打印 `To flash, run: idf.py flash` 以及包含 Bootloader、分区表和 `otadata` 的 `esptool` 命令。这是 ESP-IDF 的通用提示，不适用于本设备的安全刷写规范。

### 2. 构建配套 Android 应用

配套应用工程位于 `app/E2SFlash`（包名 `com.zxg.miaopaperflash`，版本 `1.2`），集成了固件刷入、原厂恢复、TXT 传书以及锁屏图编辑上传功能（v1.2 已移除 App 内设备书库管理，书籍删除直接在阅读器上完成）。使用以下命令行构建安装包：

```sh
gradle --no-daemon -p app/E2SFlash clean :app:assembleRelease
```

Release 产物位于 `app/E2SFlash/app/build/outputs/apk/release/`（需在 `app/E2SFlash/` 下配置 `keystore.properties` 才会使用 Release 签名，未配置时可改用 `:app:assembleDebug` 构建调试包）。

## 无线蓝牙刷入（推荐）

使用配套 Android 应用可通过蓝牙完成首次安装和后续原地升级，无需拆机和串口线。应用启动后不绑定 MAC 或 SN，会同步扫描广播名为 `Paperang_E2`、`Paperang_E2S` 与 `MPP_E2S` 的设备。

根据设备当前运行的固件状态，应用自动走两条不同路径：

1. **当前为原厂固件（广播名 `Paperang_E2` 或 `Paperang_E2S`）**：应用先校验所选 `.bin` 的 ESP App 魔数 `0xE9`、体积上限 `0x1F0000` 与 SHA-256，随后通过原厂 A5 OTA 服务把镜像写入非运行槽，修改 `otadata` 切换启动槽并重连核对版本。原厂槽完整保留在另一分区。
2. **当前为本阅读固件（广播名 `MPP_E2S`）**：应用直接通过本固件原生 BLE 原地自更新协议（`0x50..0x54`）把新镜像暂存至 8 MiB Flash 尾部空白区（`0x530000` 魔数头与 `0x540000` 镜像本体），经长度、整包 SHA-256、`esp_image_verify`、芯片型号、工程名与电量门限 5 重校验后，在纯 IRAM 关 Cache 状态下原地覆写当前第三方运行槽并重启，无需先切回原厂固件。

在设备上执行**恢复原厂固件**（设置页末项），同样会保持本固件原地擦除外设状态并切换 `otadata` 回到未覆盖的原厂槽。

## 串口手动刷写（仅开发恢复）

当第三方镜像在 BLE 启动前崩溃且无法切回原厂时，才需要通过 UART 下载模式手动刷写。`miaopaper_e2_e2s.bin` 是 App-only 镜像，只允许写入 `ota_0`（`0x20000`）或 `ota_1`（`0x210000`），最大长度为 `0x1F0000`。

以下地址区域绝对禁止写入或擦除：

| 禁止写入起始地址 | 所属内容 |
|---|---|
| `0x000000` | 二级 Bootloader |
| `0x008000` | 真机分区表 |
| `0x009000` | 原厂 NVS 参数与设备校准数据 |
| `0x00F000` | `otadata` 启动选择区（由工具回读解析，手动刷机不要覆盖） |
| `0x011000` | `phy_init` 参数区 |
| `0x010000` | `otadata` 第二扇区内部，不是 App 起始地址 |
| `0x200000` | `ota_0` 分区尾部，不是 `ota_1` 起点 |
| `0x480000` | 原厂内置字库区（`0x480000..0x528884`） |

安全手动刷写遵循以下顺序：

1. 只读回读 `otadata` 分区：`python -m esptool read-flash 0xf000 0x2000 /tmp/otadata.bin`。
2. 根据两个扇区的 CRC-32 与序列号判定当前活动槽。只覆盖活动槽可避免误毁另一槽内可能保留的原厂恢复镜像。
3. 使用默认脚本生成刷写命令（脚本本身不打开串口，仅打印安全命令）：
   ```sh
   cd firmware/e2_e2s_mp
   ./tools/flash_app.sh --otadata /tmp/otadata.bin
   ```
   `tools/flash_app.sh` 默认读取 `build/miaopaper_e2_e2s.bin`，超过 `0x1F0000` 时以退出码 3 中止；也支持传入 `--slot ota_0` 或 `--slot ota_1`（仅在人工确认活动槽后使用）。
4. 若手动执行打印出的 `write-flash` 命令，完成后必须回读同一区间比对 `sha256sum`。

永远不要运行 `idf.py flash`，该命令会依据 `build/flash_args` 同时覆盖 Bootloader、分区表和 `otadata`。

## 本机自动化验证与覆盖边界

### 一键运行验证套件

在 `firmware/e2_e2s_mp` 目录下运行以下命令可执行全套本机静态检查与模拟回归：

```sh
cd firmware/e2_e2s_mp
sh sim/run.sh --check
```

`HEAD 5e4b950` 上运行该命令实测包含以下 4 项验证与结果：

| 验证阶段 | 执行内容 | 当前实测基线 |
|---|---|---|
| UI 像素哈希校验 | 编译真源码 `mp_ui.c` 与 `mp_hints.c`，比对全部渲染帧与 `sim/expected.h` 黄金哈希 | 30 帧全部通过（0 失败） |
| 屏显文案 lint | 运行 `tools/check_copy.sh`，检查禁用词、英文键名、存储卡字样及像素宽度预算 | 390 个字面量通过（11 个 `main/*.c` 文件） |
| 全链路固件回归 | 运行 `sim_fw_regress`（GCC ASan + UBSan + 多进程 fork 隔离，实际编译 `mp_app.c`、`mp_store.c`、`mp_toc.c`、`mp_ota.c`、`recovery.c`、`power_filter.c`） | 21 个用例全部通过（`T01a` 到 `T18`） |
| 电子纸协议回归 | 运行 `sim_epd_regress`（真实编译 `epd.c`，校验 SPI3 时序与 BUSY 等待行为） | 6 个用例全部通过（`E1` 到 `E6`） |

要导出全部 30 张渲染单帧 PNG 与预览总表并合成 README 预览图（需安装 Noto Sans CJK SC 字体）：

```sh
cd firmware/e2_e2s_mp
./sim/run.sh --all
python3 tools/make_readme_sheet.py
```

`tools/make_readme_sheet.py` 从 `sim/out/order.txt` 中挑选 12 张代表画面合成为仓库根目录下的 `docs/images/screens.png`。锁定演示图源位于 `tools/assets/lock_demo_src.png`，通过 `tools/gen_lock_demo.py` 生成为 `sim/lock_demo.h` 中的 4,000 B 位图。

如需验证检查脚本不是空跑，可使用占位 UI 运行反例测试（预期大面积失败）：

```sh
cd firmware/e2_e2s_mp
./sim/run.sh --check --ui dummy --hints dummy
```

### 验证能力边界

本机模拟与回归不能替代全部真机硬件链路测试，两者验证范围划分如下：

| 验证类别 | 本机已覆盖内容（`sim/run.sh --check`） | 仍需真机实机验证内容 |
|---|---|---|
| 显示与排版 | 30 帧精确像素哈希、390 条文案规则、OED 5×56 B LUT 与 BUSY_N 指令序列、BOE 时序无回归、页内合并 GC 策略 | BOE 与 OED 真机物理屏幕显像、残影表现、环境温度下刷新速度 |
| 存储与状态机 | 20 本以上动态扩容、`catalog.bak` 掉电恢复、`toc` 缓存 CRC 失效重建、恢复原厂武装门与 `otadata` 双扇区切换 | 真实 SD NAND 芯片电特性挂载与长期掉电耐久性 |
| 原生 BLE OTA | 使用真实构建产物 `build/miaopaper_e2_e2s.bin` 进行 5 重预检、9 项安全拦截、暂存读写与 IRAM 自刷写模拟审计 | 真机蓝牙分片高速灌包、`0x53` 执行后真机 Mask ROM 覆写重启 |
| 蓝牙与低功耗 | 蓝牙关闭重开与连接态清残留状态机、充放电防抖滤波、深睡跨重启双进程状态保持与时间基准保持 | 真机蓝牙关闭重开后手机 App 扫描发现、Tickless Light Sleep 与 Deep Sleep 实测电流、32.768 kHz 外部晶振长期走时漂移 |
| 按键与外设 | 按键状态机、5 秒充电弹窗、2 秒解锁去抖、低电小于 3% 关机入口 | 真机 GPIO 2/4/6/7/8 物理手感、GPIO5 插拔硬件中断、AW2023 4 档背光 I2C 实亮效果 |
