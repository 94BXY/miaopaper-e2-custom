# 平台架构、组件能力与硬件边界核查

本文记录 `miaopaper_e2_e2s`（现行工程 `firmware/e2_e2s_mp`，v1.2.2）的 ESP-IDF v6.1.1 平台配置、8 个内聚组件的能力边界、ESP32-S3 硬件引脚约束及主机模拟基线。关联架构与构建文档见 [DESIGN.md](../DESIGN.md)、[PORT_SPEC.md](../PORT_SPEC.md)、[E2S_READER_INVENTORY.md](../E2S_READER_INVENTORY.md) 与 [BUILD.md](../BUILD.md)。

说明：文中引用的原厂逆向与对比材料（如 `refs/Miaopaper`、`firmware/e2s_re`、`hello_paperang` 及 8 MiB 转储样本 `dump/e2s_flash_8mb_r5.bin`）仅存于原始分析工作区，不随本公开仓库分发。

---

## 1. 工程结构与组件收敛状态

早期原型阶段曾将应用层拆分并与独立组件库分离（当时因缺乏 `main/` 源码与独立驱动导致编译链接缺失与部分功能受限）；现行 `miaopaper_e2_e2s` 工程已将全部源码与 8 个本地组件整合进 `firmware/e2_e2s_mp/`，基于 ESP-IDF v6.1.1 构建完整固件镜像（v1.2.2 输出 `build/miaopaper_e2_e2s.bin` 为 980,496 B，槽上限 `0x1F0000`）。

### 1.1 `main` 组件（11 个源码文件）

位于 `firmware/e2_e2s_mp/main/CMakeLists.txt:8-25`：

- 核心应用与状态：`main.c`、`mp_app.c`、`mp_app.h`
- 界面与布局排版：`mp_ui.c`、`mp_ui.h`、`mp_hints.c`、`mp_hints.h`、`mp_page.c`、`mp_page.h`
- 存储、目录与时钟：`mp_store.c`、`mp_store.h`、`mp_toc.c`、`mp_toc.h`
- 字体与背光驱动：`mp_font.c`、`mp_font.h`、`mp_backlight.c`、`mp_backlight.h`（及 `main/fonts/` 下的 SIL OFL 1.1 生成表）
- 蓝牙与原地升级：`mp_ble.c`、`mp_ble.h`、`mp_ota.c`、`mp_ota.h`

### 1.2 本地底层组件（8 个目录）

均内聚在 `firmware/e2_e2s_mp/components/`，各组件的依赖配置已按 IDF v6.1.1 分立驱动名完成对齐：

| 组件 | `REQUIRES` | `PRIV_REQUIRES` / 资源说明 |
|---|---|---|
| `common` | 无 | `esp_timer`；冻结配置 `reader_cfg.h`、板级引脚 `board.h` |
| `display` | `common` | `e2s_epd`、`esp_driver_gpio`、`esp_timer`、`esp_pm`；逻辑帧与刷新策略调度 |
| `e2s_epd` | 无 | `esp_driver_gpio`、`esp_driver_spi`、`esp_timer`；BOE 与 OED 双面板驱动 |
| `input` | `common` | `esp_driver_gpio`、`esp_timer`、`esp_hw_support`；五键去抖、轻睡唤醒与事件队列 |
| `power` | `common` | `esp_adc`、`esp_driver_gpio`、`esp_timer`、`esp_pm`、`esp_hw_support`；ADC 采样、GPIO5 充电检测与红外消抖滤波 |
| `recovery` | 无 | `app_update`、`bootloader_support`、`efuse`、`esp_app_format`、`esp_hw_support`、`spi_flash`；原厂启动槽检校与切换 |
| `storage` | `common` | `fatfs`、`esp_driver_sdmmc`、`sdmmc`、`esp_driver_gpio`、`vfs`、`esp_pm`；SD NAND 挂载与供电门控 |
| `text` | `common`、`display` | 通过 `EMBED_FILES` 内嵌 `hz16_gb2312.bin`（261,696 B）与 `gb2312_map.bin`（29,792 B） |

`firmware/e2_e2s_mp/CMakeLists.txt:12` 通过全局 `add_compile_definitions(READER_KEY_LONG_MS=1000)` 覆盖了 `reader_cfg.h:54-56` 默认的 800 ms 长按判定；因为该定义位于 `project()` 之前，会有效传递至 `input_keys.c` 与全部应用源文件。

