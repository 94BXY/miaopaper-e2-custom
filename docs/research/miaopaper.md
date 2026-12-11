# Miaopaper 行为与协议历史基线（Telink 原版静态考据）

本文记录原版 Telink Miaopaper 固件与网页控制台 `MiaoPaper.html` 的静态契约，用于追溯协议兼容边界与核心算法来源。本契约基于原工作区参考仓库 `refs/Miaopaper`（Git 提交 `1ef51c01778651030b012840149e84e55307cdc9`，日期 `2026-08-27`，提交标题 `ebook: unlock/scene changes always full-refresh`，参考仓库不随本公开仓库分发）只读源码梳理而成，未在 Telink 原机编译或实测。

现行 `miaopaper_e2_e2s` 固件（v1.2.2）的协议实现、按键交互与系统设计以 [PROTOCOL.md](../PROTOCOL.md)、[KEYMAP.md](../KEYMAP.md) 和 [DESIGN.md](../DESIGN.md) 为准。本文第 10 节附有原版契约与现行固件实现的逐项对照。

本文对源码位置采用以下约定：`Firmware/src/xxx.c:NN` 指原版参考仓库内对应文件与行号；`web(MiaoPaper.html):NN` 指原版网页控制端对应行号。文中所有字节格式、状态迁移与分页算法均以原版代码静态阅读为准；像素坐标仅作结构占位参考。

原版实现与早期认知有三处重要差异：

1. 正文行高并非统一 18 px：GB2312 模式为 18 px，ASCII 模式为 19 px（`ebook.h:92-93`）。
2. 目录条目中标题字段分配 20 字节，但写入逻辑最多写入 19 字节并保留末尾 `0x00`（`ebook.h:38`、`ebook.c:107`、`ebook.c:432`）。
3. 删书操作并不写入 `EB_FLAG_DELETED (0x00)` 标记：搜索原版 `Firmware/src/*.c` 与 `Firmware/src/*.h` 可知该宏仅在 `ebook.h:51` 定义而从未写入；实际删书直接整扇区重写并丢弃目标槽位，使槽位恢复为 `EMPTY (0xFF)`（`ebook.h:48-51`、`ebook.c:244-278`）。

---

## 1. 模式状态机

### 1.1 状态与全局变量

| 符号 | 定义 | 说明 |
|---|---|---|
| `eb_mode_t` | `CLOCK=0, SELECT, READ, LOCK, SETTINGS, ABOUT, DEBUG` | `ebook.h:103-111`（`DEBUG` 由 BLE 进入，按键不可达） |
| `eb_mode` | 全局状态变量，初值 `EB_MODE_CLOCK` | `ebook.c:37` |
| `eb_prev_mode` | 全局记录变量，初值 `EB_MODE_CLOCK` | `ebook.c:41`，仅在进入 `LOCK` 时写入 |
| `eb_selected` | `SELECT` 列表光标 | `ebook.c:38` |
| `eb_set_selected` | `SETTINGS` 列表光标（文件内静态变量） | `ebook.c:1191` |
| `ebook_state` | 包含 `active`、`book_idx`、`char_pos`、`prev_char_pos`、`book_start`、`book_len`、`encoding` | `ebook.h:113-121`、`ebook.c:35` |
| `render_pending` | 文件内静态变量，渲染遇 EPD 忙阻塞时置位 | `ebook.c:45` |

原版设备上电恒定进入 `CLOCK`，不会自动恢复阅读；初始化仅将上次书号与偏移载入 `ebook_state`，并将 `settings.ebook_active` 清 0（`ebook.c:525-549`，关键行 `ebook.c:538-548`）。

### 1.2 状态迁移表

| 起点 | 触发事件 | 终点 | 源码依据 |
|---|---|---|---|
| 上电 | `ebook_init()` | `CLOCK` | `ebook.c:548` |
| `CLOCK` | L 单击 | `SETTINGS` | `ebook_buttons.c:83`、`ebook.c:1257-1264` |
| `CLOCK` | L 长按（1 s） | `SETTINGS` | `ebook_buttons.c:134-135` |
| `CLOCK` | R 单击 | `SELECT` | `ebook_buttons.c:92`、`ebook.c:1108-1116`（含 `eb_mode != CLOCK` 守卫） |
| `CLOCK` | R 长按 | `SELECT` | `ebook_buttons.c:120-122`、`ebook.c:1120-1124` |
| `CLOCK` | F 长按 | `LOCK` | `ebook_buttons.c:123-129`、`ebook.c:978-1004` |
| `CLOCK` | 空闲超时且 BLE 未连接 | `LOCK`（自动锁屏） | `app.c:190-208` |
| `SELECT` | F 单击且光标小于书数 | `READ` | `ebook.c:1137-1144`、`ebook_open()` `ebook.c:551-588` |
| `SELECT` | F 单击且光标等于书数（"Back to Clock"） | `CLOCK` | `ebook.c:1145-1150` |
| `SELECT` | R 长按 | `CLOCK` | `ebook.c:1125-1129` |
| `SELECT` | L 或 R 单击 | 光标加减 1 并越界环绕 | `ebook.c:1153-1183` |
| `READ` | R 长按 | `CLOCK`（保存阅读进度） | `ebook.c:1130-1133`、`ebook.c:599-612` |
| `READ` | F 单击或 R 单击 | 下一页 | `ebook_buttons.c:64`、`ebook_buttons.c:91` |
| `READ` | L 单击或 F 双击 | 上一页 | `ebook_buttons.c:82`、`ebook_buttons.c:67-70` |
| `SETTINGS` | L 长按 | `CLOCK` | `ebook_buttons.c:136-137`、`ebook.c:1266-1272` |
| `SETTINGS` | 光标在 Exit 且 F 单击 | `CLOCK` | `ebook.c:1331-1332` |
| `SETTINGS` | 光标在 About 且 F 单击 | `ABOUT` | `ebook.c:1328-1329`、`ebook.c:1426-1432` |
| `SETTINGS` | L 或 R 单击 | 光标加减 1 并越界环绕 | `ebook.c:1274-1300` |
| `ABOUT` | F 单击 | `SETTINGS` | `ebook.c:63`、`ebook.c:1434-1439` |
| `ABOUT` | L 或 R 单击 | 切换 `about_page`（0 与 1 互换） | `ebook.c:1413-1424` |
| `LOCK` | F 单击或 F 长按 | 解锁（见 1.4 节） | `ebook_buttons.c:60`、`ebook_buttons.c:125-127` |
| 任意模式（除 `LOCK`） | F 长按 | 进入 `LOCK` | `ebook_buttons.c:123-129`（`ebook_handle_lock` 无模式守卫） |
| `DEBUG` | BLE `0x40` 或 `0x41` | 进入 `DEBUG` 或回退 `CLOCK` | `ebook_ble.c:730`、`ebook_ble.c:751-752` |

### 1.3 进出条件规范

