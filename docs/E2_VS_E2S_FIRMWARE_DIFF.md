# Paperang E2 1.3.759 与 E2S 1.3.739 固件逆向对比

> 样本说明：本对比于 `2026-11-26` 基于两个 App-only 升级包完成，采用全静态段切分与指令反汇编分析，没有使用 E2 真机实跑原厂二进制。文中所指的 `downloads/` 原厂镜像、`tools/fw_ext/` 反汇编导出与 `firmware/e2s_re/` 仅存在于原始分析工作区，不随公开仓库分发。文中按观测（直接字节、字符串或指令证据）、推断与未知区分可信度。

## 1. 核心对比结论

在软件功能与硬件驱动层面，Paperang E2 `1.3.759` 固件等同于 E2S `1.3.739` 固件移除以下三个硬件模块：

- `components/backlight/aw2023.c` 与 `components/backlight/backlight_ctrl.c`（背光驱动芯片与控制逻辑）
- `components/headphone/headphone_check.c`（耳机插入检测与 USB-C CC1、CC2 的 ADC2 采样）

上述模块移除后，对应的界面设置项 `gui_page_set_backlight`（**阅读灯光**）、NVS 键 `BLBri`、产测任务 `ft_backlight_test_task`、`ft_headphone_test_task` 以及 E2S 多出的两段总计 21,124 B 内嵌 Opus 音频一并从 E2 固件中消失（这部分音频占据了两版本 DROM 体积差异的 91.4%）。

除此之外，其余所有外设层与系统配置在两侧原厂固件中保持一致：电子纸引脚与 720 B LUT 波形表、五枚按键 GPIO、GPIO5 充电检测中断、电池 ADC、ES8311 与 I2S 音频、SDMMC 与 FATFS、Wi-Fi 与 BLE、RTC 以及 LVGL 字体结构。E2 `1.3.759` 另携带略新的 `i2c_bus` 引用计数封装与 TTF MD5 调试日志，属于软件小版本代差而非硬件差异。

**后续 E2 黑屏排障补充结论**：虽然 E2 与 E2S 原厂二进制包含完全一致的 EPD 驱动和 720 B LUT，但市面 E2 实机普遍搭载 OED（JD79653）面板。`miaopaper_e2_e2s` 早期移植参考的 `badapple` OED 分支遗漏了首字节 `0x01` 和 `0x21` 表，导致用户刷入 E2 后黑屏。在 `v1.2.1` 中通过重新核对这两版原厂反汇编与 DROM，确认并补全了 OED 的 5 张 56 B 完整 LUT（`0x20`、`0x21`、`0x24`、`0x22`、`0x23`）、逐字节传输 `wdata_each()`、仅写入 `0x13` 以及 BUSY_N 低电平为忙的严格空闲等待序列，彻底解决了 E2 黑屏问题，现由本机测试 `sim_epd_regress` 的 6 个用例永久守护。

## 2. 样本基础参数

| 对比字段 | Paperang E2 (`1.3.759`) | Paperang E2S (`1.3.739`) |
|---|---|---|
| 本地镜像路径 | `downloads/paperang_e2-v1_3_759_13a9f.bin` | `downloads/paperang_e2s-v1_3_739_e5938.bin` |
| 获取与核对依据 | 原厂 OTA 接口按 E2 序列号查询 | 原厂 OTA 接口查询，前 `0x1EEB44` B 与设备 `ota_1` 读取逐字节相同 |
| 文件体积 | 1,998,128 B (`0x1E7D30`) | 2,026,352 B (`0x1EEB70`) |
| 文件 MD5 | `38c8048da8cedd5bc337e963f35a9041` | `df6d2323da289a4f4d6b8db277fb33ed` |
| 文件 SHA-256 | `44c3307331ef25f5428a07b5c08d81d5a246b92e7c26031fab485f4f9a97eb53` | `162e7c552254726f6e231888bd1d0ba09007ced7cc1b83f2276641b225db740e` |
| App 描述版本号 | `d3258bdec-dirty` | `c6b2d574b-dirty` |
| 屏幕显示版本号 | `1.3.759` (`@0x3C163DCC`) | `1.3.739` (`@0x3C163DCC`) |
| `project_name` | `paperang_e2` | `paperang_e2` |
| 构建时间戳 | `Oct 25 2023 10:12:10` | `Oct 26 2023 09:54:47` |
| App ELF SHA-256 | `0ee25e0963629d6217a1d6a10ff5a4c6c502e62de77f014839cd64ae23088a0d` | `ebf8355f4faf9c9affc4f9ad68cc7c038566ab2a75f5e392dee175e7682b20ee` |
| 镜像尾部校验 | 15 B 对齐填充 + 校验和 `0xE1` + SHA-256 | 11 B 对齐填充 + 校验和 `0xF2` + SHA-256 |

## 3. 逐项静态对比结果