---

## 2. ESP-IDF v6.1.1 配置与分区边界

### 2.1 `sdkconfig.defaults` 关键选项

| 配置项 | 当前取值 | 工程作用 |
|---|---|---|
| 闪存与主频 | ESP32-S3，8 MB DIO 80 MHz，无 PSRAM，CPU 240 MHz | 对齐真机内部 Flash 物理规格 |
| RTOS 与栈大小 | 1000 Hz tick，`-Os` 体积优化，主任务栈 `8192` B，任务看门狗 `10` s | 主任务承载 `mp_ui_state_t` 与 `mp_page_t` 等帧结构（`sdkconfig.defaults:13-16`） |
| 分区与文件系统 | `CONFIG_PARTITION_TABLE_CUSTOM=y`（`partitions.csv`）；FATFS 堆长文件名最大 255 | 保持应用构建地址与真机分区一致 |
| 蓝牙 NimBLE 协议栈 | 无 NVS 持久化与无配对绑定；开启 `ROLE_CENTRAL=y` 与 `GATT_CLIENT=y`；`ATT_PREFERRED_MTU=247`；主机任务栈 `6144` B | 开启 Central 与 Client 仅用于在连上不支持主动发 MTU 的 PC 主机时由设备侧主动发起 ATT MTU 协商，系统不执行主动扫描（`sdkconfig.defaults:28-33`） |
| NimBLE 缓冲区（v6 符号名） | `TRANSPORT_ACL_FROM_LL_COUNT=24`、`TRANSPORT_ACL_SIZE=255`、`TRANSPORT_EVT_SIZE=70`、`MSYS_1_BLOCK_COUNT=24` | 对齐 IDF v6 重命名规则，将默认 12 块 `msys_1` 扩为 24 块以承接蓝牙传书流突发窗（`sdkconfig.defaults:39-49`） |
| Wi-Fi 与 PHY | `CONFIG_ESP_PHY_CALIBRATION_AND_DATA_STORAGE=n`、`CONFIG_ESP_WIFI_NVS_ENABLED=n` | 严守不写 `phy_init` 与不污染 NVS 红线 |
| 电源管理与轻睡 | `CONFIG_PM_ENABLE=y`、`FREERTOS_USE_TICKLESS_IDLE=y`（空闲门限 3 tick）、`BT_CTRL_MODEM_SLEEP=n` | 开启 DFS 40 MHz 到 240 MHz 动态调频与 Tickless 自动轻睡；关闭 BLE Modem Sleep 使蓝牙按需开启期间持 `btLS` 锁稳频发包，关闭蓝牙彻底卸载协议栈后立即释放锁恢复自动轻睡 |
| 外部慢时钟 | `CONFIG_RTC_CLK_SRC_EXT_CRYS=y`、`CONFIG_RTC_CLK_CAL_CYCLES=1024` | 对齐原厂 `1.3.739`；经 `mp_clock_hw` 并行预热补锁外部 32.768 kHz 晶振（满足 IDF v6.1.1 `±500 ppm` 校验），确认无晶振板卡切换至抗降压慢走的 `RC_FAST_D256`，并通过 `esp_set_time_from_rtc()` 与单次深睡同步消除漂移跳变 |

### 2.2 硬件分区表（`partitions.csv`）

偏移按原机 8 MiB Flash 转储字节级对齐：

- `nvs`：`0x9000`（大小 `0x6000`）
- `otadata`：`0xF000`（大小 `0x2000`）
- `phy_init`：`0x11000`（大小 `0x1000`）
- `ota_0`：`0x20000`（大小 `0x1F0000`，2,031,616 B）
- `ota_1`：`0x210000`（大小 `0x1F0000`，2,031,616 B）

---

## 3. 历史调研发现与现行代码处置对照

以下对照早先原型审计阶段（含 `main/CMakeLists.txt:5-7` 注解提及的 `P0-1` 等记录）识别出的平台风险，逐项明确其在现行 v1.2.2 固件中的最终归属与留存边界。