- **`CLOCK`**：上电、`SELECT` 选返回、`SELECT` 长按 R、`READ` 长按 R、`SETTINGS` 退出或解锁兜底时进入。触发退出路径包括 L 短按或长按进 `SETTINGS`、R 短按或长按进 `SELECT`、F 长按进 `LOCK` 或空闲超时。主循环每轮调用 `epd_update()`，仅当 `update_time_scene()` 检测到分钟变化才真正重绘（`app.c:97-104`、`epd.c:393-419`）。
- **`SELECT`**：入口函数强制检查 `if (eb_mode != EB_MODE_CLOCK) return;`（`ebook.c:1110`），这是六个交互模式中唯一带入口守卫的状态。列表按槽号升序拼接处于 `DONE` 状态的书籍，末尾追加合成项 `Back to Clock`，总条目数为书数加 1（`ebook.c:1051-1067`）。可视 4 行，滚动偏移取 `clamp(sel, 0, total - 4)`（`ebook.c:1066-1072`）。
- **`READ`**：由 `ebook_open(idx)` 进入（接收蓝牙 `0x20` 或列表选中确认）。打开流程依次读目录、置 `active=1`、从进度环加载 `char_pos`、调用 `eb_hist_reset()`、落盘设置并立即重绘（`ebook.c:551-588`）。退出路径包括 R 长按存进度回 `CLOCK`、F 长按进 `LOCK`（`ebook_state` 保持 active）或 BLE `0x21`（执行 `ebook_close()` 回 `CLOCK` 并强制全刷，`ebook.c:590-596`）。阅读态无二级菜单。
- **`SETTINGS`**：从 `CLOCK` 按 L 或从 `ABOUT` 按 F 进入，通过 L 长按或选 `Exit` 返回 `CLOCK`，或长按 F 进入 `LOCK`。共 6 项，可视 4 行，滚动算法为 `clamp(sel, 0, 6 - 4)`（`ebook.c:1190`、`ebook.c:1209-1212`）。
- **`ABOUT`**：在 `SETTINGS` 第 5 项（索引 4）按 F 进入。第 0 页显示产品名、固件版本、编译日期与时间；第 1 页显示作者、邮箱、Bilibili 与 GitHub 信息及 4000 B 覆盖缓存头像位图 `avatar_obd_buf`（`ebook.c:1349-1410`）。
- **`LOCK`**：由 F 长按或未连接 BLE 时空闲超时进入，具体渲染见 2.7 节，恢复规则见 1.4 节。
- **`DEBUG`**：仅由 BLE `0x40` 进入、`0x41` 退出；直接改写 `eb_mode` 而不写入 `eb_prev_mode`（`ebook_ble.c:730`、`ebook_ble.c:751`）。该模式下所有按键事件均被忽略。

### 1.4 锁屏恢复语义

1. `eb_prev_mode` 仅在 `ebook_handle_lock()` 中记录（`ebook.c:983`），且优先清除 `epd_partial_ready` 以确保锁屏切换执行全刷（`ebook.c:978-993`）。自动锁屏同样调用该函数（`app.c:202`）。
2. `ebook_handle_unlock()` 先恢复 `eb_mode = eb_prev_mode`。若前状态为 `SETTINGS`、`SELECT` 或 `ABOUT`，则强制改回 `CLOCK`（代码注释解释不期望解锁后停留在设置页，`ebook.c:1009-1015`）；若前状态为 `READ`，因锁屏期间未销毁 `ebook_state` 且每次翻页均已落盘，故无需重跑 `ebook_open()`，仅清 `epd_partial_ready`、置 `render_pending` 并重绘当前 `char_pos` 全刷画面（`ebook.c:1023-1029`）；其余情况退回 `CLOCK` 并触发全刷更新（`ebook.c:1006-1037`）。
3. `LOCK` 下无 L 与 R 键响应，F 双击走 `on_dblclick_front()`（仅在 `READ` 生效），因此双击 F 不会解锁（`ebook_buttons.c:67-70`、`ebook_buttons.c:155-158`）。

### 1.5 渲染互斥策略

原版设备外挂 Flash 与 EPD 共用 `CLK` 与 `MOSI` 总线。所有绘制入口均先校验 `ext_flash_is_safe()`（等价于 `epd_update_state == 0`，见 `ext_flash.c:8-11`）及 `epd_update_state`。若面板忙碌，则置位 `render_pending = 1` 并立即返回，待主循环通过 `ebook_check_pending_render()` 补绘（`ebook.c:853-857`、`ebook.c:941-951`、`ebook.c:1041-1044`、`ebook.c:1443-1462`、`app.c:112`）。

目标平台 ESP32-S3 的内置 SD NAND 与 EPD 不共享同一 SPI 总线，因此总线冲突限制不存在，只需保留渲染忙等待标记，并严格保持"纯内存分页测算与存储解耦"架构（见 2.4 节）。

---

## 2. 屏幕绘制结构契约

### 2.1 画布与坐标系

| 项目 | 数值 | 源码依据 |
|---|---|---|
| 逻辑画布 | `250 × 128`，1 bpp，`epd_temp` 为虚拟屏缓冲 | `ebook.h:57-58`、`ebook.c:859-860` |
| 存储格式 | `byte = (y >> 3) * 250 + x`，`bit = 1 << (y & 7)`，bit 为 1 表示黑色 | `ebook.c:650-657`、`web:592-604` |
| 面板可视区 | 仅 `y >= 6` 可见，`y` 大于约 121 裁切；驱动按 128 行分配但顶部 6 行隐藏 | `epd.c:456-465`、`epd.c:332` |
| 缓冲大小 | `epd_buffer_size = (128 / 8) * 296 = 4736`，阅读与锁屏仅提交 4000 B | `epd.h:4-5`、`ebook.c:690`、`ebook.c:962` |
| E2S 目标坐标 | `MP_Y(y) = y - 6`，逻辑帧直接为 `250 × 122` | `firmware/e2_e2s_mp/main/mp_font.h:54-55` |

所有参考坐标均先按 `250 × 128` 布局，再整体上移 6 px 对应到 `250 × 122` 逻辑坐标，以保证基线对齐。

### 2.2 状态栏几何约定

| 元素 | 位置与绘制规则 | 源码依据 |
|---|---|---|
| 左侧书名或标题 | `x = EB_TEXT_MARGIN = 2`，基线 `EB_BAR_TEXT_Y = 22`，最大宽 `EB_TITLE_MAX_W = 180 - 2 = 178` | `ebook.h:59-74`、`ebook.h:85`、`ebook.c:760` |
| 右侧电量（仅 `READ`） | 右对齐，`bx = 250 - 2 - text_w`，左限 `EB_BATT_X0 = 180`；文本由 `ui_format_battery()` 生成，充电末尾追加 `+` | `ebook.c:762-771`、`battery.c:105-123` |
| 底部横线 | `obdRectangle(0, 27, 249, 28)` | `ebook.h:60-61`、`ebook.c:773` |
| `SELECT` 标题 | 左上显示 `(N book)`，不绘制电量 | `ebook.c:1056-1064` |
| `SETTINGS` / `ABOUT` 标题 | 左上分别显示 `"Settings"` 与 `"About"`，不绘制电量 | `ebook.c:1205-1207`、`ebook.c:1361-1363` |

所有非阅读列表屏复用相同的顶栏基线 22 与横线 `y = 27..28`，菜单首行基线固定为 44。原版 `draw_status_bar()` 仅绘制标题、电量和分隔线（`ebook.c:754-774`），经全文件检索证实原版阅读态**没有页码、百分比或进度条输出**。

### 2.3 阅读页排版常量

| 项目 | GB2312 模式 | ASCII 模式 | 源码依据 |
|---|---|---|---|
| 每页行数 | 5 | 5 | `ebook.h:87` |
| 行高 | 18 px | 19 px | `ebook.h:92-93` |
| 首行定位 | 顶边 `y = EB_CONTENT_TOP = 30` | 基线 `EB_READ_ASCII_BASELINE0 = 43` | `ebook.h:66-68`、`ebook.c:807`、`ebook.c:795` |
| 第 `n` 行位置 | `y = 30 + 18 * n`（`30, 48, 66, 84, 102`） | `baseline = 43 + 19 * n`（`43, 62, 81, 100, 119`） | 同上 |
| 左右边距 | 2 px | 2 px | `ebook.h:85` |
| 可用行宽 | `EB_MAX_LINE_W = 246` | 246（按 `xAdvance` 累加） | `ebook.h:86` |
| 单行字数 | 最多 15 个全角字符（`16 × 15 = 240 <= 246`） | 依比例字体宽度决定 | `ebook.h:88`、`ebook_layout.h:40-58` |
| 单次读取上限 | 80 B | 80 B | `ebook.h:95` |
| 字库源 | 外挂 Flash `0x001000` HZK16（每字 32 B） | 内置 `Dialog_plain_16` | `ebook.h:6`、`ebook.c:643-645`、`ebook.c:794-795` |

