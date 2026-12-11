# 核心移植契约与规范索引

本文档沉淀固件 `miaopaper_e2_e2s`（路径 `firmware/e2_e2s_mp`，基于 ESP-IDF v6.1.1、ESP32-S3 与 250×122 电子纸，适配 Paperang E2 和 Paperang E2S）在跨平台移植与模块演化过程中保持不变的核心契约与权威文档索引。

## 1. 权威文档单一真源索引

涉及具体专题的细则，以对应专职文档为准：

| 专题领域 | 单一真源文档 | 覆盖内容 |
|---|---|---|
| 系统架构与子系统 | [DESIGN.md](DESIGN.md) | 任务模型、启动顺序、刷新与页内合并 GC、深睡隔离、电池滤波、OTA 原理 |
| 屏显文案与版式 | [COPY_DECK.md](COPY_DECK.md) | 禁止词表、白名单、19 屏与 2 浮窗逐字文案及底栏居中精确像素宽 |
| 按键与交互行为 | [KEYMAP.md](KEYMAP.md) | 五键 GPIO 映射、350 ms 多击门、逐屏键位矩阵、1 秒长按解锁与恢复护栏 |
| BLE 与 OTA 协议 | [PROTOCOL.md](PROTOCOL.md) | GATT 服务、300 ms 主广播、`0x10..0x44`/`0xDD`、动态槽扩展与 `0x50..0x54` OTA |
| 构建、刷入与验证 | [BUILD.md](BUILD.md) | 固件和 Android App 构建、蓝牙刷入流程、串口安全红线与 `sim/run.sh --check` |
| 历史调研与逆向 | [FLASH_DUMP_FINDINGS.md](FLASH_DUMP_FINDINGS.md)、[E2_VS_E2S_FIRMWARE_DIFF.md](E2_VS_E2S_FIRMWARE_DIFF.md) | 8 MiB Flash 分区测绘、E2 与 E2S 二进制对比与 E2 黑屏排查实录 |

---

## 2. 系统安全边界与只读红线

以下五项边界在所有版本中必须严格遵守，优先级高于界面与性能调整：

1. **绝不覆盖底层和原厂固定区**：代码禁止写入或擦除 Bootloader（`0x000000`）、真机分区表（`0x008000`）、原厂 NVS（`0x009000`）、`phy_init`（`0x011000`）、原厂内置字库（`0x480000..0x528884`）以及存放官方原厂固件的 App 分区槽。
2. **`otadata` 与原地 OTA 隔离**：`recovery_stock_commit()`（`components/recovery`）是唯一允许修改 `otadata` 的模块，且仅在二次确认页真实上屏、输入队列抽干且收到新的确认键按下加长按事件后切换至已通过校验的原厂槽。原生蓝牙自更新（`main/mp_ota.c`）仅使用 `0x530000` 与 `0x540000` 空白暂存区，经 5 重校验后在纯 IRAM 关 Cache 环境中覆写当前运行的第三方槽。
3. **存储写入范围隔离**：`mp_store` 与 `mp_toc` 仅写入 `/sdcard/mp` 目录，不格式化 SD NAND，不写入 `/sdcard/books` 或 `/sdcard/reader`。当存储挂载或初始化失败时，应用必须保持蓝牙和按键响应并显示 **存储错误** 页，允许通过设置恢复原厂固件，同时绝不使用 `插卡`、`SD卡`、`内存卡` 等无卡槽设备不符用语。
4. **隐私与匿名广播**：广播设备名固定为 `MPP_E2S`，Service Data 中 6 字节 MAC 字段全填 `0`；日志、屏幕和 GATT 均不泄漏真实 MAC、SN、efuse 或 NVS 授权内容。
5. **屏显禁出现内部英文键名**：屏幕上只出现五枚无框 14×14 键帽符号 `◀`、`▶`、`▭`、`○` 和 `×`，禁止在可见 UI 字符串中出现 `MENU`、`OK`、`FUNC`、`PREV`、`NEXT`、`F`、`L`、`R`、"快刷"或"全刷"。

---

## 3. 分页引擎字节级契约（`main/mp_page.h` / `mp_page.c`）

电子书分页边界是设备端与客户端协议对齐的基础（客户端书库进度、跳转和"上一页"反推依赖同一算式），任何渲染调整均不得改变字节分页规则：

### 3.1 冻结常量与换算