| 历史发现项 | 历史问题表现 | 现行 v1.2.2 处置状态与遗留边界 |
|---|---|---|
| **原缺失入口与历史 `P0-1`** | 早期仅有零散原型头，缺少 `main/CMakeLists.txt` 与 `app_main` 入口；若直接链接组件报错 `undefined reference` | **已彻底解决**：`main/CMakeLists.txt` 显式列明全 11 份源文件，`app_main` 位于 `main/main.c`，编译缺失时于配置或链接期即显式失败。 |
| **字体位图打包对齐 (`mp_font.c`)** | `mp_gfx_text()` 原误按 `(w+7)/8` 行对齐步进，导致 Adafruit-GFX 位连续字形横向错位成噪点 | **已修复并替换字库**：`mp_font.c:30-41` 新增 `blit_bits()` 逐位连续读取，且将原来源不明的 UI 字库替换为 SIL OFL 1.1 生成的 `font_ui16.h`、`font_num26.h`、`font_clock.h`；`gfx_adv()` 已按 `last - first` 约束读取且越界按空格推进。保留内置 HZK16 与 `font16.h` 内测资产边界（见第 8 节）。 |
| **传书无长度核对 (`mp_store`)** | `mp_store_write()` 无边界校验，`mp_store_finish()` 直接标记 `DONE` 造成截断文件入库 | **已修复**：`mp_store_begin()` 登记 `s_wdeclared` 声明长，`mp_store_write()` 拒绝越界与空洞写（推进高水位），`mp_store_finish()` 通过 `fstat` 验证真实写入长度一致后才置 `DONE`，不匹配则取消。 |
| **目录非原子替换与覆盖破坏 (`mp_store`)** | 原 `flush_catalog_locked()` 先 `unlink` 后写且读坏直接清零重建 8 槽 | **已修复并扩容**：`flush_catalog_locked()` 按 `.tmp` 加 `fsync` 改名为目录、旧目录移至 `.bak` 的三步切换；`load_catalog_locked()` 遇到无效 `catalog.bin` 先移至 `catalog.bad` 保留现场，再尝试从 `.tmp` 与 `.bak` 恢复；目录结构按 8 槽步进动态扩容至上限 `0xFFFE`。 |
| **目录与辅助文件并发边界 (`mp_store` 与 `storage`)** | 早期锁屏、字库、设置与目录写缺少统一锁保护；且未隔离 `storage_remount()` | **部分收敛，保留明确边界**：`mp_store.c` 现已将目录、锁屏、字库、进度、设置、统计、时钟快照全路径纳回统一递归互斥量保护并加强 `fsync`；`mp_clock_save()` 与锁屏写走 `.tmp` 与 `.bak` 切换。但 **`mp_settings_save()` 与 `mp_stats_save()` 仍为先 `unlink` 后重建写文件**（含 `fsync`，`mp_store.c:1236,1299`）；`mp_store` 全接口仍返回 `0` 与 `-1` 配 `mp_store_error()` 文本，未抽离 `mp_err_t` 枚举；**系统未实现 `mp_store_sync_close()`**，因此应用层严禁在写期私自调用 `storage_remount()`。 |
| **字库双真相与渲染关系 (`mp_store`)** | 早期磁盘标记 `s_hdr[5]` 与 `mp_store_font_ok()` 判断偶有分叉 | **契约维持**：固件正文与标题永远依赖 `text` 组件内嵌的 `hz16_gb2312.bin`，不读取 SD 上的 `/sdcard/mp/font.bin`；保留 `0x16..0x18` 上传接口仅用于维持上游网页端兼容。 |
| **OED (JD79653) 黑屏与 5 s 全刷阻滞 (`e2s_epd` / `display`)** | 早期仅写 `0x13` 缺 5×56 B LUT 使 E2 刷出纯黑屏；`display` 原有 5 s 最小间隔等待与 45 s 空闲全刷会引发按键卡顿或读页突袭刷屏 | **已解决并升级**：`e2s_epd/epd.c` 已注入 OED 5×56 B 波形 LUT 及正确空闲轮询（与 3000 ms BUSY 超时）；`display/display.c` 已取消 5 s 间隔强等与 45 s 空闲后台全刷，改用仅周期计数的页内合并 GC 与无周期唤醒阻塞；新增面板硬件深睡 `epd_deep_sleep()`（BOE `0x10 0x01`，OED `0x41 0x07` + `0x07 0xA5`）并停用未接实物的 `0x40` 温度读取。 |
| **背光硬件与深睡支持 (`mp_backlight` / `power`)** | 原型阶段不认识 AW2023 背光及未接通 ESP32-S3 深睡 | **已解决并加固（应用编排，组件接口保留桩）**：`mp_backlight.c` 实现 I2C `0x45` 探测与 4 档调光，E2 未检测到芯片即自动隐藏菜单并回收 I2C 总线锁；关背光与锁屏/深睡前无条件释放 `i2c_master` 总线并仅在持防轻睡锁时开启总线，异常自愈采用总线重建加软件 GPIO 9-SCL/STOP 解卡并结合 `s_rtc.has_backlight` 跨深睡恢复提示与寄存器实态校验；深睡全流程由 `mp_app.c` 统一编排进 EXT1（`GPIO8` 按住 1 秒解锁唤醒，结合 `GPIO5` 检测变化）加 SDMMC 引脚浮空隔离。`components/power/power_battery.c:426-434` 中的 `power_enter_deep_sleep()` 接口因冻结契约仍直接返回 `ESP_ERR_NOT_SUPPORTED`。 |