### 3.1 能力分布总览（均为静态观测）

| 能力或特征 | E2 (`1.3.759`) | E2S (`1.3.739`) |
|---|---|---|
| AW2023 背光驱动与控制层 | 无 | 有 |
| 耳机插入检测与 USB-C CC1/CC2 ADC2 采样 | 无 | 有 |
| 背光与耳机产测任务 | 无 | 有 |
| 设置页 **阅读灯光** 与 NVS `BLBri` | 无 | 有 |
| 内嵌 Opus 音频资源 | 1 段，14,321 B | 3 段，35,445 B |
| PM 锁成功与清理 (`clean`) 日志 | 无 | 有 |
| `i2c_bus` 驱动封装 | 新线（`deinit` 与引用计数） | 旧线（`_with_conf` 封装） |
| TTF 与数据同步 MD5 日志 | 有 | 无 |
| `fs_*` 文件系统封装信息日志 | 无 | 有 |
| EPD、LUT、按键、GPIO5 充电、电池 ADC、ES8311、SD、Wi-Fi、BLE、RTC、字体 | 完全一致 | 完全一致 |

### 3.2 耳机与 USB-C CC 检测

E2S 拥有 `./components/headphone/headphone_check.c` 源文件与对应调试日志（`headphone_insert_detect`、`cc1 cc2 voltage`、`PULLUP cc1 cc2 voltage`、`adc2_config_channel_atten` 与 `pp_ft_headphone_test`），而 E2 镜像中上述路径与字符串全部归零。

- **观测结论**：E2 固件不存在耳机插入检测以及 CC1、CC2 的 ADC2 采样代码。
- **推断**：E2S 利用 USB-C CC 引脚支持音频配件检测，E2 的 USB-C 仅负责充电与数据传输。
- **未知**：因未拆机查看 E2 PCB 实体，尚不能仅凭无检测代码反推物理插座是否存在。

**充电检测一致性验证**：双方均注册 **GPIO5（引脚掩码 `0x20`）** 中断处理函数 `battery_charge_ping_irq_register`，反汇编指令完全一致（E2S 位于 `0x4202E07B`/`0x4202E0A7`，E2 位于 `0x4200BD77`/`0x4200BDA4`）。

### 3.3 背光、UI 与 NVS

E2S 独有 `./components/backlight/aw2023.c`、`./components/backlight/backlight_ctrl.c`、字符串 `aw2023`（28 次）与 `backlight`（18 次）、NVS 键 `BLBri`、`AppGuiGet/SetBacklightBrightness`、设置页 `gui_page_set_backlight` 及其正体中文标签 **阅读灯光**。在全部 27 个 NVS 键中，除 E2 缺少 `BLBri` 外，其余 26 个授权、校准与状态键（`sn`、`key`、`bind`、`cal_*`、`bookCfg`、`bookAvai`、`VoiceVol`、`VoicePlay` 等）双方完全一致。

### 3.4 产测、PM 锁日志与软件代差

- **产测差异**：E2 缺少 `ft_backlight_test_task`、`ft_headphone_test_task` 与 `MM_FT_SPEAKER_TEST`，但双方均保留 `ft_play_test_task`（配 `VoiceVol` 与 `VoicePlay` 和 ES8311 I2S 音频播放）、`ft_deepsleep_test_task` 与 `ft_diskio_init`。
- **PM 锁日志**：双方均存在 `pm_light_sleep_lock_*` API，E2 仅保留错误日志而 E2S 多出 `acquire`/`release`/`hold`/`clean` 等 info 级成功日志，不可据此误判 E2 没有做轻睡保护。
- **软件线差异**：双方 IDF 路径均指向 v4.4 分支（app descriptor 的 `idf` 字段记录的是应用本身 Git 提交）。E2S 多出 6 条 `fs_*` 操作日志；E2 携带较新的 `i2c_bus` 引用计数释放接口与 `caculate_ttf_font_md5` 日志。

### 3.5 内嵌 Opus 音频对照

| 镜像版本 | DROM VMA | 音频长度 | Ogg 页数 | MD5 校验值 |
|---|---|---|---|---|
| E2 (`1.3.759`) | `0x3C17BA54` | 14,321 B | 4 | `80fd534a27b97d2580036b91c2a60b77` |
| E2S (`1.3.739`) | `0x3C17D034` | 7,692 B | 3 | `aa21f81c28ea7eeebbc062f925567671` |
| E2S (`1.3.739`) | `0x3C17EE40` | 14,321 B | 4 | `80fd534a27b97d2580036b91c2a60b77` |
| E2S (`1.3.739`) | `0x3C182634` | 13,432 B | 4 | `d88e72bb9940845994b051a04be15232` |

E2 唯一一段内嵌 Opus 与 E2S 中间那段完全相同；E2S 多出的 7,692 B 与 13,432 B（共 21,124 B）占两版 DROM 总差值 23,112 B 的 91.4%，推断为扬声器或耳机产测提示音。