在 GB2312 模式下遇到单字节 ASCII 时，原版并不调用半角字体，而是绘制 GB2312 A3 区全角字形 `draw_hz_char(0xA3, c + 0x80)` 并按 16 px 步进，原因在于 A3 区字形右侧笔画占用第 9 到 13 列，8 px 步进会导致字符重叠（`ebook.c:827-841`）；断行计算同步对单字节按 16 px 记宽（`ebook_layout.h:48-52`）。

HZK16 地址映射公式为：`区 = hi - 0xA0 (1..87)`、`位 = lo - 0xA0 (1..94)`、`offset = ((区 - 1) * 94 + (位 - 1)) * 32`；单字 16 行乘 2 字节，MSB 居左（`ebook.c:636-659`）。

### 2.4 无索引双向分页算法

1. **`find_line_break_ascii`**：遇到 `\n` 立即换行；跳过 `\r`；不可打印字符按空格宽度处理；累计超宽时回退至最后一次出现的空格之后，若整行无空格则就地截断（`ebook_layout.h:22-38`）。
2. **`find_line_break_gb2312`**：当双字节满足 `hi >= 0xA1 && lo >= 0xA1` 时按 2 字节全角计宽 16 px，否则按单字节计宽 16 px，超宽即断（`ebook_layout.h:40-58`）。原版不做首行缩进、避头尾或中西文混排计算，缩进完全依赖 TXT 文件自身的全角空格。
3. **前向分页（下一页）**：渲染器即分页器，返回"本页终止字节偏移 = 下一页起始偏移"；文本末尾终止条件为 `brk >= to_read && to_read < 80`（`ebook.c:776-851`）。翻下一页时，先对当前 `char_pos` 仅执行虚拟屏测量求出 `next_pos`；若 `next_pos >= book_len` 则保留尾页并重绘；否则先将 `char_pos` 压栈、更新位置并保存进度，再执行全页重绘（`ebook.c:876-909`）。
4. **后向分页（上一页）**（`ebook.c:911-938`）：
   - 优先从保存在 RAM 中的 16 级历史栈 `eb_page_hist[16]` 弹栈（深睡后凭魔数 `0xEB11EB11` 判断失效并重建，见 `ebook.c:471-510`）。
   - 若历史栈为空，调用 `eb_find_prev_page_start()` 在窗口 `[S - 400, S + 80)` 内按布局反推（`EB_PAGE_BACK_MAX = 5 * 80`，`ebook_layout.h:128-175`）：若窗口触及文件首则自偏移 0 起正向推进页链；否则在窗口内逐偏移试算，寻找页面终点恰好等于 `S` 的最小候选偏移；若无精确匹配，则退化定位包含 `S - 1` 的页面。

### 2.5 SELECT 与 SETTINGS 菜单布局

| 项目 | 规格 | 源码依据 |
|---|---|---|
| 行基线 | `44 + 19 * row`（44、63、82、101；`EB_MENU_BASELINE0 = 28 + 16`） | `ebook.h:63-64` |
| 可见行数 | 4 行 | `ebook.c:1068`、`ebook.c:1209` |
| 滚动公式 | `scroll = min(sel, total - 4)`，事先对 `sel` 越界截断 | `ebook.c:1066-1072`、`ebook.c:1209-1212` |
| 选中指示 | 选中行前置 `>`，未选中前置空格；书名起始向右缩进至 `x = 12` | `ebook.c:1079-1095` |
| 光标环绕 | 顶端上按跳至末尾；底端下按跳回索引 0 | `ebook.c:1157-1182`、`ebook.c:1276-1299` |
| `SELECT` 末尾项 | `"Back to Clock"`（14 字符加前导指示符） | `ebook.c:1077-1083` |
| `SETTINGS` 6 项 | `BT: On/Off`、`Sleep: Ns`、`GPart: On/Off`、`GC: N`、`About`、`Exit` | `ebook.c:1218-1247` |

### 2.6 时钟界面（默认 `epd_scene = 2`）

上电后 `epd_scene` 默认设为 `2`（`epd.c:45`），调用 `epd_display_time_with_date()` 绘制界面（`epd.c:421-507`、常量定义见 `ebook.h:75-84`）：

| 元素 | 内容 | 坐标 | 源码依据 |
|---|---|---|---|
| 顶栏左侧 | `MPP_%02X%02X%02X`（MAC 后 3 字节） | `x = 1`，基线 `22` | `epd.c:467-469` |
| 顶栏右侧 | `N%` 或 `N% +`（充电） | `x = 148`，基线 `22` | `epd.c:470-474` |
| 顶部分隔线 | 全宽矩形 | `y = 27..28` | `epd.c:476` |
| 大字时间 | `HH:MM`，DSEG14 40 px 字体 | `x = 40`，基线 `70` | `epd.c:478-480`、`ebook.h:76-77` |
| 中部分隔线 | 全宽矩形 | `y = 74..76` | `epd.c:482` |
| 信息行 | `NmV  <BLE 状态>`（无电压数据时 `--mV`） | `x = 4`，基线 `92` | `epd.c:484-488` |
| 下部分隔线 | 全宽矩形 | `y = 98..100` | `epd.c:490` |
| 日期 | `YYYY-MM-DD` | `x = 4`，基线 `116` | `epd.c:492-493` |
| 星期 | 用 ASCII 重映射点阵字体 `Dialog_plain_16_zh` 输出 `"9:%c"`（`'9'` 对应 `星`，`':'` 对应 `期`，码位 `0x21..0x27` 与 `0x2D` 对应星期字；周日做 `+6` 特判） | `x = 120`，基线 `120` | `epd.c:495-500`、`font16zh.h:128-173` |

另可通过 BLE `0xE1` 切换为 `scene 1`（`epd_display()`）：顶栏显示 `MPP_XXXXXX <model>` 与 BLE 状态，底部信息行 `NmV BAT N%` 位于 `x = 8` 基线 `110`，无日期和星期（`epd.c:311-376`）。

### 2.7 锁屏与 ABOUT 页面

- **`LOCK`**：读取外挂 Flash `0x7FF000 + 0x0FF0` 是否等于 `0xAA`。若已上传有效锁屏图，则将整幅 4000 B（格式 `idx = (y >> 3) * 250 + x`，位为 1 表示黑）送入 `epd_temp`，经 `FixBuffer()` 后整屏全刷，不叠加任何文字或白条（`ebook.c:953-963`、`ebook.c:974`、`web:1072-1083`）；若无有效图，居中显示 `"Locked"`（`x = 60`，基线 `50`）与 `"Hold F to wake"`（`x = 30`，基线 `72`）（`ebook.c:964-972`）。锁屏始终触发全刷并置 `epd_partial_ready = 1`（`ebook.c:974-975`）。
- **`ABOUT`**：第 0 页展示产品名、版本与构建时间戳；第 1 页展示开发者信息与 4000 B 头像；页脚基线统一为 `EB_FOOTER_TEXT_Y = 122`（`ebook.h:69`、`ebook.c:1355-1410`）。

---

## 3. 按键与时序契约

### 3.1 LwBTN 参数定义（`lwbtn_opts.h`）

| 参数 | 值 | 源码依据 |
|---|---|---|
| 按下去抖 | 20 ms | `lwbtn_opts.h:18` |
| 松手去抖 | 0 ms | `lwbtn_opts.h:19` |
| 最短有效点击 | 10 ms | `lwbtn_opts.h:20` |
| 最长有效点击 | 400 ms（超长不计为单击） | `lwbtn_opts.h:21` |
| 双击最大间隔 | 350 ms | `lwbtn_opts.h:22` |
| keepalive 周期 | 100 ms | `lwbtn_opts.h:23` |
| 单序列最大连击数 | 2 | `lwbtn_opts.h:26` |
| 达 2 击立即上报 | 1 | `lwbtn_opts.h:27` |
| 长按阈值 | `LONG_PRESS_MS 1000`（10 个 keepalive，约 1.0 s） | `ebook_buttons.c:27-28`、`ebook_buttons.c:118` |
| 轮询周期 | 10 ms（`ebook_button_tick` 内部限流） | `ebook_buttons.c:222-239` |

