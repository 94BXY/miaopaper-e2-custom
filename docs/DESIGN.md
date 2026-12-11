# 固件架构与子系统设计

本文档阐述阅读器固件 `miaopaper_e2_e2s`（路径 `firmware/e2_e2s_mp`，适配 Paperang E2 和 Paperang E2S）的系统分层、线程模型、刷新管线、持久化机制、电源管理与无线升级架构。文中全部描述均以现行源码为准，具体协议字段、按键分布与逐字文案分别参见 [PROTOCOL.md](PROTOCOL.md)、[KEYMAP.md](KEYMAP.md)、[COPY_DECK.md](COPY_DECK.md) 与 [BUILD.md](BUILD.md)。

## 1. 目标与系统约束

### 1.1 三个来源的边界取舍

| 来源 | 采纳内容 | 明确舍弃内容 |
|---|---|---|
| 原厂 1.3.739 | 三段式视觉栅格、16 px 正文、8 px 安全边距、键帽图标与电池轮廓 | 触屏宫格、复杂弹层、30 px 大标题、商业字体及设备正面插图 |
| Miaopaper | 五键手势与 350 ms 确认键多击门、TXT 分页算法、兼容式 `0x10..0x44` 协议、4,000 B 锁屏图、HZK16 字模表 | 外部 NOR Flash 布局、128-bit EPD 推屏服务、图片及音频商店 |
| E2 与 E2S 平台 | 内置 SD NAND、ESP32-S3（8 MiB Flash）、250×122 1 bpp 面板、五枚物理按键、ADC 电量与 GPIO5 充电检测、AW2023 背光（仅 E2S）、外部 32.768 kHz 晶振、`otadata` 双槽 | 外部 SD 卡槽（硬件无卡槽） |

### 1.2 核心红线与架构隔离

- **只读保护分区**：系统永远不修改 Bootloader（`0x0`）、真机分区表（`0x8000`）、原厂 NVS（`0x9000`）、`phy_init`（`0x11000`）、原厂内置字库（`0x480000..0x528884`）以及原厂固件所在的 App 槽。
- **`otadata` 与自更新隔离**：`recovery_stock_commit()` 是唯一允许修改 `otadata` 的路径，用于在二次确认后切回未覆盖的原厂槽。原生 BLE 自更新引擎 `mp_ota.c` 仅在通过 5 重校验后，在纯 IRAM 状态下将 `0x540000` 暂存的镜像覆写至当前运行中的第三方槽。
- **存储路径隔离**：`mp_store` 与 `mp_toc` 仅写入 `/sdcard/mp` 目录，不格式化 SD NAND。虽然平台通用组件 `storage_init()` 会在启动时建立并扫描 `/sdcard/books` 与 `/sdcard/reader` 目录，但阅读器所有书籍、目录、进度、设置、统计、锁屏图、章节索引与时间快照均留在 `/sdcard/mp` 内。
- **单任务状态所有权**：按键归约、界面状态转移、`mp_store_*` 与 `mp_toc_*` 文件访问、以及 `display_post()` 提交全部归属于 `app` 任务。BLE 宿主回调只向请求队列投递消息或设置标志位。
- **纯渲染与纯分页解耦**：`mp_ui.c` 仅接收只读的 `mp_ui_state_t` 与帧缓冲，不读取文件系统、时钟或按键；`mp_page.c` 仅做字节测算；`mp_store.c` 不接触界面或蓝牙。
- **低功耗与深睡架构**：启用 CPU 40 到 240 MHz 动态调频（DFS）、FreeRTOS Tickless Idle 自动轻睡与外部 32.768 kHz 晶振持续走时；锁屏无蓝牙或低电低于 3% 时关闭射频、隔离 SDMMC 与 EPD 引脚、使屏幕进入硬件深睡并调用 `esp_deep_sleep_start()`，长按确认键 `○` 满 1 秒即可恢复现场。