---

## 4. 内置 SD NAND 与文件系统布局

经原厂 `1.3.739` 二进制反汇编与转储字符串验证（原厂仅存在 `SD card error` 串，无"请插卡"或 `no card` 串，且原厂将 `/sdcard/bk`、`/sdcard/cache/ota`、音频及字库均存放在此），设备硬件确认配置为焊装在板上的 **内置 SD NAND**，并非可插拔 TF 卡：

1. **物理通道与供电**：SDMMC 4-bit（Slot 1），引脚为 `CLK=11`、`CMD=12`、`D0=13`、`D1=14`、`D2=9`、`D3=10`，开内部上拉，未接卡检测（CD）和写保护（WP）。供电由 `GPIO34` 低电平开启（挂载前拉低至少 50 ms 并稳定 10 ms，期间保持低电平；`sd_mount_once()` 显式将未用到的 `d4..d7` 置 `GPIO_NUM_NC`，避开默认 `d5 = GPIO34` 冲突）。
2. **绝不格式化**：`esp_vfs_fat_sdmmc_mount` 参数固定设置 `format_if_mount_failed = false`。SD 卡分区上可能并存原厂数据（如词库、字库及缓存），若格式错误绝对禁止固件自行格式化，挂载失败仅降级提示并放行蓝牙和恢复原厂通道。
3. **路径分布边界**：
   - `storage_init()` 沿用冻结组件初始化行为，会尽力创建 `/sdcard/books`、`/sdcard/reader`、`/sdcard/reader/state` 与 `/sdcard/reader/tmp`（目录建失败不阻断）。
   - `miaopaper_e2_e2s` 所有读写严格限缩于 **`/sdcard/mp/`**：含目录 `catalog.bin`（配 `.tmp`/`.bak`/`.bad`）、正文 `b<slot>.bin`、目录索引 `toc<slot>.bin`、进度 `progress.bin`、设置 `settings.bin`、统计 `stats.bin`、时间快照 `clock.bin`（配 `.tmp`/`.bak`）、锁图 `lock.bin`（4000 B 图加 `+0x0FF0` 有效标志 `0xAA`，文件长度 4096 B）与兼容字库 `font.bin`。不得修改或删除原厂 `/sdcard/bk/` 或 `/sdcard/cache/` 目录。

---

## 5. 五键输入与显示子系统边界

### 5.1 物理五键实测确认

结合早期逆向推导与后续真机实测验证（[KEYMAP.md](../KEYMAP.md)），五键物理映射固定如下（低电平有效，开启内部上拉）：

- `KEY_PREV` (`◀`)：`GPIO2`
- `KEY_NEXT` (`▶`)：`GPIO6`
- `KEY_FUNC` (`▭`)：`GPIO4`
- `KEY_MENU` (`×`)：`GPIO7`
- `KEY_OK` (`○`)：`GPIO8`

### 5.2 输入驱动时序特征