### 3.6 BLE 广播标识与 A5 设备 JSON

| 标识项 | E2 (`1.3.759`) | E2S (`1.3.739`) |
|---|---|---|
| BLE 广播名与 A5 `DevName` | `Paperang_E2` | `Paperang_E2S` |
| CMIIT 核准代码 | `2022DP8563` | `2022DP13248` |
| A5 设备信息其余字段 | 完全一致（含 `RomPosition`、`RomSize`、`DevSn`、`WiFiSupport`、`BleSupport`、`OtaElapsedTime`、`Book`） | 完全一致 |

## 4. 段体积账单

| 段类型 | E2 (`1.3.759`) | E2S (`1.3.739`) | 体积差（E2 减 E2S） |
|---|---|---|---|
| DROM | 469,756 | 492,868 | -23,112 |
| DRAM | 19,692 | 19,692 | 0 |
| IRAM | 88,112 | 88,112 | 0 |
| IROM | 1,410,264 | 1,415,396 | -5,132 |
| RTC | 10,168 | 10,152 | +16 |
| 段负载合计 | 1,997,992 | 2,026,220 | -28,228 |
| 整文件体积 | 1,998,128 | 2,026,352 | -28,224 |

说明：两边 IRAM 总和均为 88,112 B，差异仅在段界对齐（E2 为 `0x40378000+0x8800` 与 `0x40380800+0xD030`，E2S 为 `0x40378000+0x2DB8` 与 `0x4037ADB8+0x12A78`）；整文件体积差比负载差少 4 B 是尾部 16 B 对齐填充所致。两镜像放入 `0x1F0000`（2,031,616 B）分区槽后，E2 剩余 33,488 B，E2S 剩余 5,264 B。

## 5. 确认完全一致的硬件与字体地址表

- **EPD GPIO 与 SPI**：E2S `epd_hal_gpio_init`（`0x4202A828`）与 E2（`0x4202476C`）指令一致（`BUSY=47`、`RST=48`、`CS=40`、`DC=39`、`MOSI=41`、`SCLK=42`，注：原厂变量标注中将 39 与 40 写成 CS/PWR 位但实际传输层由 40 控片选、39 控数据命令）。
- **720 B EPD 波形表**：MD5 均为 `761cfaebe95df1d604480ca717df5f64`（E2 位于 `0x3C17A1B4`，E2S 位于 `0x3C17B4B0`）。
- **按键与充电**：五键驱动逻辑一致，GPIO7 与 GPIO8 掩码（`0x80`、`0x100`）与 GPIO5 充电中断均一致。
- **6 套 LVGL 字体地址对照**：
  - 12 px：E2 `0x3C16D738` / E2S `0x3C16EE18`
  - 16 px：E2 `0x3C1737B4` / E2S `0x3C174CD0`
  - 18 px：E2 `0x3C1762B0` / E2S `0x3C177550`
  - 22 px：E2 `0x3C176468` / E2S `0x3C177708`
  - 30 px：E2 `0x3C1766B0` / E2S `0x3C177950`
  - `montserrat_14`：E2 `0x3C1B8804` / E2S `0x3C1BE730`

## 6. 工作区复现命令与注意事项

在拥有原厂二进制的本地分析工作区中运行以下命令可重新核对段表与差异；使用指令级反汇编时请将 `$OBJDUMP` 替换为本地安装的 `xtensa-esp32s3-elf-objdump` 路径：

```sh
python3 tools/e2_e2s_diff.py
```

切出两版 `0x42000020` IROM 段并反汇编对照 EPD GPIO 初始化：

```sh
python3 - <<'PY'
import struct
for src, dst in [("downloads/paperang_e2-v1_3_759_13a9f.bin", "/tmp/e2_irom.bin"),
				 ("downloads/paperang_e2s-v1_3_739_e5938.bin", "/tmp/e2s_irom.bin")]:
	b = open(src, "rb").read()
	n, o = b[1], (24 if b[8] == 0xEE else 8)
	for _ in range(n):
		la, ln = struct.unpack_from("<II", b, o)
		o += 8
		if la == 0x42000020:
			open(dst, "wb").write(b[o:o+ln])
		o += ln
PY

"$OBJDUMP" -D -b binary -m xtensa --adjust-vma=0x42000020 \
	--start-address=0x4202A828 --stop-address=0x4202A8E8 /tmp/e2s_irom.bin
"$OBJDUMP" -D -b binary -m xtensa --adjust-vma=0x42000020 \
	--start-address=0x4202476C --stop-address=0x4202482C /tmp/e2_irom.bin
```

注意在未核对 E2 自身 Flash 分区表与外设占用前，不要直接把原厂 E2 固件刷入 E2S 当作降级包，也不要把未探测硬件直接写入 E2 并不具备的 AW2023 引脚。