### 1.3 19 个屏幕与 2 个叠加浮窗

`mp_screen_t` 共定义 19 个页面（`MP_SCREEN_COUNT == 19`），外加两个可叠加浮窗（`bl_popup` 与 `charge_popup`）：

```
主视图（6 个）：CLOCK  SELECT  READ  SETTINGS  ABOUT  LOCK
状态与提示（5 个）：EMPTY  ERROR  RESTORE  NO_LOCK_IMG  LOW_BATT
工具与配置（8 个）：BOOK_INFO  TOC  TOC_EMPTY  JUMP  DELETE  TIME_SET  TIME_DONE  BACKLIGHT
```

- **公共架构复用**：除 `MP_SCREEN_LOCK` 与 `MP_SCREEN_LOW_BATT` 整屏无状态栏和底栏之外，其余 17 个页面共用同一套状态栏、18 px 顶部边界与居中底栏规则（`MP_SCREEN_READ` 将底栏区域让位于 2 px 阅读进度条）。
- **机型背光自适应**：`mp_backlight.c` 开机探测 I2C 地址 `0x45` 的 AW2023 芯片（核对芯片 ID `0x09`，SDA=GPIO35，SCL=GPIO18）。探测成功时（Paperang E2S）启用 **背光** 设置项、4 档 PWM（`{0, 5, 20, 35}`）以及常规屏长按胶囊菜单键 `▭` 弹出的快捷背光浮窗 `bl_popup`；探测失败时（Paperang E2）立即释放 I2C 总线，自动隐藏背光相关入口与浮窗手势，**关于** 页显示 `Miaopaper E2`。
- **低电保护与充电浮窗**：未充电且经滤波连续确认电量低于 3% 时，系统刷出 `MP_SCREEN_LOW_BATT` 后立即进入深睡关机；插入充电线时在屏幕中央叠加展示 5 秒 `charge_popup`（竖版动态填充电池加闪电图标），并支持在深睡状态下通过 GPIO5 插电硬件唤醒直接弹出。

---

## 2. 模块分层与多任务并发

### 2.1 系统分层结构

```
	main.c（唤醒早检、外设探测与初始化、开启 DFS 与轻睡）
		│
		▼
	mp_app.c（主状态机：抽干 BLE 队列、处理按键、状态转移、深睡调度）
		├── UI 与排版层：mp_ui.c、mp_hints.c、mp_page.c、mp_font.c、components/text
		├── 存储与索引层：mp_store.c、mp_toc.c、components/storage
		├── 无线与自更新层：mp_ble.c、mp_ota.c、components/recovery
		└── 显示与电源硬件层：components/display、components/e2s_epd、components/power、mp_backlight.c
```

### 2.2 `main/` 11 个源文件职责与边界

| 源文件 | 核心职责 | 禁止跨越的边界 |
|---|---|---|
| `main.c` | 深睡早检、平台外设初始化、按设置条件启动 BLE、配置 DFS 与自动轻睡 | 运行期业务逻辑、文件业务操作 |
| `mp_app.c` | 19 屏状态机、五键归约、BLE 请求分发、刷新原语、OTG 调度与深睡收尾 | 直接操作显存像素点位或旁路底层读取 Flash |
| `mp_ui.c` | 250×122 1 bpp 界面与浮窗渲染、状态栏、列表、阅读正文、统计锁屏页 | 访问 SD 文件、系统 RTC 或按键硬件 |
| `mp_hints.c` | 5 枚 14×14 无框键帽位图、逐屏底栏文案表与水平居中计算 | 维护任何页面状态 |
| `mp_page.c` | 5 行正文折行测量、GB2312 双字节保护、16 深上一页栈与百分比定位 | 像素绘制或刷屏调用 |
| `mp_toc.c` | 中英文章回/Chapter 自动识别、`MTOC` 二进制缓存、4 行窗口读与二分查章 | 在 RAM 中常驻全本章节数组 |
| `mp_store.c` | `/sdcard/mp` 动态扩容目录、书籍、锁屏图、进度、统计、设置与时间快照 | 调用 UI 重绘或直接控制蓝牙 |
| `mp_ble.c` | NimBLE GATT 注册、29 B 主广播、队列收发、主动 MTU 协商与重开 PHY 自愈 | 访问 SD 文件或直接变更屏幕 |
| `mp_backlight.c` | AW2023 I2C 探测与亮度控制、`ESP_PM_NO_LIGHT_SLEEP` 持有及深睡总线关闭 | 跳过芯片在位校验写入 I2C |
| `mp_ota.c` | `0x530000`/`0x540000` 暂存读写、5 重校验、纯 IRAM Mask ROM 覆写第三方槽 | 触碰原厂槽、`otadata`、Bootloader 或原厂字库 |
| `mp_font.c` | Inter 字体、HZK16 与 `Dialog_plain_16` 的位连续绘制及 `MP_Y` 坐标转换 | 改动分页策略 |