`input_keys.c` 采用 20 ms 周期轮询加 3 次采样去抖（60 ms 稳定后触发 `KEY_EV_DOWN`），无独立松手事件；轻睡态利用 GPIO 低电平中断即刻唤醒轮询任务并通知 `input_set_wake_cb()` 注册的唤醒回调。`PREV` 与 `NEXT` 在触发 `KEY_EV_LONG`（1000 ms）后每 300 ms 续发 `KEY_EV_REPEAT`；其余三键不产生连发；短按小于 1000 ms 松手触发 `KEY_EV_CLICK`；长按后松手不再触发点击。

队列深度为 32 条：队列满时允许丢弃或合并翻页类事件（计数 `input_dropped`），而非翻页按键事件会抢占翻页事件或重试最多 20 ms 入队（失败记为 `input_lost_critical`）。因此应用按键分发任务不得在事件循环内执行耗时阻塞写操作；工程自测输入应调用线程安全接口 `input_inject(id)`。

### 5.3 显示组件行为特性

1. **逻辑帧规范**：`250 × 122`，1 bpp，行步进 32 B（共 3,904 B），位 `1` 为白、位 `0` 为黑（`gfx_clear(fb, 0)` 生成全白背景，与 `lock.bin` 遵循的 1 为黑转置缓冲格式相反，展示锁屏图需位反转后写入）。
2. **双面板特性与队列语义**：`epd_init()` 通过 `GPIO47` 区分面板族：`0` 为 BOE（支持 454 ms 级局刷与 1,312 ms 级全刷），`1` 为 OED（无可用硬件局刷能力，所有有效帧统一执行约 1.3 s 全刷）。`display_post(fb, mode)` 采用"最新帧覆盖（latest-wins）"策略：连续快速翻页时中间渲染画面可被自动合并丢弃，应用侧状态机页偏移依然完整步进。
3. **无 5 s 周期强阻塞与无后台空闲突袭**：`display_post(fb, DISPLAY_MODE_FULL)` 与 `DISPLAY_MODE_PARTIAL` 均遵循周期合并规则，其中若因微调发生冲突则对局刷做页内暂缓控制；`display_request_full()` 用于确保锁屏与场景切换的必全刷请求不被降级。

---

## 6. 电源监测、深睡与原厂恢复限制

### 6.1 电池 ADC 采样与中断防抖

- **分压链与防错机制**：硬件通道为 `ADC1_CH0 = GPIO1`（12-bit、12 dB 衰减，曲线拟合校准）。驱动运行时以 `adc_oneshot_io_to_channel(GPIO1)` 校验 `unit == 0 && ch == 0`（防止与 `ADC2_CH0 = GPIO11` SD CLK 错位导致总线冲突）。每次采样持有 PM 不睡锁，拉高 `GPIO45` 等待 `120 ms` 稳压后采 8 次、若有效样本数不少于 4 个则去除最大最小值再均分并加倍还原 `Vbat`，最后拉低 `GPIO45` 关断分压电阻以消除漏电。超过 4300 mV 的毛刺读数自动丢弃并沿用历史有效电压。
- **充电状态 GPIO5 与消抖滤波**：`GPIO5` 置内部上拉（可通过构建宏 `-DPOWER_CHARGE_DET_PULLUP=0` 关闭），低电平判定为充电中。配置边沿触发与反相电平轻睡唤醒中断（30 ms 稳定防抖），通过 `power_set_charge_wake_cb()` 即时触发应用层的 5 秒充电浮窗通知；`power_filter` 结合插拔跳变滞后与充电时静态电压补偿消除百分比瞬间虚高跳变，结果暂存 `RTC_DATA_ATTR` 跨深睡连续生效。
- **低电保护**：保留 `power_low_warn()`（低于 5% 触发，高于 7% 恢复）与 `power_low_critical()`（低于 2% 触发，高于 5% 恢复）迟滞；应用层另在 `mp_app.c` 设有 3%（或临界电压）自动强制进入低电保护深睡流程。主任务每秒调用 `power_tick()`，每 60 s 执行一次采样（阻塞耗时约 120 ms 以上），因此应将按键扫描交由 `input` 独立高优任务执行而不受主循环采样卡顿影响。

### 6.2 轻睡与深睡硬件编排边界

真机深睡不再受限于早期原型状态，已通过如下软硬件协同路径打通并交付使用：