### 3.2 单击与双击窗口

按下满 400 ms 后松手不再上报 click（`lwbtn.c:132-133`）。第一次松手时 `click.cnt = 1` 且暂不发事件；需等待 350 ms 无第二次按下才由空闲超时补发 `ONCLICK`（`lwbtn.c:164-171`），导致所有单击按键动作客观延迟约 350 ms；双击在第 2 次松手时立即触发无延迟（`lwbtn.c:154-159`）。长按由按住期 keepalive 触发，并标记 `long_fired[id]` 拦截松手后的冗余单击事件（`ebook_buttons.c:112-119`、`ebook_buttons.c:143-150`）。

### 3.3 全模式按键响应表

| 模式 | F 单击 | F 双击 | L 单击 | R 单击 | F 长按 | L 长按 | R 长按 |
|---|---|---|---|---|---|---|---|
| `CLOCK` | 无操作 | 无操作 | 进 `SETTINGS` | 进 `SELECT` | `LOCK` | 进 `SETTINGS` | 进 `SELECT` |
| `SELECT` | 确认打开 | 无操作 | 上移光标 | 下移光标 | `LOCK` | 无操作 | 回 `CLOCK` |
| `READ` | 下一页 | 上一页 | 上一页 | 下一页 | `LOCK` | 无操作 | 保存并退出 |
| `SETTINGS` | 切换或进入 | 无操作 | 上移光标 | 下移光标 | `LOCK` | 回 `CLOCK` | 无操作 |
| `ABOUT` | 回 `SETTINGS` | 无操作 | 上一页 | 下一页 | `LOCK` | 无操作 | 无操作 |
| `LOCK` | 解锁 | 不解锁 | 无操作 | 无操作 | 解锁 | 无操作 | 无操作 |
| `DEBUG` | 无操作 | 无操作 | 无操作 | 无操作 | `LOCK` | 无操作 | 无操作 |

证据：`ebook_buttons.c:58-93`（click 分派）、`ebook_buttons.c:117-140`（long press 分派）、`ebook_buttons.c:155-163`（double click 仅限 F 键）。

### 3.4 硬件引脚与唤醒

三键低电平有效（`gpio_read() ? 0 : 1`，`ebook_buttons.c:97-102`），引脚分配为 F = `PB4`、L = `PC4`、R = `PC0`（`buttons.h:6-8`）。每次 `ONPRESS` 刷新 `last_activity_tick`（`ebook_buttons.c:112-115`）。原版针对浮空误唤醒注释放弃 GPIO 深睡唤醒，仅依赖约 1 s 广播周期唤醒轮询按键（`ebook_buttons.c:213-219`）。

---

## 4. 目录与存储契约

### 4.1 8 槽 32 B 目录结构

原版目录占外挂 Flash 4 KB 扇区（`0x000000`），由 8 B 头与 8 个 32 B 条目构成（`ebook.h:5,10,35-41`、`ebook.c:133-135`）：

- **目录头（8 B）**：`'B','O','O','K'`、版本 `0x01`、`font_inst`、`book_cnt`（实际恒为 0 从不维护）、保留 byte `0x00`（`ebook.c:69-84`、`ebook.h:32-33`）。
- **单条目（32 B）**：

| 偏移 | 长度 | 字段 | 说明 |
|---|---|---|---|
| `0x00` | 1 | `flags` | 槽位状态字（见 4.2 节） |
| `0x01` | 20 | `title` | 写入方最多存 19 B，第 20 B 留 `0x00`（`ebook.c:105-110`、`ebook.c:430-435`） |
| `0x15` | 4 | `start` | LE32，Flash 偏移地址 |
| `0x19` | 4 | `len` | LE32，文本字节数 |
| `0x1D` | 1 | `enc` | `0` = ASCII，`1` = GB2312（`ebook.h:53-54`） |
| `0x1E` | 2 | 保留 | 全 0 |

Flash 空间分配：`0x000000` 目录区；`0x001000` 字库（261,696 B）；`0x041000` 起电子书数据向上顺延；`0x7FE000` 进度环；`0x7FF000` 锁屏图加 `+0x0FF0` 标志（`ebook.h:5-16`、`ebook.h:26-29`）。

### 4.2 flags 状态迁移

仅利用 Flash 由 1 到 0 的位翻转避免重复擦除（`ebook.h:43-47`）：`EMPTY (0xFF)` 经 begin 转为 `UPLOADING (0xFE)`，经 end 转为 `DONE (0xFC)`。活跃判定包含 `DONE` 与当前活跃上传会话的 `UPLOADING` 槽位（`ebook.c:90-97`）。

`EB_FLAG_DELETED (0x00)` 未被使用；删书与回收异常中断的 `UPLOADING` 槽位时均走 `catalog_rewrite_sector()`（`ebook.c:125-159`、`ebook.c:244-278`、`ebook.c:416-423`），擦除整扇区并仅保留其他 `DONE` 项，将删除槽还原为 `0xFF`。选书界面完全按槽号升序输出（`ebook.c:344-359`）。

### 4.3 标题与文本编码规则

原版固件自身不转码。阅读正文在 GB2312 模式下按双字节均 `>= 0xA1` 判汉字，其余按单字节全角绘制（`ebook.c:820-841`）；显示标题时若出现 `enc != GB2312` 但标题内含 `>= 0xA1` 字节，自动按 GB2312 渲染兜底（`ebook.c:699-704`）。网页工具负责嗅探 UTF-8、BOM 或 GBK 并经 `stringToGb2312` 转码，无法映射的字符填充全角空格 `0xA1 0xA1`（`web:841-868`）；书名由 `catalogTitleEncoding()` 独立检测，若 ASCII 模式书名带非 ASCII 字符则强制将目录 `enc` 置为 GB2312 并截断至 19 字节（`gb2312_codec.js:5-9`、`web:913-925`）。

### 4.4 上传与删除设备侧语义

| 阶段 | 设备处理流程 | 源码依据 |
|---|---|---|
| `BEGIN (0x10)` | 获取上传锁并等待 EPD 空闲（上限 600 ms，超时回 `0xFE`）；3 轮检索空槽（含回收过期槽）；校验空间；写入 `UPLOADING` 条目；请求 7.5 ms 连接间隔；回复 `[0x10][0][slot]` | `ebook_ble.c:161-178`、`ebook_ble.c:180-240` |
| `DATA (0x11)` | 累积满 256 B 触发落盘并按 4 KB 边界预擦除；每写满 256 B 上报 `[0x11][written24]` | `ebook_ble.c:51-126`、`ebook_ble.c:242-253` |
| `END (0x12)` | 刷空缓存并补发 `[0x11][written]`；等待 EPD 空闲（上限 200 ms）后写 `DONE`；回复 `[0x12][0][slot][written24]` | `ebook_ble.c:255-283` |
| 空间不足 | `start + total > 0x800000` 返回 `0x02`（未扣除末尾两保留扇区 `0x7FE000` 与 `0x7FF000`） | `ebook_ble.c:215` |
| 8 槽已满 | 返回 `0x01` | `ebook_ble.c:205-211` |
| `DELETE (0x13)` | 重写目录扇区丢弃目标槽，并向进度环追加一条 `pos = 0` 记录；回复 `[0x13][0]` | `ebook_ble.c:285-299`、`ebook.c:244-278` |

原版 `0x12`（结束传书）不比对 `written` 与申报 `total`，`0x18`（结束传字库）也不比对字库总字节数（`ebook_ble.c:255-283`、`ebook_ble.c:670-686`），中断或截断的文件仍会被标为 `DONE`。此外列表界面在增删操作后不会自动刷新，操作手册要求用户手动点击刷新（`readme.md:83`）。

---

## 5. 进度环与无页码机制

### 5.1 8 字节追加记录

原版进度存放在 Flash `0x7FE000` 单扇区（容量 512 条，每条 8 B，`ebook.h:18-29`、`ebook.c:1464-1583`）：