### 2.3 任务调度与事件驱动主循环

- **`app` 主任务（8,192 B 主栈）**：全事件驱动模型。每轮循环依次抽干 BLE 请求队列（`mp_ble_req_get`）、消费全部按键事件（`input_get`）、处理延迟的确认键单击、检查 BLE 自动关闭或深睡条件、按需执行渲染提交，随后依据 `app_next_wait_ms()` 精确计算下一次定时事件间隔并在 `ulTaskNotifyTake()` 上睡眠让渡 CPU 进轻睡。阅读时长统计在翻页、锁屏、退出或关机时由 `read_time_flush()` 按单调毫秒差分精准累加，消除了每秒 1 Hz 无效唤醒。
- **NimBLE 宿主任务**：GATT 写入回调仅将数据拷入深度为 48 的 `mp_ble_req_t` 队列并唤醒 `app` 任务（唯一的就地应答例外是 GPIO5 状态查询 `0x42..0x44`）。队列溢出按首条加每 256 条限频报错并回 `ATT INSUFFICIENT_RES`。
- **按键输入任务**：常规空闲期开启 GPIO 低电平硬件中断加 Light Sleep 唤醒，仅在按下与消抖期激活 20 ms 轮询，事件经长度 32 队列入队并即时通知 `app` 任务。
- **显示刷新任务（`components/display/display.c`）**：全异步生产消费模型（`app_fb` 拷贝至 `s_pending`，`display` 任务拷至 `s_work`）。空闲定时 GC 已撤销，无待绘制帧时在 `xSemaphoreTake(s_wake, portMAX_DELAY)` 上永久挂起零唤醒；物理 SPI 刷屏期间持有 `ESP_PM_NO_LIGHT_SLEEP` 锁防止传输断频。

---

## 3. 启动顺序与早检机制

`app_main()`（`main/main.c`）按以下顺序引导并采取单外设非致命降级策略：