| 常量 | 值 | 说明 |
|---|---|---|
| `MP_READ_LINES` | 5 | 阅读页固定正文行数 |
| `MP_READ_BUF` | 80 | 单行最多读取源文件字节数 |
| `MP_MAX_LINE_W` | 246 | 行宽像素上限（逻辑宽 250 减去左右各 2 px 边距） |
| `MP_LINE_H` | 18 | 本工程固定阅读行距（不同于原版 ASCII 19 px，但不改变页边界与字节偏移） |
| `MP_ASCII_MIN_W` | 6 | `Dialog_plain_16` 空格宽；ASCII 越界字节（`< 0x20` 或 `> 0x7E`）一律按此宽计算 |
| `MP_PAGE_BACK_MAX` / `WIN_BYTES` | 400 / 480 | 上一页纯布局反推回溯窗口大小 |
| `MP_PAGE_HIST_DEPTH` | 16 | 会话内上一页历史栈深度 |
| `MP_Y(y)` | `(y) - 6` | 原版 250×128 画布坐标系转换至 E2S 250×122 逻辑帧坐标系（`mp_ui.h` 常量已位于可见坐标系，不再相减） |

### 3.2 断行与页边界规则

1. **ASCII 断行（`mp_lb_ascii`）**：跳过 `\r`，遇到 `\n` 立即包含该字节返回；`< 0x20` 或 `> 0x7E` 替换为 6 px 空格参与测量；累加 `Dialog_plain_16` 的 `xAdvance`，超出 246 px 时回退至最后一个空格之后，全行无空格则硬断。
2. **GB2312 断行（`mp_lb_gb2312`）**：跳过 `\r`，遇到 `\n` 立即返回；`hi >= 0xA1 && lo >= 0xA1` 的双字节汉字与其余单字节（全角 ASCII 路径）统一按 16 px 计宽，超出 246 px 立即返回当前偏移，不回退。严禁擅自加入首行缩进、避头尾或连字符处理。
3. **翻页与进度一致性**：`mp_page_measure()` 返回当前页 `lines`（0 表示读取失败并由 `mp_app` 转入错误页，不得死循环）、`next` 与 `at_end`（`next >= len`）。正向翻页进历史栈，栈空时 `mp_page_prev_start()` 在 `[max(0, S-400), S+min(80, len-S))` 窗口内从小到大查找页尾恰好等于 `S` 的起点（无匹配则退回包含字节 `S-1` 的页）。进度百分比在 `at_end` 为真时强制返回 100%，其余用 64 位整数四舍五入至 `0..100`。

---

## 4. 字体编码、绘制与渲染契约（`main/mp_font.h` / `mp_ui.h`）

| 编码或字体 | 数据源与特性 | 允许用途与边界 |
|---|---|---|
| `Inter_UI_16`（SIL OFL 1.1） | 界面比例宽 ASCII | 仅用于 `MP_STR_UTF8` 固定界面文本与设置值中的 ASCII，禁止用于阅读正文 |
| `HZK16`（内嵌 261,696 B） | `components/text` 内嵌 | 用于 `MP_STR_UTF8` 中文界面、GB2312 书名目录及正文；内部使用资产，公开发行前须用开源字库重建 |
| `Dialog_plain_16` | Adafruit GFX 比例宽 ASCII | 仅用于 `MP_STR_ASCII` 英文书名、英文目录与阅读正文（基线 `top + 12`） |
| `Inter_Num_26` 与 `Inter_Clock_66`（SIL OFL 1.1） | 大中号数值 | `Inter_Num_26` 用于跳转到、时间向导与统计锁屏数字；`Inter_Clock_66` 仅用于时钟主页大时钟 |

绘制硬约束：

- **位连续展开**：比例宽位图统一由 `mp_font.c` 内部静态函数 `blit_bits()` 按连续位流读取（每 8 bit 推进 1 B），不可改用按行对齐的 `gfx_blit1()` stride 参数；跨界 ASCII 宽度统一由 `mp_font.c` 内静态 `gfx_adv()`（与 `mp_page.c` 的 `mp_ascii_adv()` 同口径）按空格 6 px 处理。
- **缺字不画占位框**：`mp_hz_char_color()` 在 HZK16 查无字模时只前进 16 px 而跳过绘制，避免全角空格显示成方框。
- **书名编码判定**：`mp_app.c` 内的 `title_enc()` 扫描目录标题原始字节，含任意 `>= 0xA1` 字节时走 `MP_STR_GB2312`，纯 ASCII 书名必须走 `MP_STR_ASCII`，防止字母被画成全角宽度。
- **锁屏图像素映射**：4,000 B 源图为 250×128 布局，bit 1 为黑；渲染时从源行 `y=6..127` 直接映射至 `0..121` 传入 `gfx_px(..., 1)`（不可反相，不叠加文字或白条）。

---

## 5. `/sdcard/mp/` 持久化布局契约（`main/mp_store.h` / `mp_toc.h`）

存储模块在主机模拟器中支持通过 `-DMP_DIR=...` 重定向，所有写入共享同一递归互斥锁，严禁调用会覆盖数据的自动格式化。