| 偏移 | 含义 |
|---|---|
| `0` | 魔数 `0x5A` |
| `1` | `book_idx`（`0..7`） |
| `2..5` | `char_pos`（LE32） |
| `6` | 固定 `0x00` |
| `7` | 前 7 字节逐字节异或校验（`XOR`） |

写入时顺序搜寻全 `0xFF` 空位；若满 512 条则提取每本最新记录执行扇区压缩后再写（`ebook.c:1482-1529`）。读取时线性扫描至首个非 `0x5A` 记录，取对应 `book_idx` 校验通过的末条记录（`ebook.c:1558-1583`）。

### 5.2 保存时机与渲染互斥

| 触发时机 | 调用动作 | 源码依据 |
|---|---|---|
| 下一页翻页成功 | `ebook_progress_save(book_idx, new_pos)` | `ebook.c:905` |
| 上一页翻页成功 | 同上 | `ebook.c:935` |
| 阅读态长按 R 退出 | 同上 | `ebook.c:606` |
| 蓝牙删书 | `ebook_progress_save(idx, 0)` | `ebook_ble.c:296` |
| 打开书本 | 仅读取，不写入 | `ebook.c:571-581` |

若保存瞬间 `ext_flash_is_safe()` 返回假，原版直接静默退出函数（`ebook.c:1534`），该次翻页进度丢失并依赖下次翻页补录；设置结构中的 `ebook_char_pos` 与 `prev` 仅为运行期辅助变量，持久化真源为进度环（`ebook.c:897-905`、`ebook.c:601-606`）。

### 5.3 原版无页码与进度条统计

原版设备界面无当前页、总页数、阅读百分比与进度条概念；网页端 `bookBar`、`fontBar`（`web:810,912`）与容量条（`web:1007-1013`）均为上传与空间占用指示，与阅读位置无关。

---

## 6. 系统设置项

### 6.1 持久化格式与默认值

`settings_struct` 存于内部 Flash `0x78100`，附带魔数 `0xABCFF125`、长度与末尾单字节 XOR 校验（`flash.c:11,19-28,55-70`、`flash.h:3-26`）：

| 设置项 | 字段 | 默认值 | 可选序列 | 修改渠道 | 源码依据 |
|---|---|---|---|---|---|
| BLE 广播开关 | `ble_enabled` | `1`（开启） | `0`、`1` | 菜单第 1 项；BLE `0x35` | `flash.c:49`、`ebook.c:1305-1310`、`ebook_ble.c:605-622` |
| 空闲休眠时间 | `sleep_timeout_idx` | `2`（60 s） | `{15, 30, 60, 120}` s | 菜单第 2 项；BLE `0x35` | `flash.c:14,50`、`app.c:158-162`、`ebook_ble.c:610-612` |
| 全局局刷开关 | `epd_partial_enabled` | `0`（场景切换全刷） | `0`、`1` | 仅菜单第 3 项 | `flash.c:51`、`ebook.c:1317-1321`、`epd_refresh.c:24-58` |
| 全刷 GC 阈值 | `epd_gc_interval_idx` | `0`（10 页） | `{10, 20, 50, 100}` | 仅菜单第 4 项 | `flash.c:15,52`、`ebook.c:1322-1327`、`epd_refresh.c:10-18` |

其中 BLE `0x34` 与 `0x35` 仅读写蓝牙开关与休眠索引，不包含局刷与 GC 参数（`ebook_ble.c:590-622`）；上电时 `init_ble()` 总是先开广播，之后按 `ble_enabled` 决定是否关闭（`app.c:42-49`）。设置菜单内改动直接重绘设置列表，退出到桌面时才执行时钟全刷（`ebook.c:1266-1272,1302-1337`）。

### 6.2 菜单操作规约

进入菜单时光标默认归 0（`ebook.c:1260`）。前 4 项短按 F 立即切换值并写 Flash，第 5 项进 `ABOUT`，第 6 项回 `CLOCK`（`ebook.c:1305-1333`）。

---

## 7. 原版 EPD 刷新策略与保护机制

### 7.1 决策伪代码 `epd_refresh_pick(scene, allow_partial)`

场景编码为 `CLOCK=0`、`READ=1`、`MENU=2`（`epd_refresh.h:9-14`）：

```c
if (!epd_partial_ready) return FULL;                 // 缺乏基准帧时强制全刷
if (force_next[scene]) {
    force_next = 0;
    if (!partial_enabled) {
        since_full[scene] = 0;
        return FULL;
    }
    // 开启全局局刷时，跨场景跳转降为常规计数检查
}
if (partial_enabled) {
    if (++since_full_global >= gc_interval) {
        since_full_global = 0;
        return FULL;
    }
    return PARTIAL;
}
if (!allow_partial) return FULL;
if (++since_full[scene] >= gc_interval) {
    since_full[scene] = 0;
    return FULL;
}
return PARTIAL;
```

进入 `READ` 或 `MENU` 均调用 `epd_refresh_scene_enter()` 置位 `force_next`，关闭全局局刷时清零 `since_full` 与 `epd_partial_ready`（`epd_refresh.c:20-30`）。所有回归时钟调用 `set_EPD_wait_flush()`、进锁屏 `ebook_handle_lock()` 及解锁回 `READ` 均清除 `epd_partial_ready`；代码注释指出面板每次刷新后进入深睡，若不刷新基准帧直接以 `0x00` 唤醒局刷将静默失败（`epd.c:106-112`、`ebook.c:993,1027`）。仅在全刷完成后才将 `epd_partial_ready` 置 1（`ebook.c:684-693`、`epd.c:403-418`）。

### 7.2 面板驱动时序

| 模式 | 原版 SPI 序列 | 源码依据 |
|---|---|---|
| 全刷 `fp=1` | 硬件复位（10 ms 拉低、10 ms 拉高）接 `0x12` 软复位，设几何参数（`0x01`/`0x11`/`0x44`/`0x45`/`0x3C`/`0x21`），置 `0x18=0x80`，写相同帧至 `0x24` 与 `0x26`，写 `0x22=0xF7` 触发 `0x20`，等待 `BUSY` 不超过 3000 ms，再发送 `0x10=0x01` 进深睡 | `epd_bw_213.c:71-98`、`epd_bw_213.c:152-163` |
| 局刷 `fp=0` | 跳过复位与深睡，先写 `0x00` 唤醒，重配窗口几何后仅写入 `0x24`，写 `0x22=0xFF` 并发送 `0x20` 等待 `BUSY` | `epd_bw_213.c:163-173` |
| 状态回收 | 置忙 `epd_update_state=1`；待 `epd_state_handler()` 测得 `BUSY` 释放，执行 `epd_set_sleep()` 并清零忙标志 | `epd.c:207-208,211-254` |

`FixBuffer()` 将虚拟缓冲（250 列 × 16 字节行）旋转 90 度、按位取反并翻转位序以匹配控制器列内存布局（`epd.c:256-270`）。

### 7.3 忙等超时、假温度与异常边界

- **总线锁与等待**：写目录前最长阻塞 600 ms 等待 EPD 空闲（`0x10` 取锁同样等 600 ms），写入标志位等 200 ms，写锁屏标志等 50 ms。BUSY 超时看门狗设定为 `8,000,000 us`（8 s），超时强制执行 `epd_set_sleep()` 并清状态以免系统死锁（`epd.c:42,236-244`）；`EPD_CheckStatus()` 超时静默返回无重试（`epd_spi.c:102-112`）。
- **固定温度返回**：`EPD_BW_213_read_temp()` 向面板查询后直接返回硬编码常量 `25`（`epd_bw_213.c:115-124`），代码注释证实面板无真实温感，广播载荷里的温度值同样取该常值（`app.c:88-90`、`epd.c:368-373`）。
- **上传冲突回避**：BLE 传书期间主循环暂停时钟重绘与自动锁屏，防止抢占共享 SPI 总线导致 `ext_flash_is_safe()` 变为假进而使写入数据静默丢包（`app.c:99-104,117`）。

### 7.4 时钟与锁屏刷新频率