| 顺序 | 调用函数 | 目的与故障隔离规则 |
|---|---|---|
| 0 | `mp_app_early_wake_check()` | 最先执行：解除深睡保持与 RTC PAD HOLD；若由插电 EXT1 唤醒直接标定弹窗标志后开机；若由确认键 `○` 唤醒且处于深睡锁屏态，校验持续按住是否满 `MP_WAKE_HOLD_MS`（540 ms，叠加冷启动耗时约 1 秒），未满即松手则直接原样回深睡，防止口袋误触点亮屏幕 |
| 1 | `mp_settings_defaults()`、`mp_stats_defaults()` | 无条件预设 RAM 默认配置（蓝牙开、锁屏 3 分钟），保证即使后续存储损坏，用户依然有蓝牙通道可用 |
| 2 | Core 0 `storage_init()` + `mp_store_init()` ∥ Core 1 `display_init()` + `power_init()` | 并发冷启动初始化：Core 0 挂载内置 SD NAND（深睡首试跳过冗余放电等待）并加载目录/设置/统计（成功后调用 `mp_app_mark_store_ready()` 避免 `mp_app_boot()` 重复读盘）；Core 1 并行完成 BOE/OED 面板唤醒（深睡复用 `RTC_DATA_ATTR` 面板族短复位提速）与首次去极值 ADC 采样，汇合后零冲突进入外设下一步 |
| 3 | `input_init()` | 初始化五颗物理按键与空闲中断唤醒 |
| 4 | `mp_ble_start()` | **仅在 `mp_settings.ble_enabled` 为真时调用**，关蓝牙配置保持射频彻底断电 |
| 5 | `esp_pm_configure()` | 外设初始化全部结束后再启用 CPU 40 到 240 MHz DFS 与自动轻睡 |
| 6 | `mp_app_boot()`、`mp_app_run()` | 依次执行三级时钟恢复（POSIX RTC 优先于 `clock.bin` 优先于默认值）、设置周期页内合并 GC、检查低于 3% 低电门限、探测 AW2023 背光芯片（或复用早检结果）、扫描书库，最后进入永不返回的事件循环 |

---

## 4. 屏幕渲染、栅格与文字管线

### 4.1 视图模型与画布栅格

`mp_ui_state_t`（`main/mp_ui.h`）统一封装公共栏与各页面专有字段：列表 `row[MP_UI_ROW_CAP]` 容量为 5 项（适配书籍信息 5 按钮），`row_count`、`sel` 与 `scroll` 均采用 `uint16_t`（支持最大 2,048 章节索引）；额外提供 `battery_valid`、`bl_level`、`bl_popup` 与 `charge_popup` 状态标志。`mp_ui_render()` 依次绘制清屏、状态栏（视页面开关）、正文区、居中底栏（未设 `hide_hints` 时）、快捷背光浮窗以及充电浮窗（`MP_SCREEN_LOCK` 亦可叠加充电浮窗）。

可见画布坐标系为 `250×122`（`y=0..121`，行跨度 32 B，共 3,904 B，bit 1 表示白色，与原版 Miaopaper 的 128 行高画布用 `MP_Y(y) = y - 6` 换算对齐）：

```
y=0..17    状态栏：left(8,1) 最大 96 px、居中时间或 mid、蓝牙符文(194,2)、电池(214,2)
y=18       1 px 水平分隔线（CLOCK 不画；y=19 留白）
y=19..103  内容区（无底栏消息页扩展至 y=121）
y=104..121 底栏：文字顶 y=105，14×14 键帽 y=106..119，全组水平居中
```

### 4.2 状态栏与列表控件

- **状态栏时间与中段**：`CLOCK`、`TOC`、`JUMP`、`TIME_SET`、`RESTORE` 的 `time_valid=0`；其中 `TOC` 借助 `mid` 居中显示当前章节进度 `%u/%u`，`TIME_SET` 借助 `mid` 居中显示步骤 `1/5` 到 `5/5`。
- **电池与充电标识**：外壳宽 `26×13` 加右侧 `2×5` 正极帽，内腔 `22×9` 按电量比例从左向右填充实心黑芯并居中绘制反色 `5×7` 电量数字；充电时在电池外壳左侧 2 px 间隙处绘制 **6×11 小闪电图标**（`bolt_icon_small`）。
- **自适应设置页与书库列表**：列表每屏显示 4 行（行顶 `20+21i`），选中行使用 `x=6` 起高 20 px 微圆角反色高亮条，总行数大于 4 时在右侧 `x=243` 绘制滚动条。**设置** 页共 7 行（E2S）或 6 行（E2，隐藏 **背光**）：**蓝牙**（26×12 胶囊开关）、**锁屏**（1、2、3 或 5 分钟，默认 3 分钟）、**锁屏展示**（阅读数据或锁屏图）、**背光**（关、1 档、2 档或 3 档）、**时间设置**、**关于** 与 **恢复原厂固件**；无不可选的灰色占位行（存储空间显示已移至 **关于** 页以 `MB` 展示）。