| 文件路径 | 布局与容错要求 |
|---|---|
| `catalog.bin` 与 `.tmp`/`.bak`/`.bad` | 8 B 头（`"BOOK"`，`ver=1`，`font_inst` 占位写 1）加按 `MP_SLOT_CHUNK = 8` 动态扩容的 `N × 32 B` 条目（上限 `MP_MAX_SLOTS = 0xFFFE`）；条目含 `flags`（`0xFF` 空、`0xFE` 上传中、`0xFC` 完成、`0x00` 已删）、19 B 书名（截断不切半个双字节）、恒 0 的 `start`、`len`（LE32）、`enc`、`chars_k`（LE16）；原子替换顺序固定写 `.tmp`、`fsync`、旧改 `.bak`、`rename` 并 `fsync` 目录，损坏先改 `.bad` 再回滚 |
| `b<slot>.bin` | 电子书原始字节文件；上传校验连续写满 `written == declared` 且 `fstat().st_size == declared` 方可置完成；打开取 `min(declared, st_size)`，小于 16 B 拒开 |
| `toc<slot>.bin` | 16 B `"MTOC"` 头（编码、章数、`book_len`、前 4 KiB 正文 CRC-32）加最多 2,048 条 `36 B` 章节偏移与标题 |
| `progress.bin` | `N × 8 B` 记录 `{0x5A, idx_lo, pos[4] LE, idx_hi, xor}`，支持 16-bit 槽号；读取前夹紧至 `[0, book_len]`；翻页仅改 RAM，退出、关书、锁屏、重启前或空闲 2 s 才落盘 |
| `lock.bin` 与 `.tmp`/`.bak` | 4,096 B（4,000 B 图加 `0xAA` 标志 `@0x0FF0`）；4,000-bit 接收位图收齐且 `fsync` 完成后方写标志并原子替换 |
| `font.bin` | 261,696 B 上传字库，仅维持 `0x16..0x19` 协议兼容，实际渲染总由内嵌 HZK16 保证可用 |
| `settings.bin` | 16 B `"MPS1"` 加 6 字段（`ble_enabled`、`sleep_timeout_idx`、`epd_partial_enabled`、`gc_interval_idx`、`lock_display`、`backlight_level`）与 XOR；`sleep_timeout_idx` 对应 `{60, 120, 180, 300}` s 默认 `2`（180 s） |
| `stats.bin` | 16 B `"MPR1"` 加 `read_secs` 与 `read_chars`，基于单调毫秒差分累加阅读时长 |
| `clock.bin` 与 `.tmp`/`.bak` | 16 B `"MPC1"` 加 `unix`、`~unix` 与 XOR，供彻底断电重启恢复墙钟 |

注：`mp_store.h` 保持 `0` 与 `-1` 返回值加 `mp_store_error()`，未引入独立 `mp_err_t` 枚举；存储剩余空间由 `mp_app.c` 私有 `store_space()` 调用 `esp_vfs_fat_info("/sdcard")` 供 **关于** 页与 `0x10` 上传预检共用。

---

## 6. 源码模块所有权、启动顺序与验证门槛

- **源文件与组件**：`firmware/e2_e2s_mp/main/CMakeLists.txt` 显式列出 11 个源文件（`main.c`、`mp_app.c`、`mp_ui.c`、`mp_hints.c`、`mp_page.c`、`mp_ble.c`、`mp_store.c`、`mp_font.c`、`mp_backlight.c`、`mp_ota.c`、`mp_toc.c`），全部依赖均收敛至本工程 `components/` 下的 8 个本地内聚组件（`common`、`text`、`display`、`storage`、`input`、`power`、`recovery`、`e2s_epd`），不依赖任何外部组件仓库。
- **真实启动序列（`main.c`）**：
  1. `mp_app_early_wake_check()`（先清深睡 PAD 保持并过滤误触或处理插电唤醒）；
  2. `mp_settings_defaults()` 与 `mp_stats_defaults()`；
  3. `power_init()` 与 `storage_init()`（挂载成功时接着调 `mp_store_init()`）；
  4. `display_init()` 与 `input_init()`；
  5. 仅当 `mp_settings.ble_enabled` 为真时调用 `mp_ble_start()`；
  6. `esp_pm_configure()`（启用 40 到 240 MHz DFS 与轻睡），最后依次执行 `mp_app_boot()` 与 `mp_app_run()`。
- **合并验收门槛**：每次改动后须运行以下命令确认全套验证零回归：
  ```sh
  cd firmware/e2_e2s_mp
  sh sim/run.sh --check
  ```
  预期全部通过：**30 帧** UI 黄金哈希校验、**390 条**文案检查（11 个文件）、**21 个** ASan/UBSan 全链路固件回归用例（`sim_fw_regress`）以及 **6 个**真实 EPD 驱动协议回归用例（`sim_epd_regress`）。