1. 进入深睡前保存时钟快照与阅读进度、刷清锁屏图全刷、关闭 BLE（若开启）、调用 `epd_deep_sleep()` 将屏幕切入物理睡眠并释放 SPI3 使其 6 条显示信号浮空、卸载 SD 卡卷并拉高 `GPIO34` 给 SD NAND 断电且将 SDMMC 6 线设为悬空高阻。
2. EXT1 唤醒配置：未充电时同时监听 `GPIO8` 与 `GPIO5` 任意高低电平事件，充电状态下仅监听 `GPIO8`，按住 `GPIO8`（`○`）完成唤醒（`mp_app_early_wake_check()` 在开机最前 `240 ms` 窗口检核按键保持时长，叠加 512 周期冷启动耗时共约 `0.62~0.72` 秒，短按误触立刻回睡，并将时钟锁定与按需蓝牙启栈放到首帧全刷之后并行重叠）。

### 6.3 原厂切换安全约束 (`recovery`)

`recovery_stock_probe()` 与 `recovery_stock_commit()` 是本工程唯一可写 `otadata` 分区的接口，必须严格满足：

- 目标另一 OTA 槽必须存在有效原厂镜像（`0xE9` 魔数、完整性与尾部 SHA-256 校验通过、描述名匹配 `paperang_e2`）。
- 运行前检查并拒绝以下情形：调试器 JTAG 连接、开启 Secure Boot、Flash Encryption、Anti-Rollback（编译期已禁止回滚选项），以及分区表与双槽布局不符。
- 仅擦除并写入**未持有最高有效序号**的那个 4 KB `otadata` 扇区，保留一份可用历史槽位作后备回退；提交前需确定 `display_ready()` 正常且确认界面已切实推送到屏幕后再允许确认生效。

---

## 7. 原生蓝牙 OTA 与安全红线

### 7.1 蓝牙重开自愈与原生 OTA 路径

针对早先观察到的"在设置页关闭蓝牙后重新打开无法再被扫描或连接"问题，`mp_ble_stop()` 在退出蓝牙前补齐主机与控制器完整关断序列；重新启用时在 `ble_stack_init()` 中先后调用 `esp_phy_modem_init(0)` 强制清除内部引用计数残余，确保 `esp_bt_controller_init()` 正常触发 `phy_init_flag()` 刷新射频校准态。

蓝牙原生原地 OTA 复用特征 `0x331F` 的 `0x50..0x54` 指令：将新固件先分段流式写入当前空闲的备用 OTA 分区并校验完整镜像头部、段结构与芯片类型；随后向 Flash 绝对高址无占用区 `0x530000` 或 `0x540000` 暂存双份互为镜像的 `otadata` 目标态映像，通过带 `IRAM_ATTR` 修饰的无 Cache 停机写路径覆写 `otadata` 扇区，完成切槽重启。

### 7.2 不可逾越的系统红线

1. **只写应用分区与安全暂存区**：固件正常写入仅限 `ota_0 (0x20000)` 与 `ota_1 (0x210000)` 槽位及原生 OTA 暂存区 `0x530000`/`0x540000`；严禁任何写向 Bootloader (`0x0`)、分区表 (`0x8000`)、NVS (`0x9000`)、PHY 参数 (`0x11000`) 与原厂字库区 (`0x480000..0x528884`) 的操作。
2. **严禁使用 `idf.py flash`**：构建产出仅为 `app-only` 镜像，一键烧录或擦除会直接损毁设备原厂引导分区及出厂设备信息。
3. **保护设备唯一身份**：禁止读取及在广播、特征名或日志中暴露 NVS 内的序列号、配对密钥与真实原厂蓝牙 MAC 地址。广播统一固定使用 `MPP_E2S`。
4. **切槽单向与不可中断原则**：写 `otadata` 仅限 `recovery_stock_commit()` 与原生蓝牙 OTA 校验末尾原子执行；挂载存储失败或蓝牙初始化失败均不得阻断设备正常界面初始化。

---

## 8. 主机无硬件测试体系与字库资产边界

### 8.1 自动化回归与模拟检查

`firmware/e2_e2s_mp/sim/` 基于标准 GCC 与自建硬件模拟层（`sim_hal.c`、`sim_store.c`、`sim_text.c`）可完整运行现行 `main/` 与核心驱动代码，无需物理开发板即可执行闭环验证。运行 `cd firmware/e2_e2s_mp && sh sim/run.sh --check` 覆盖以下四级校验：