### 4.3 阅读、工具页与锁屏页面特征

- **书籍信息页（`MP_SCREEN_BOOK_INFO`）**：状态栏左侧显示书名，正文首行以 `\t` 三栏均分 `字数`、`进度` 与 `大小`，`y=41` 画分隔点线，下方排布 **5 按钮 2+3 圆角网格**（上排 2 颗 `114×22` 在 `x=8/128, y=47`：目录、跳转；下排 3 颗 `74×22` 在 `x=8/88/168, y=75`：重置进度、返回书库、删除本书；默认选中下标 0 **目录**）。
- **消息与状态图标**：24×20 翻开书本用于 **空书库（`EMPTY`）** 与 **未识别到章节（`TOC_EMPTY`）**；24×20 警告三角用于 **错误页（`ERROR`）**；20×20 圆形感叹号用于 **恢复原厂确认（`RESTORE`）**、**删除确认（`DELETE`）** 与 **未上传锁屏图（`NO_LOCK_IMG`）**；20×20 圆形对勾用于 **设置完成（`TIME_DONE`）**（`y=49`）与 **恢复切换成功**（图标在 `(115,39)`，文案在 `y=65` 与 `y=85`）。
- **三种锁屏展示模式**：
  1. `MP_LOCK_MODE_STATS`（默认）：12×14 迷你锁头与 **已锁定**、上下水平点线与中轴竖点线、`Inter_Num_26` 双栏显示 **阅读分钟** 与 **阅读字数**、底部居中 **长按[○]解锁**；
  2. `MP_LOCK_MODE_IMAGE`：从 4,000 B 位图逐像素裁剪源坐标 `y=6..127` 直接贴合到 `0..121`，不叠加任何文字；
  3. `MP_LOCK_MODE_PROMPT`：纯锁图下短按 `○` 或按其他键弹出 10 秒解锁提示（20×22 锁图标在 `(115,28)`，文字在 `y=58`）。
  无论处于哪种锁屏态，持续按住 `○` 满 2 秒即刻解锁；若锁前位于 `READ`、`BOOK_INFO`、`TOC`、`TOC_EMPTY` 或 `JUMP`，则恢复阅读并强制全刷，否则返回时钟主页。

### 4.4 字体资产与绘制规则

| 枚举或组件 | 对应字体 | 用途说明 |
|---|---|---|
| `MP_STR_UTF8` | `Inter_UI_16`（ASCII）加 `HZK16`（中文） | 所有界面固定文案、设置值、状态标签，基线对齐 |
| `MP_STR_ASCII` | `Dialog_plain_16` | 英文书名、目录英文标题与英文阅读正文（基线 `top+12`，`READER_ASCII_DY=3` 仅属共享 `text_font.c` 的 8×16 字体） |
| `MP_STR_GB2312` | `HZK16`（内嵌 261,696 B） | 中文书名、目录中文标题与中文阅读正文 |
| 大中号数值字库 | `Inter_Num_26` 与 `Inter_Clock_66` | `Inter_Num_26` 用于 `JUMP`、`TIME_SET` 及统计锁屏双栏数字；`Inter_Clock_66` 仅用于 `CLOCK` 大时钟 |

所有比例宽位图统一在 `mp_font.c` 内由 `blit_bits()` 按连续位推进绘制（已修复早期字节步进错位）；`mp_hz_char_color()` 在查无字模时不绘制空心占位框；判定标题编码时只要含任意 `>= 0xA1` 字节即走 GB2312，防止纯英文书名被绘制成全角宽字符。

---

## 5. 电子纸刷新、页内合并 GC 与硬件驱动

### 5.1 异步提交与页内合并 GC 策略