`CLOCK` 仅在分钟变更或置 `epd_wait_update` 时触发重绘；`LOCK` 仅入屏全刷一次，锁屏期停止刷新（`app.c:105-106`）；解锁时若目标为 `READ` 则全刷当前页，其余情况全刷时钟（`ebook.c:1023-1036`）。

---

## 8. 原版 BLE 协议规范

### 8.1 GATT 服务表

| 功能 | Service UUID | Characteristic UUID | 属性 | 源码依据 |
|---|---|---|---|---|
| 传书、字库、锁屏、设置与 OTA | `0x221F` | `0x331F`（`OTA_CMD_OUT_DP_H`） | Write 与 Notify | `app_att.c:75-78,139-143,189-192` |
| 透传、对时与调试日志 | `0x1F10` | `0x1F1F`（`RxTx_CMD_OUT_DP_H`） | Write 与 Notify | `app_att.c:81-84,146-150,195-198` |
| 电池服务 | `0x180F` | `0x2A19` | Read 与 Notify | `app_att.c:63-66,125-129` |
| 温度与环境服务 | `0x181A` | `0x2A1F` | Read 与 Notify | `app_att.c:69-72` |
| 遗留帧缓冲服务 | `13187B10-…` | `4B646063-…` | Write 与 Notify | `app_att.c:88-94,200-203` |

GATT Device Name 特征固定为 `"ESL"`（`app_att.c:58`），广播名称格式为 `MPP_` 拼接 MAC 后 3 字节（`ble.c:56,237-243,265`），网页过滤前缀认准 `MPP`。广播携带 `0x181A` 16 字节 Service Data（含 MAC 6 B、温度 2 B、湿度 1 B、电池电量 1 B、毫伏 2 B 与计数器 1 B，`ble.c:58-65,295-308`）。安全模式为 `No_Security`，无配对绑定（`ble.c:263`）。

### 8.2 Telink 原版包路由约束

在原版参考固件中，`0x331F` 特征回调 `otaWritePre()` 仅将首字节位于 `0x10..0x44` 的指令送入 `epd_ble_handle_write()` 与 `ebook_ble_handle_command()`，其余首字节（如 `0x00..0x07` 与 `0x45+`）全部转入 `custom_otaWrite()`（`ble.c:192-203`、`epd_ble_service.c:40-85`）。因此对原版固件而言，其内部未占用的扩展区仅剩 `0x1B..0x1F`、`0x22..0x2F` 与 `0x36..0x3F`。

### 8.3 物理链路参数

| 项目 | 值 | 源码依据 |
|---|---|---|
| 广播间隔 | `1600 × 0.625 ms = 1 s` | `app_config.h:9`、`ble.c:266` |
| ATT MTU 请求 | 247，连上后 1.5 s 与 3.0 s 各发起一次 | `ble.c:34-35,133-143` |
| 本地 RX MTU | `blc_att_setRxMtuSize(247)` | `ble.c:279` |
| DLE 长度 | 连上 2.0 s 请求 251 | `ble.c:36,145-149` |
| 连接间隔 | `ble_set_connection_speed(6)`（`{6,8,0,2000}`，7.5 ms 到 10 ms） | `ble.c:183,187-190`、`ebook_ble.c:234` |
| 单包有效载荷 | `MTU - 3`（247 对应 244 B），数据指令扣除 1 B opcode 后最多 243 B | `web:332-338,759-767` |

### 8.4 原版全命令表（大端编码）

以下方向列中，`H2D` 表示主机写入设备，`D2H` 表示设备推送通知给主机。除非特别标注，多字节整数均采用大端排列（如 `ebook_ble.c:277-279`）。

| Opcode | 方向 | 请求载荷 | 设备应答 | 源码依据 |
|---|---|---|---|---|
| `0x10` 书开始 | H2D | `[title_len u8][title…][total u24 BE][enc u8]` | `[0x10][status][slot]` | `ebook_ble.c:180-240` |
| `0x11` 书数据 | H2D | `[raw…]`（1..244 B） | 每写入 256 B 回 `[0x11][written u24 BE]` | `ebook_ble.c:89-112,242-253` |
| `0x12` 书结束 | H2D | 空 | `[0x12][status][slot][written u24 BE]` | `ebook_ble.c:255-283` |
| `0x13` 删书 | H2D | `[idx]` | `[0x13][status]` | `ebook_ble.c:285-299` |
| `0x14` 查书数 | H2D | 空 | `[0x14][count]` | `ebook_ble.c:345-372` |
| `0x15` 查单本 | H2D | `[idx]` | 3 条通知：`[0x15][idx][0x00][title 0..11]`(15 B)、`[0x15][idx][0x01][title 12..19]`(11 B)、`[0x15][idx][0x02][len u24][enc]`(7 B)；空槽回 `[0x15][idx][0xFF]`；忙回 `[0x15][idx][0xFE]` | `ebook_ble.c:374-439` |
| `0x16` 字库开始 | H2D | `[total u24 BE]` | `[0x16][status]` | `ebook_ble.c:626-655` |
| `0x17` 字库数据 | H2D | `[raw…]` | 每 256 B 回 `[0x17][written u24 BE]` | `ebook_ble.c:657-668` |
| `0x18` 字库结束 | H2D | 空 | `[0x18][status]`（成功将目录 `font_inst` 置 1） | `ebook_ble.c:670-686` |
| `0x19` 状态查询 | H2D | 空 | `[0x19][font_ok][book_cnt][lock_ok][att_mtu u8]` | `ebook_ble.c:301-333` |
| `0x1A` 目录压缩 | H2D | 空 | `[0x1A][0x00]` | `ebook_ble.c:335-343` |
| `0x20` 打开书 | H2D | `[idx]` | `[0x20][status]`（`0x00` 表示已激活，`0xFF` 表示失败） | `ebook_ble.c:690-700` |
| `0x21` 关闭书 | H2D | 空 | `[0x21]`（不带状态字） | `ebook_ble.c:702-707` |
| `0x30` 锁图开始 | H2D | `[total u24 BE]`（必须为 4000，否则回 `0xFD`；短包回 `0xFF`） | `[0x30][status]` | `ebook_ble.c:443-467` |
| `0x31` 锁图数据 | H2D | `[off u16 BE][data…]`（要求 `off + len <= 4000`） | `[0x31][status]` | `ebook_ble.c:469-488` |
| `0x32` 锁图结束 | H2D | 空 | `[0x32][status]`（写 `0xAA` 到 `0x7FF000 + 0x0FF0`） | `ebook_ble.c:490-503` |
| `0x33` 回读锁图 | H2D | `[off u16 BE]`（分块请求）或空（旧全量流） | 分块：`[0x33][off u16 BE][data <= 160]`；越界回 `[0x33][0xFF][0xFF]`。旧全量流：`[0x33][0xFB]`、`[0x33][0xFC][flag]`、23 包 `[0x33][off][176 B]` 与尾包 `[0x33][0xFF][0xFF]` | `ebook_ble.c:505-587` |
| `0x34` 读设置 | H2D | 空 | `[0x34][ble][sleep_idx][fw_major][fw_minor][fw_patch]` | `ebook_ble.c:589-601` |
| `0x35` 写设置 | H2D | `[ble][sleep_idx]` | `[0x35][status]` | `ebook_ble.c:603-622` |
| `0x40` 调试画线 | H2D | `[y u16 BE]`（限制 `<= 127`） | `[0x40][status][y_clamped]`（整屏全刷） | `ebook_ble.c:719-745` |
| `0x41` 退出调试 | H2D | 空 | `[0x41][0x00]`（切回 `CLOCK`） | `ebook_ble.c:747-755` |
| `0x42` / `0x43` / `0x44` | H2D | 空 | PC1 弱下拉、强下拉、高阻测试：`[op][level]` | `ebook_ble.c:801-817` |
| `0x00..0x04` 推屏 | H2D（仅 EPD_BLE） | 旧推屏指令：`0x00` 整屏填色、`0x01` 刷新、`0x02` 设偏移、`0x03` 写数据、`0x04` TIFF 解码 | `0x03` 回 2 B 长度，其余无应答 | `epd_ble_service.c:40-85` |

