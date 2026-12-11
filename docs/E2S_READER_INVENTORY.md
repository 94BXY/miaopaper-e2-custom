# E2S 早期硬件与原型资产盘点（历史快照与勘误）

本文档写于 `2026-11-24`，原始盘点对象是主线阅读器创建前的早期原型与反汇编工程（`firmware/e2s_re`、`firmware/hello_paperang`、`firmware/badapple` 以及本地 `dump/`、`tools/fw_ext/`，均未随公开仓库分发）。

现行主线阅读器已正式落地在 `firmware/e2_e2s_mp`（工程名 `miaopaper_e2_e2s`，当前版本 `1.2.2`），整合了 8 个本地组件与 E2 / E2S 双机型支持。下文保留全部原始反汇编地址与分区测绘证据，同时对已被后续真机实测与源码演进推翻的早期判断（包括 OED LUT 波形字节长度、`0x530000` 空白区用途、五键 GPIO 映射、GPIO5 充电语义与背光硬件）做就地勘误。最新架构与现行行为请查阅 [DESIGN.md](DESIGN.md)、[E2_VS_E2S_FIRMWARE_DIFF.md](E2_VS_E2S_FIRMWARE_DIFF.md)、[KEYMAP.md](KEYMAP.md) 与 [BUILD.md](BUILD.md)。

## 1. 硬件与运行时权威事实

| 项目 | 硬件与反汇编权威值 | 来源与勘误补充 |
|---|---|---|
| 主控芯片 | ESP32-S3，8 段 App 镜像，魔数 `0xE9` | 原厂 `1.3.739` `@0x210000`，详见 [FLASH_DUMP_FINDINGS.md](FLASH_DUMP_FINDINGS.md) |
| 内部 Flash | 8 MiB，GD25Q64，JEDEC `C8 40 17`，DIO 80 MHz | 整片备份 8,388,608 B 证实，非 JSON 中误标的 4 MB |
| 运行时分区表 | `nvs` `0x9000/0x6000`、`otadata` `0xF000/0x2000`、`phy_init` `0x11000/0x1000`、`ota_0` `0x20000/0x1F0000`、`ota_1` `0x210000/0x1F0000` | 从 `dump` `0x8000` 逐字节核对 |
| 电子纸规格 | 2.13 英寸 1 bpp，逻辑可视区 `250×122`（行宽 32 B，3,904 B），面板 RAM `250×16 B`（4,000 B，每行 6 bit 填充） | 反汇编 `0x4202a9d7` `heap_caps_malloc(0xfa0)`；SPI3（host id 2）、3 线半双工、10 MHz，引脚 CS=40、DC=39、RST=48、BUSY=47、MOSI=41、SCLK=42，无独立电源脚、无 GPIO46 |
| 面板分族 | 复位后读 GPIO47：0 为 BOE（type 1），1 则读 `0x70` 5 B（`id[2]==5` 为 OED type 3，其余 GD type 0） | 反汇编 `0x4202aabf-0x4202aae4` |
| 五枚物理按键 | GPIO 2（左 `◀`）、GPIO 6（右 `▶`）、GPIO 4（胶囊 `▭`）、GPIO 7（取消 `×`）、GPIO 8（确认 `○`），低电平有效 | **勘误**：早期曾暂推断 GPIO6 为 `FUNC`、GPIO2/4 为 `PREV`/`NEXT`，现已结合 `KeyInit(@0x4201DE5C)` 与真机确认，见 [KEYMAP.md](KEYMAP.md) |
| 电量与分压 | ADC1_CH0（GPIO1），12-bit 11 dB，分压控制 GPIO45（采样置 1、结束置 0） | **演化补充**：现行 `components/power/power_filter.c` 已在此基础上加入 8 次采样去极值、`RTC_DATA_ATTR` 持久化与插拔 IR 压升防抖滤波 |
| 充电检测 | GPIO5 输入，`level==0` 为充电中 | **勘误**：早期标语义未确认；经 [E2_VS_E2S_FIRMWARE_DIFF.md](E2_VS_E2S_FIRMWARE_DIFF.md) 反汇编 `battery_charge_ping_irq_register` 证实，两端均用 GPIO5 硬件中断检测充电，并已接入 5 秒充电浮窗与深睡唤醒 |
| E2S 背光驱动 | AWINIC AW2023 三通道 LED 驱动（背光用 LED0），I2C `0x45`，SDA=GPIO35，SCL=GPIO18 | **早期盘点遗漏项**：E2 无该芯片；现行 `mp_backlight.c` 开机探测 `0x45` 自动隐藏或启用 4 档背光 |
| 外部低速晶振 | 32.768 kHz 外部 RTC 晶振（`CONFIG_RTC_CLK_SRC_EXT_CRYS=y`） | **早期盘点遗漏项**：现行固件在深睡期保持 `ESP_PD_DOMAIN_XTAL32K` 维持走时 |
| 内置存储 | SDMMC 4-bit（CLK=11、CMD=12、D0=13、D1=14、D2=9、D3=10），内部上拉，电源控制 GPIO34（挂载置低、卸载置高） | 启动挂载 3 次失败后不中止开机 |
| 分区表外字库 | `0x480000..0x528884` 含 3 个 FTF 容器（Zpix 与 Alibaba PuHuiTi Light 两子集）与 1 bpp 位图缓存 | 仅供原厂固件使用，第三方禁止覆盖 |
| `0x530000` 空白区 | 原厂字体区之后到 `0x800000` 的空白区 | **勘误**：早期仅由 `badapple` 放置帧数据；**现行 `miaopaper_e2_e2s` 已将 `0x530000`（魔数头）与 `0x540000`（镜像本体）固定用于原生 BLE OTA 暂存区，禁止再写入其他用途数据** |
| 看门狗超时 | 早期 `badapple` 配为 5 s | **演化补充**：现行 `firmware/e2_e2s_mp/sdkconfig.defaults` 配为 `10 s` |