现行 `display.c` 已彻底移除早期 5 s 全刷最小间隔阻塞和 45 s 空闲定时突袭全刷。`mp_app.c` 依据当前屏幕性质通过两条原语一次性提交刷新模式：

```c
// 场景切换（scene_commit）：force_full=1 直接全刷（锁屏、回阅读、开机首帧、错误页、恢复确认页）；
// 其余切入交互微调页（SELECT/SETTINGS/BOOK_INFO/TOC/JUMP/TIME_SET/BACKLIGHT 及 bl_popup）用 PARTIAL，
// 回到常规页用 AUTO。
display_mode_t mode = force_full
	? DISPLAY_MODE_FULL
	: (is_interactive_tune_screen() ? DISPLAY_MODE_PARTIAL : DISPLAY_MODE_AUTO);
display_post(s_fb, mode);

// 屏内动作（page_commit）：翻页、移动光标或微调数值
display_post(s_fb, is_interactive_tune_screen() ? DISPLAY_MODE_PARTIAL : DISPLAY_MODE_AUTO);
```

- **微调页暂缓 GC**：交互微调页面走 `DISPLAY_MODE_PARTIAL`，快速连续按 `◀` 与 `▶` 时仅执行局刷并递增内部局刷计数；若累计已达 `gc_partials`（开机由 `display_set_gc(mp_gc_interval[idx], 0u)` 设为默认 10 次）则仅挂起 `gc_pending`，不在列表微调中突然全刷打断操作。
- **周期页内合并全刷（`why="gc_page"`）**：切回或操作常规页面（如翻页进入新一页、退出设置返回常规页）走 `DISPLAY_MODE_AUTO`，一旦检测到已有 `gc_pending` 或本次恰好达到第 `gc_partials` 次局刷，直接将当次刷新合并升级为一次全刷一步清除残影，避免二次闪烁。
- **双面板族收敛**：`epd.c` 开机根据硬件复位后 GPIO47 电平与 `0x70` ID 分族。BOE 面板支持 1.3 s 全刷与 0.45 s 局刷；OED（JD79653）面板与任何非 BOE 面板统一自动升级为全刷。此外 OED 驱动严格还原原厂 E2 1.3.759 / E2S 1.3.739 序列：逐字节写入 5 张 56 B 完整波形 LUT（含首字节 `0x01` 与 `0x21` 表）、仅写 `0x13` RAM、发 `0x17 0xA5`、按 BUSY_N 低忙高闲做连续 10 ms 严格等待（`wait_oed_idle_ms()`）并在前后发 `0x41 0x07`。
- **硬件深睡断流（`epd_deep_sleep()`）**：进入 Deep Sleep 前 BOE 发送 `0x10 0x01`，OED 发送 `0x41 0x07` 与 `0x07 0xA5`，随后统一释放 SPI3 总线并将 6 根 EPD 控制线重置为浮空输入防止漏电。

---

## 6. 存储、自动章节目录与时间持久化

### 6.1 动态无上限书库与文件布局

固件彻底移除原版 8 本书上限，采用按 `MP_SLOT_CHUNK = 8` 动态扩容的 `/sdcard/mp` 目录（上限 `MP_MAX_SLOTS = 0xFFFE`），仅受内置 SD NAND 剩余空间制约。