1. **全界面渲染与文本像素校验**（30 帧）：生成主菜单、设置、目录、背光弹窗、充电弹窗、恢复确认及各类锁屏界面 PNG（输出至 `sim/out/`）与合图，并与基线像素严格比对。
2. **全代码字符串抽取检查**（`tools/check_copy.sh`）：提取 11 份应用源码内全部 390 处用户可见字面量，自动校验禁用词汇与字库缺字情况。
3. **固件全链路回归**（`sim_fw_regress.c`，21 组用例 `T01a..T18`）：直接链接 `mp_app.c`、`mp_ui.c`、`mp_ble.c`、`mp_store.c`、`mp_toc.c`、`mp_page.c` 与 `mp_hints.c`，覆盖动态扩容书库上传写校验、目录索引、OTA 切槽逻辑、深睡与 2 秒早醒校验、GPIO5 防抖中断及三级时钟断电恢复策略。
4. **EPD 底层时序回归**（`sim_epd_regress.c`，6 组用例 `E1..E6`）：在 SPI 总线桩层模拟 BOE 与 OED 双面板信号，验证 OED 5×56 B 波形注入、深睡指令序列与总线浮空保护。

### 8.2 字库合规与分发说明

- **可公开分发的 UI 字体**：`main/fonts/font_ui16.h`、`font_num26.h` 与 `font_clock.h` 均通过 `tools/gen_ui_font.py` 基于 **Inter (SIL OFL 1.1)** 自动光栅化生成，允许自由编译与随工程分发。
- **仅限内部构建的中文与兼容点阵资产**：`components/text/assets/hz16_gb2312.bin`（SHA-256 `675f3d39c67ec4d9b7192b581fd589ab8367bac2d89a90f59695c4383d54602d`）与来源文件 `HZK16_87.bin` 逐字节一致，及旧表 `main/fonts/font16.h`（尽管多数未再参与编译）本身均缺少明确开源授权文件。**公开对外构建发行包之前**，必须使用允许再分发的 TTF（如 OFL-1.1 或 Apache-2.0）重新生成 `hz16_gb2312.bin`（参考 `components/text/assets/NOTICE.md`）。`gb2312_map.bin`（SHA-256 `2f6a86312594565f764888dd46f59a58985e5b1769808fe3633f177b44da95b2`）仅为码表映射数据，可随包分发。

---

## 9. 需在真机重点观测的风险项

1. **GPIO5 内部上拉与硬件适配**：不同版本主板的外部充电口分压电路可能存在差异，首台新批次样机应验证充电与断开状态下电平是否符合预期的 `LOW=charging`。
2. **外部 32.768 kHz 晶振实装覆盖率与自适应兜底**：启动阶段 `mp_clock_hw_kick_xtal32k()` 与 `mp_clock_hw_finalize_slow_clk()` 先尝试在并行初始化后补锁 32.768 kHz 外部晶振（避免冷起振慢于启动窗被 IDF v6.1.1 `±500 ppm` 校验误退回内部 `RC_SLOW`）；若主板确认未焊外部晶振，固件自动切换至休眠保持稳压的 `RC_FAST_D256`（由 `s_rtc.no_xtal32k` 跨深睡保持并在误触重睡前经 `mp_clock_hw_ensure_rc_fast_for_sleep()` 维持）并结合 `clock.bin` 快照兜底，避免内部 `RC_SLOW` 在轻/深睡降压后出现每小时数分钟慢走；其长期基准精度仍取决于内部 `RC_FAST` 出厂温漂，低于外置石英晶振板卡。
3. **跨固件 SD 卡存储共享**：在原厂固件与本固件来回切换使用时，各自读写不同前缀子目录（原厂用 `/sdcard/bk` 与 `/sdcard/cache`，本固件仅限 `/sdcard/mp`），应避免将整张 SD NAND 空间写满影响另一套系统正常运行。
4. **主机模拟的物理边界**：SPI 真实电平延时、`adc_cali` 实测分压曲线及真实蓝牙无线抗干扰表现仅能以实机测量结果为准，主机桩回归仅保障逻辑、状态机及命令序列正确性。