`0x11` 与 `0x17` 返回的是累计已落盘字节的高水位（`ebook_ble.c:89-97`、`web:484-503`），并非单包应答；单条通知丢失只会导致发窗顺延到下一回包时再放开。

### 8.5 原版状态码字典

| 状态码 | 含义 | 适用指令 |
|---|---|---|
| `0x00` | 操作成功 | 全部指令 |
| `0x01` | 8 个槽位已满 | `0x10`（`ebook_ble.c:205-211`） |
| `0x02` | Flash 剩余空间不足 | `0x10`（`ebook_ble.c:215`） |
| `0xFB` | 旧版 `0x33` 全量回读心跳 | `0x33`（`ebook_ble.c:561-562`） |
| `0xFC` | 旧版 `0x33` 标志上报 | `0x33`（`ebook_ble.c:566-567`） |
| `0xFD` | 包长或输入参数非法 | `0x10`（`ebook_ble.c:183,192`）、`0x30`（`ebook_ble.c:451`） |
| `0xFE` | EPD 忙，需重试 | `0x10`、`0x15`、`0x30`、`0x33` |
| `0xFF` | 失败、槽空或未启动传输 | `0x10`、`0x13`、`0x15`（空槽）、`0x18`、`0x20`、`0x31`、`0x32`、`0x35` |

### 8.6 设备侧流控策略

设备缓存满 256 B 即刻触发按 4 KB 步进 `erase_ahead` 预擦除并分页写 Flash（`ebook_ble.c:51-58,76-112`），写毕推送当前累加计数。整个上传会话期禁用时钟更新与自动休眠（`app.c:99-104,117`）；发生 BLE 断连回调时自动运行 `ebook_ble_reset_upload()` 释放会话并回收异常中止的 `UPLOADING` 槽位（`ble.c:163-170`、`ebook_ble.c:33-37`）。

### 8.7 时间同步协议（`0x1F10` / `0x1F1F`）

时间指令固定为 10 字节大端格式：`[0xDD][unix32 BE][year u16 BE][month][day][week]`。其中 `new_time` 按本地时间减时区偏移发送，`year` 以十六进制写十进制年（如 2026 发送 `0x07EA`），`week` 取 `1..7`（1 为周一，7 为周日）（`cmd_parser.c:73-75`、`etime.c:78-85`、`web:719-726`）。设备端本身不保存时间且不做时区偏移，每次上电均以编译内置基准 `1783699200`（`etime.c:23` 注释写 `2026-07-11 00:00:00`）按秒自增，每次连接都需主机同步（`etime.c:20-61`）。

同一特征还支持调试文本推送（`ble_log()` 同步写 `0x1F1F` 与 `0x331F`，`ble.c:88-99`）、输入回显 `[R X <op>]`（`ble.c:205-213`）及 `0xE2`、`0xED`、`0xF3..0xF5` 等调试诊断命令（`cmd_parser.c:82-239`）。

### 8.8 原版协议边界问题汇总

1. `0x15` 查书目将 32 位 `len` 截成 24 位（`p3[3..5]`），大于 8 MB 时高位截断（`ebook_ble.c:412-432`）。
2. EPD 忙时 `0x14` 直接回 `count=0` 且 `0x19` 回全 0（`ebook_ble.c:306,350-355`），导致主机误判为空书架或缺少字库。
3. 未开启会话时写 `0x11` 恒回 `written=0`（`ebook_ble.c:245`）。
4. `0x12` 与 `0x18` 均未对比 `written == total`（`ebook_ble.c:255-283,670-686`）。
5. `0x31` 写锁图无序号及 CRC 校验，允许乱序写（`ebook_ble.c:469-488`）。
6. `0x33` 分块请求模式不检有效标志，无图时亦直接返回全零像素，唯有旧全量模式返回 `[0x33][0xFE]`（`ebook_ble.c:514-587`）。
7. `0x10` 未扣除 `0x7FE000` 和 `0x7FF000` 两扇区（`ebook_ble.c:215`），单文件超限会覆盖进度环和锁屏图。
8. `0x20` 打开失败只返回通用 `0xFF`，无法区分目录出错还是 EPD 忙（`ebook_ble.c:690-700`）。
9. 原版在写闪存及等待面板均同步阻塞蓝牙回调最长可达 600 ms。

---

## 9. 原版网页工具流程与缺陷（`MiaoPaper.html`）

### 9.1 设备发现与初始化

- **扫描过滤**：默认使用 `filters = [{namePrefix: 'MPP'}]`，勾选"不筛选"时切换 `acceptAllDevices`（`web:280-285`），声明 `optionalServices = [0x221F, 0x1F10]`（`web:283`）。
- **连接与订阅**：`gatt.connect()` 完成后在 Android 下主动 `requestMTU(247)`，Windows 等端则等待设备主动协商（`web:289-297`）。随后获取 `0x331F` 与 `0x1F1F` 并分别订阅 Notify（`web:299-309,322-327`）。
- **连接后初始化**：延时 2 s 自动调 `setTime()`、`queryStatus()`、`bookList()` 与载荷探测（`web:312`）；收到 `0x19` 应答后再级联调用 `loadLockImg()`（`0x33`）与 `loadSettings()`（`0x34`）（`web:525-526`）。

### 9.2 传书流程与流控窗口

1. `txtPrepareBookFile()` 自动检测 BOM、UTF-8 或 GBK 并转为 GB2312（`.bin` 按裸 GB2312 提交），拒绝大于 7 MB 文件（`web:873-898,911`），截断书名至 19 B（`web:913-925`）。
2. 发送 `0x1A` 压缩目录（等 3 s 但忽略结果码，`web:826-828`），再发送 `0x10` 并等 5 s ack（`web:927-940`），对 `0xFE` 提示稍后重试（`web:936`）。
3. 数据传输通过 `writeValueWithoutResponse` 分窗连续压栈：每包扣除 opcode 占 `blePayloadMax - 1` B（默认下限 20），窗口取 `min(8192, pktWindow * chunkSz)`（`pktWindow` 在 `payload <= 20` 时为 48，否则 24，`web:753,767-770`）。满窗则 `waitMs(4)` 轮询等待（`web:782-785`），末包最多等 1500 ms 排空且**不检验** `fwWritten == total`（`web:797-798`）。
4. 发送 `0x12` 等候 10 s，之后延时 500 ms 刷列表及 1 s 查状态（`web:944-948`）。单槽查询最多重试 3 次间隔 150 ms，漏缺槽位再重扫 8 次（`web:952-966,995-1002`），无整块数据重传机制。

### 9.3 校验与误报完成问题

原版书籍、字库和锁屏图全程无传输 CRC，仅原版固件 OTA 通过 `calculateCRC()` 累加偶字节校验 `0x40000` 区间随 `07 C001CEED <crc>` 下发（`web:1246-1271`、`ota.c:79-96`）。此外 `MiaoPaper.html` 在以下路径存在未校验 ACK 即报成功的问题：

| 场景 | 问题行为 | 源码依据 |
|---|---|---|
| 字库上传 | 发送 `0x16` 后未等状态回复直接推流；`0x18` 回 `0xFF` 仍界面提示完成 | `web:815,819` |
| 书籍上传 | `0x12` 收到回包不读状态字节 `[1]`，`0xFF` 依然显示完成 | `web:945` |
| 锁图上传 | `0x32` 不校状态；当未协商 MTU 时 `imgChunk = max(40, payload - 3)` 为 43 B，大于 payload=20 限制直接抛错 | `web:1118-1126` |
| 进度条 | 进度仅统计已发出字节而非已写盘字节 | `web:789` |

---

## 10. 与现行固件 `miaopaper_e2_e2s` v1.2.2 的实现对照

本工程在兼容原版核心书目、排版、分页及通信基础协议的同时，针对 ESP32-S3 硬件特性（双 OTA 槽、SD NAND、五键、E2 与 E2S 双面板及 AW2023 背光）做了多项收敛与功能演进，具体差异与实现现状如下。