## 2. Flash 容量争议与运行时分区表核定

### 2.1 容量争论裁决（8 MiB）

早期 `firmware/e2s_re/sdkconfig.defaults` 与 `firmware/hello_paperang/README.md` 误标内部 Flash 为 4 MB，其唯一依据是原厂固件 A5 JSON 中写死的展示字符串 `"RomSize":"4M"`（位于 DROM `0x3C16C7BE`）。两份完整的 8,388,608 B 整片 Flash 读取镜像和 GD25Q64 芯片 JEDEC ID `C8 40 17` 均证实真实容量为 **8 MiB**。`e2s_re/partitions_re.csv` 基于 4 MB 假设倒推的分区偏移全盘偏差，不可用于整片或分区表写入。

### 2.2 `dump` `0x8000` 逐字节核对真实分区表

```
0x8000	aa50 0102 00900000 00600000 "nvs"
0x8020	aa50 0100 00f00000 00200000 "otadata"
0x8040	aa50 0101 00100000 00100000 "phy_init"
0x8060	aa50 0010 00000200 0000 1f00 "ota_0"	(offset 0x20000, size 0x1F0000)
0x8080	aa50 0011 00002100 0000 1f00 "ota_1"	(offset 0x210000, size 0x1F0000)
```

`ota_0` 与 `ota_1` 各占 2,031,616 B，`0x80A0` 为分区表 MD5 条目（`EB EB` 加 16 B MD5）。镜像大小参考：早期 `badapple` 原型 `472,704 B`（后续盘上构建为 `475,040 B`）、`hello_paperang` 为 `485,664 B`、现行主线阅读器 `build/miaopaper_e2_e2s.bin` 为 `980,496 B`（`v1.2.2`，单槽剩余约 51.7%）。

## 3. 早期原型冲突逐条勘误

### 3.1 EPD 引脚、SPI 总线、SD 引脚与 A5 CRC（均维持原厂反汇编结论）

- **EPD 引脚与总线**：`e2s_re` 错误写成了 CS=39、DC=46、PWR=40 与 `SPI2_HOST`（GPIO46 属于启动 strapping 引脚）。正确硬件连线为 **CS=40、DC=39、RST=48、BUSY=47、MOSI=41、SCLK=42，总线 `SPI3_HOST`**。
- **A5 CRC 初值**：`e2s_re` 错误使用了 `0`。原厂与可连通实现的反射 CRC-32 初值为 **`896963873`（`0x35769521`）**，无末尾异或。
- **SD 引脚与 GPIO34 电源脚**：`e2s_re` 错误写了 1-bit D0=2（与按键冲突）。真实为 4-bit（11、12、13、14、9、10），**GPIO34 低电平为卡供电使能、高电平为断电复位**。
- **显示高度与启动容错**：可视高 122 px（逻辑帧 3,904 B），面板 RAM 高 128 px（4,000 B，尾部每行 6 bit 填充）；SD 3 次挂载失败后原厂打印错误并继续启动（不中止）。按键硬件配置里原厂 `pull_up_en=0`，第三方代码启用内部上拉做防悬空保护。

### 3.2 OED LUT 波形与刷新序列（最高优先级重大勘误）

> [!CAUTION]
> 以下结论在 2026-11-24 早期盘点中出现了方向性误判，已在 `miaopaper_e2_e2s` `v1.2.1` 中彻底查明并修复。切勿再照搬旧文将 OED 写为 4 张 55 B LUT，否则 E2 与 OED 批次设备刷入后会整屏黑屏！