| 文件路径 | 结构与校验特征 | 用途 |
|---|---|---|
| `catalog.bin` 与 `.tmp`/`.bak`/`.bad` | 8 B 头（`"BOOK"`，`ver=1`）加 `N × 32 B` 条目（flags、19 B 书名、长度、编码、1024 倍数近似字数）；写更新走 `.tmp`、`fsync`、`.bak`、重命名与损坏改名 `.bad` | 电子书主目录表 |
| `b<slot>.bin` | 原始字节文本（`b0.bin..bN.bin`） | 电子书正文存储（一书一文件） |
| `toc<slot>.bin` | 16 B `"MTOC"` 头（含编码、章数、`book_len` 与正文前 4 KiB CRC-32）加 `N × 36 B` 条目（最大 2,048 章） | 自动章节目录缓存，按 4 行窗口流式读取，不常驻全表进 RAM |
| `progress.bin` | `N × 8 B` 记录 `{0x5A, idx_lo, pos[4], idx_hi, xor}` | 支持 16-bit 槽号的多书阅读字节偏移 |
| `lock.bin` 与 `.tmp`/`.bak` | 4,096 B（4,000 B 1 bpp 像素图加 `0xAA` 标志 `@0x0FF0`） | 4,000-bit 完整性校验原子发布的锁屏图 |
| `font.bin` | 261,696 B（外置上传区） | 仅保留 `0x16..0x19` 协议兼容，渲染始终走内嵌 HZK16 |
| `settings.bin` | 16 B `"MPS1"` 加 6 字段配置与校验（`ble_enabled`、`sleep_timeout_idx`、`epd_partial_enabled`、`gc_interval_idx`、`lock_display`、`backlight_level`） | 用户配置；`sleep_timeout_idx` 索引 `{60, 120, 180, 300}` 默认 2（180 s） |
| `stats.bin` | 16 B `"MPR1"` 加 `read_secs` 与 `read_chars` | 累计阅读时长与非空白字数统计 |
| `clock.bin` 与 `.tmp`/`.bak` | 16 B `"MPC1"` 加 `unix`、`~unix` 反码与异或校验 | 彻底掉电重启时的时间恢复快照 |

说明：阅读器在 `BOOK_INFO` 打开未带 `chars_k` 的旧书（字节数不少于 16 B）时，会根据编码按总字节估算填充展示字数；`mp_store_*` 接口仍沿用返回 `0` 与 `-1` 加静态 `mp_store_error()`，未改造为独立错误码枚举，应用层在调用处将其映射为对应的 BLE 状态码或 **存储错误** 页。

---

## 7. 原生 BLE 升级、电池滤波与深睡保真

### 7.1 原生 BLE 原地自更新（`mp_ota`）

针对已运行 `miaopaper_e2_e2s` 的设备，提供基于 GATT `0x331F` 的 `0x50..0x54` 协议完成原地升级，使老用户无需先恢复原厂固件：

1. **安全暂存**：镜像元数据头写于 `0x530000`（魔数 `"MPOTASTG"`），本体以 64 KiB 对齐写于 `0x540000..0x72FFFF`，写前校验该区域全为 `0xFF` 或归属本引擎，且与分区表零重叠。
2. **5 重硬核预检**：接收完毕触发 `0x53` 时验证总长度一致、整包 SHA-256 匹配、`esp_image_verify` 合法、芯片型号及 `project_name == "miaopaper_e2_e2s"` 一致、以及当前非低电（未充电电量至少 20%）。
3. **纯 IRAM 原子覆写**：预检全部通过后通知 App，随后停止蓝牙、关闭电子纸与背光并卸载 SD，在纯 IRAM 环境中关闭中断、看门狗、另一核以及 CPU I/DCache，直接调用芯片内置 Mask ROM SPI Flash 函数将 `0x540000` 逐 4 KiB 擦写并逐字校验到**当前运行中的第三方槽**，然后无系统软复位启动新版本。

### 7.2 电池防抖滤波、充电中断与全链路 PM 锁