| 对比维度 | Telink 原版基线 | 现行 `miaopaper_e2_e2s` v1.2.2 实现 |
|---|---|---|
| 蓝牙名与服务 | `MPP_` 加 MAC 后 3 字节；`0x221F`、`0x331F`、`0x1F10`、`0x1F1F`、`0x180F` | 29 B 主广播直接带名称 `MPP_E2S`，广播周期 300 ms；保留 `0x221F`、`0x331F`、`0x1F10`、`0x1F1F`、`0x180F` 与 `0x2A19` 并开启设备端主动 MTU 协商；新增 `mp_ble_stop()` 和 `mp_ble_start()` 自愈以及 2 分钟、10 分钟自动断关策略 |
| 存储媒介与槽位上限 | 外部 Flash 固定 8 槽 × 32 B + 512 × 8 B 进度环 | SD NAND `/sdcard/mp/` 独立文件管理；`catalog.bin` 按 8 槽步进动态扩容至 `0xFFFE` 槽（旧 8 槽格式无损兼容）；`progress.bin` 按槽定长 8 B（`idx` 拆至 `[1]` 与 `[6]`），`.tmp`、`.bak`、`.bad` 原子保存目录，增加 `toc<slot>.bin` 自动章节索引与 `stats.bin` 阅读统计 |
| 传书及字库长度校验 | `0x12` 与 `0x18` 不对比 `written == total` | `mp_store` 强制记录 `declared_len` 拒绝空洞写并在结束时校验 `fstat` 大小，不完整传输不标记 `DONE`；目录 `enc` 与 `title_len` 兼容同时支持 16-bit 动态槽号向上兼容扩展 |
| 原地固件升级与恢复 | 基于原版 `custom_otaWrite()`（占非 `0x10..0x44`） | 放弃早期构想的 `0x1B`/`0x22`/`0x36`/`0x37` 扩展字，将 `0x50..0x54` 用于面向 ESP32-S3 双 OTA 槽的原生蓝牙原地升级，配合 `recovery` 组件切回原厂固件槽 |
| 物理按键与解锁逻辑 | 3 键 + LwBTN 350 ms 单击延迟 + 无 GPIO 深睡唤醒 | 5 键（`◀` / `▶` / `▭` / `○` / `×`）独立短按与长按（`READER_KEY_LONG_MS=1000`），翻页无 350 ms 双击门延迟；锁屏界面无短按解锁，轻睡与深睡统一靠按住 `○` 满 2 秒解锁唤醒 |
| 阅读排版与功能 | GB2312 18 px / ASCII 19 px，无页码与进度条，无章节目录 | 保留 246 px 可用行宽、GB2312 16×16 点阵与无索引反向定位，行高统一 `MP_LINE_H = 18`，底边增设 2 px 线性进度条，新增章节目录（`TOC`）、进度跳转页及阅读统计 |
| EPD 刷新策略 | 固定计数全刷，每次刷新进深睡，返回假温度 25 | E2/E2S 仍无可用实测温度传感器（保持静态默认波形），但支持 GPIO47 识别 BOE 与 OED（修复 OED 5×56 B LUT）；支持页内合并 GC 与硬件深睡（BOE `0x10=0x01`，OED `0x41=0x07` + `0x07=0xA5`）；设置项含 E2S 四档 AW2023 背光（E2 自动隐藏） |
| 休眠与外部时钟 | 空闲 60 s（15/30/60/120），每秒软累加时间且掉电丢失 | 支持 60/120/180/300 s（默认 180 s）自动进锁屏及深睡；启用 IDF Tickless 轻睡与深睡 EXT1 唤醒；启用外部 32.768 kHz RTC 配合 SD `clock.bin` 断电补偿时间，无需每次连蓝牙对时 |

---

## 11. 原版基线已知局限

以下局限仅针对原版参考实现记录：

1. `epd_buffer_size = 4736` 按 296 px 宽分配，但阅读与锁屏绘制仅提交 4000 B（`epd.h:4-5`）。
2. `0x33` 旧全量连续通知流在代码注释中被指出会丢包（`ebook_ble.c:520-528`），必须改用偏移请求应答模式。
3. 原版依靠 1 s 广播周期从休眠醒来扫键，锁屏按键响应最坏延迟达 1 s，注释所写约 100 ms 与配置 `app_config.h:9` 不符。
4. 原版 `settings` 使用逐字节 XOR，检错能力弱于校验和。
5. 原版 `web` 工具高度依赖 `gb2312_map.js` 中对不可映射字符填 `0xA1A1` 的规则，任意改动都会导致分页偏移出现差异。
6. 原版星期渲染借助 ASCII 码点索引 `font16zh.h:128-173` 中文字模。

---

## 附录 A：原版常量速查

| 名称 | 数值 | 源码依据 |
|---|---|---|
| 虚拟画布 | `250 × 128`（有效可见区 `y >= 6`） | `ebook.h:57-58`、`epd.c:456-465` |
| 每页行数 | 5 行 | `ebook.h:87` |
| 行高 | GB2312 18 px，ASCII 19 px | `ebook.h:92-93` |
| 正文首行 | GB2312 顶边 30，ASCII 基线 43 | `ebook.h:66-67` |
| 可用行宽 | 246 px（全角上限 15 字：`16 × 15 = 240 <= 246`） | `ebook.h:86` |
| 单行读取上限 | 80 B | `ebook.h:95` |
| 反向回退窗口 | `5 × 80 = 400 B` 加前瞻 80 B | `ebook.h:100`、`ebook_layout.h:133-136` |
| 页首栈深度 | 16 级 | `ebook.c:471` |
| 目录结构 | `8 × 32 B`（起始 `0x000000`） | `ebook.h:10,35-41` |
| 标题限制 | 字段 20 B，写入上限 19 B | `ebook.h:38`、`ebook.c:107` |
| 字库区域 | `261,696 B`（`0x001000`，`87 × 94 × 32`） | `ebook.h:6` |
| 书区起点 | `0x041000` | `ebook.h:7` |
| 进度环区 | `0x7FE000`，`8 B × 512` | `ebook.h:26-29` |
| 锁屏图区 | `0x7FF000`，`4000 B`，有效标志位于 `+0x0FF0`（`0xAA`） | `ebook.h:14-16` |
| 长按判定 | `1000 ms`（10 × 100 ms keepalive） | `ebook_buttons.c:27-28` |
| 双击超时窗口 | `350 ms`（点击上限 `400 ms`） | `lwbtn_opts.h:21-22` |
| 休眠默认与选项 | `{15, 30, 60, 120} s`，默认 60 s | `flash.c:14,50` |
| GC 默认与选项 | `{10, 20, 50, 100}`，默认 10 | `flash.c:15,52` |
| MTU | 247（ATT 载荷 244 B，数据帧可用 243 B） | `ble.c:34`、`web:767` |

## 附录 B：证据源码索引

- 原版固件核心：`Firmware/src/ebook.h`、`ebook_layout.h`、`ebook.c`、`ebook_buttons.c`、`ebook_ble.c`、`app.c`、`app_config.h`、`main.c`、`flash.c`、`flash.h`、`ext_flash.c`
- 原版显示与蓝牙：`Firmware/src/epd.c`、`epd.h`、`epd_refresh.c`、`epd_refresh.h`、`epd_bw_213.c`、`epd_spi.c`、`epd_ble_service.c`、`ble.c`、`app_att.c`、`ota.c`、`cmd_parser.c`、`etime.c`、`buttons.h`、`lwbtn_opts.h`、`lwbtn.c`、`font16zh.h`
- 原版网页工具：`MiaoPaper.html`、`web_tools/js/gb2312_codec.js`、`readme.md`
- 现行目标工程接口：`firmware/e2_e2s_mp/CMakeLists.txt`、`firmware/e2_e2s_mp/main/mp_store.h`、`firmware/e2_e2s_mp/main/mp_font.h`、`firmware/e2_e2s_mp/components/input/include/input.h`