1. **早期误判内容**：2026-11-24 对比 `hello/badapple`（4 张 55 B LUT）与 `e2s_re`（带前导 `0x01`）时，误认为 `e2s_re` 把每张表提前 1 字节多了一个 `0x01` 且旧 `badapple/hello` 的 4 张 55 B 表是正确的。
2. **真实反汇编与 E2 修复结论**：核对 E2 `1.3.759` 与 E2S `1.3.739` 原厂指令（`sm_cfg`）发现，原厂编译器将 OED（JD79653）波形表的首字节 `0x01` 内联进寄存器后，循环仅搬运后续 55 B 数据，因此每张完整 LUT 实为 **56 B（首字节恒为 `0x01`）**，且总共必须完整发送 **5 张 56 B 表（`0x20 VCOM`、`0x21 WW`、`0x24 BB`、`0x22 BW`、`0x23 WB`）**。旧 `badapple/hello` 既截断丢掉了首字节 `0x01` 导致全部波形偏移 1 字节，又彻底遗漏 `0x21 WW` 表，导致 OED 面板黑屏。
3. **OED 正确刷新序列**：逐字节 `wdata_each()` 发送控制寄存器与 5 张 56 B LUT 后，**仅写入 `0x13` 旧帧寄存器（不写 `0x10`）**，发送 `0x17 0xA5` 自动序列后，依据 **BUSY_N 低电平为忙、高电平为空闲** 的极性等待 `wait_oed_idle_ms()`（连续 10 ms 高电平确认，未见低电平则按原厂 800 ms 保护窗兜底），并在前后发 `0x41 0x07`。真实源码已收编并经 `sim_epd_regress` 逐指令守护（见 `firmware/e2_e2s_mp/components/e2s_epd/epd_lut_stock.h` 与 `epd.c`）。
4. **BOE 等待与面板深睡**：现行 `epd.c` 已废弃早期产生 28 s 自等待的 `wait_reaction()`，BOE 全刷（约 1.31 s）与局刷（约 454 ms）均已改为连续 10 ms 低电平严格空闲等待；`epd_deep_sleep()` 也已完整实现（不再是空操作），会依据面板族发睡前指令并释放 SPI3、置浮空 6 根引脚。

## 4. 原型组件对比与现行工程演进总览

| 技术模块 | 2026-11-24 盘点早期状态 | `miaopaper_e2_e2s` v1.2.2 现行落地状态 |
|---|---|---|
| 工程组织 | `badapple`/`hello`/`e2s_re` 散落各目录，独立开发 BLE 和屏驱 | 统一收敛进 `firmware/e2_e2s_mp`，内聚 8 个本地组件和 11 个 `main/` 源文件 |
| 中文显示方案 | 仅评估了 Zpix 转 LVGL（方案 A）、抽原厂位图（方案 B）、FreeType（方案 C） | 实际落地方案为绕开 LVGL 与 FreeType，直接内嵌 HZK16（261,696 B）+ GB2312 映射表配合自研 1 bpp `gfx.c` 与 SIL OFL Inter 字体（`mp_font.c`） |
| 刷机与 OTA 路径 | 仅有早期 Python CLI 脚本，建议自定义固件永不实现蓝牙 OTA 写入 | 正式落地 Android 应用 `app/E2SFlash/`（v1.2），同时兼容原厂 A5 刷写及阅读器原生 `0x50..0x54` BLE 原地自更新 |
| BLE GATT 与恢复 | `badapple` 挂 FF00/FF01/FF02/FF03 A5 服务，靠 `(1,240)` 回原厂 | 阅读器挂 Miaopaper 兼容 GATT（`0x221F/0x331F`、`0x1F10/0x1F1F`、`0x180F`、`0x181A`、`0x180A`），恢复原厂由设备 **设置** 菜单触发二次确认执行 |
| 电源与深睡 | 警告 `epd_deep_sleep()` 为空操作、深睡不可用、仅知线性电量公式 | 已完整实现 DFS（40 到 240 MHz）、Tickless 轻睡、锁屏与低电深睡、1 秒按住唤醒、外部 32.768 kHz 晶振持续走时与 `power_filter.c` 防抖滤波 |
| 早期参考价值保留 | LVGL v8.2.0 与 FreeType 2.13.2 裁减移植记录、`e2s_re` 协议字典 | 仍留在非仓库分发目录 `firmware/e2s_re/` 中作纯静态参考，严禁直接复用其 `epd`、`sdcard` 与 `a5` CRC 代码 |