- **去极值采样与 `power_filter` 滤波引擎**：每次 ADC1_CH0（GPIO1）采集 8 点样本去除最大最小值后取均（分压控制由 GPIO45 仅在采样瞬时拉高）；`components/power/power_filter.c` 将滤波状态存入 `RTC_DATA_ATTR` 跨深睡记忆（魔数 `"PWB1"`）。系统自动标定充电器接入导致的 IR 压升（40 到 220 mV，默认 120 mV），并在恒压末段（4,080 到 4,180 mV）线性衰减归零，消除插拔瞬间的电量跳变；带 15 s 极化过渡窗、30 s 最小变化步进（单步限幅正负 2%）以及连续 2 次低于 3% 触发的危急低电快车道。
- **充电插拔中断**：GPIO5 注册硬件反相电平中断与轻睡唤醒加 30 ms 去抖，即时弹出 5 秒 `charge_popup` 并更新状态栏小闪电。
- **射频自愈与 PM 锁矩阵**：蓝牙启停期间持有 `ESP_PM_APB_FREQ_MAX` 与 `ESP_PM_NO_LIGHT_SLEEP`，初始化使用 `esp_phy_modem_init(0)` 保留 84 B PHY 数字寄存器并在停栈后补调 `phy_init_flag()` 修复二次启动丢射频问题。同时，SDMMC 读写持 `sd_noslp` 和 `sd_apb` 并用 `gpio_hold_en(34)` 在自动轻睡期维持供电不掉线；背光亮屏持有 `bl_on`、I2C 持有 `bl_i2c`；上传期间持有 `up_cpu` 与 `up_slp`；ADC 与 EPD 各自持有周期性防轻睡锁。

### 7.3 深睡序列与引脚防倒灌隔离

无论自动锁屏超时深睡（`lock_deep_sleep_enter()`，锁屏无蓝牙宽限 10 s，锁屏期内自动关蓝牙后宽限 2 s）还是低于 3% 低电强制关机（`low_batt_shutdown()`），睡前均按顺序执行以下动作：

1. 刷新保存阅读进度、累计统计与 `/sdcard/mp/clock.bin` 快照，写入 `RTC_DATA_ATTR` 恢复现场字段。
2. 关停 BLE 协议栈（`mp_ble_stop()`），调用 `display_sleep()`（保持电子纸显示）与 `mp_backlight_deep_sleep()`（切断 AW2023 与 I2C 总线），然后卸载 SD 并拉高 GPIO34 断电（`storage_unmount()`）。
3. `sleep_hold_power_pins()` 将 6 根 SDMMC 引脚重置为浮空输入防漏电，并精确锁存分压控制 GPIO45=0 与 SD 电源 GPIO34=1（不调用全局 `gpio_deep_sleep_hold_en()` 避免影响无关外设）。
4. 锁屏深睡等待确认键 `○`（GPIO8）松手防立即自唤醒，随后调用 `esp_sync_timekeeping_timers()` 锚定外部 32.768 kHz 晶振，配置保持 `XTAL32K` 与 `RTC_PERIPH` 上拉，并按当前是否充电配置 EXT1 唤醒掩码（未充电时同时监听 GPIO8 与 GPIO5 充电插入；充电中仅监听 GPIO8 防秒醒循环）后进入 `esp_deep_sleep_start()`。

---

## 8. 主机模拟、全链路回归与验收方式

`firmware/e2_e2s_mp/sim/` 将核心纯 C 与桩隔离后的系统模块直接交叉编译到宿主机执行回归验证，不再使用手工统计的旧运行数据，请直接运行以下命令获取实时检查报告（环境需求与详细覆盖边界见 [BUILD.md](BUILD.md)）：

```sh
cd firmware/e2_e2s_mp
sh sim/run.sh --check
```

该命令固定串行执行四步验证：30 帧 `mp_ui.c` 和 `mp_hints.c` 黄金像素哈希比对、390 个源码字面量 `tools/check_copy.sh` 文案规则检查、开启 GCC ASan 与 UBSan 的 21 个全链路多进程固件回归用例（`sim_fw_regress`，直接编译 `mp_app.c`、`mp_store.c`、`mp_toc.c`、`mp_ota.c`、`recovery.c`、`power_filter.c`），以及 6 个真实电子纸驱动协议用例（`sim_epd_regress`，覆盖 OED 5×56 B LUT 与 BUSY_N 等待序列及 BOE 无回归）。
