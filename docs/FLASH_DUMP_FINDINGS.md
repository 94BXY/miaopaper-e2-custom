# E2S 8 MiB Flash Dump 解析记录

本文档记录对 Paperang E2S 完整 8 MiB Flash 读取样本的分析结论。文中引用的 `dump/*.bin`、`tools/fw_ext/*`、NVS 设备授权数据、字体 TTF 与原厂镜像仅存于原始分析工作区，不随本公开仓库分发。

## 1. 核心解析发现

与仅反编译 App-only 升级包相比，整片 Flash 读取额外提供了以下不可再生的底层数据：

- 出厂与运行时 NVS 数据：设备 SN、授权 key、绑定记录、电池 ADC 校准数据、MAC 校准、用户设置；
- 精确的原厂 App 描述头、ELF SHA-256、完整二级 Bootloader（`0x0000..0x8000`）、真实分区表与 `otadata` 历史计数；
- 位于分区表之外的 3 个内置字体容器（Zpix 与阿里巴巴普惠体 Light 两个子集）以及一片 1 bpp 位图缓存；
- `phy_init` 分区内的出厂射频校准参数。

## 2. 样本来源与校验值

| 文件名（工作区路径） | 采样时机与有效状态 | SHA-256 |
|---|---|---|
| `dump/e2s_flash_8mb_r5.bin` | 有效：刷入第三方镜像前的完整原厂备份 | `dd078172d572d100826a5372e4d911cb5669b6316899f2f4f7bfff2f0a470a8d` |
| `dump/e2s_flash_8mb_r6.bin` | 有效：二次校验读取，与 r5 逐字节一致 | 同上 |
| `dump/e2s_flash_8mb_r1.bin`、`r2.bin` | 无效：采样时 ESP32-S3 未拉低复位，发生 SPI 总线争用 | 无 |

读取条件为将 `CHIP_PU` 短接至地使芯片保持在复位态，通过 CH341A 与 `flashrom` 读取型号为 `GD25Q64(B)` 的 Flash，总长 8,388,608 B；文件偏移 `0x0=0xE9`、`0x8000=AA 50`，分区表 MD5 完整有效。

工作区内可执行校验命令：

```sh
python3 tools/e2s_flash_check.py dump/e2s_flash_8mb_r5.bin
sha256sum dump/e2s_flash_8mb_r5.bin dump/e2s_flash_8mb_r6.bin
```

## 3. 真机分区表（`0x008000`）

| 分区名 | 类型与子类型 | 起始偏移 | 分区大小 |
|---|---|---|---|
| `nvs` | `data:nvs` | `0x009000` | `0x006000` |
| `otadata` | `data:ota` | `0x00F000` | `0x002000` |
| `phy_init` | `data:phy` | `0x011000` | `0x001000` |
| `ota_0` | `app:ota_0` | `0x020000` | `0x1F0000` |
| `ota_1` | `app:ota_1` | `0x210000` | `0x1F0000` |

- Bootloader 头部参数为 DIO 模式、80 MHz 时钟、容量码 3（8 MiB）。
- 分区表 MD5 条目位于 `0x0080A0`。
- `ota_1` 结束于 `0x400000`，此后直至 `0x800000` 未声明任何分区条目，但在 `0x480000` 起存在原厂裸读字体区（见第 7 节）。

## 4. 原厂 App 身份信息（`ota_1` @ `0x210000`）

| 字段 | 实测值 |
|---|---|
| `project_name` | `paperang_e2` |
| `version` | `c6b2d574b-dirty` |
| `date` / `time` | `Oct 26 2023 09:54:47` |
| `idf_ver` | `c6b2d574b-dirty` |
| App ELF SHA-256 | `ebf8355f4faf9c9affc4f9ad68cc7c038566ab2a75f5e392dee175e7682b20ee` |
| 用户可见版本串 | `1.3.739`（位于 Flash 偏移 `0x213DCC`） |

## 5. 启动选择记录（`otadata` @ `0x00F000`）

| 条目 | `ota_seq` | `ota_state` | CRC-32 | 映射槽位 |
|---|---|---|---|---|
| `entry0` | 43 | `0xFFFFFFFF`（UNDEFINED） | 有效 `0x88CCD7C0` | `(43 - 1) % 2 = 0` 选 `ota_0` |
| `entry1` | 42 | `0xFFFFFFFF`（UNDEFINED） | 有效 `0x3070B0A5` | `(42 - 1) % 2 = 1` 选 `ota_1` |

两扇区各自独立存储 32 B 记录，`ota_seq` 较大且 CRC 校验合法的扇区生效；CRC 覆盖 `ota_seq` 前 4 B，算法为 `esp_rom_crc32_le(UINT32_MAX, &seq, 4)`。

## 6. NVS 键名清单（`0x009000`，大小 `0x6000`）

样本中包含以下 NVS 键名（含设备唯一身份与授权凭据，实际键值不予公开或外传）：

- 设备身份与授权：`sn`（15 B）、`key`（17 B）、`bind`（33 B）；
- 出厂校准数据：`cal_data`（1,904 B，2 个块）、`cal_mac`（6 B）、`cal_version=502`；
- 学习与内容状态：`bookCfg`（49 B）、`bookAvai`、`avai`、`ft`（25 B）、`ttf`（6 B）、`markIdx0`、`markIdx1`、`bookNew`、`hint0`、`hint1`、`helpMode`；
- 用户与运行参数：`VoiceVol`、`VoicePlay`、`BLBri`、`nolearn`、`UsrRst`、`bleErr`、`RomLog`、`rstFlg`、`phy`、`user_info`。

## 7. 分区表外的原厂字库区（`0x480000..0x528884`）

原厂固件绕过分区表直接按裸 Flash 物理地址读取该区域，总长度约 674 KB。其内部由 3 个 FTF 容器（`0x40` B 小端头部加标准 TTF 数据）与尾部 1 bpp 位图缓存构成：

| 字体名称 | FTF 起始偏移 | TTF 起始偏移 | TTF 大小 | 头部 `0x30` 字段 | TTF SHA-256 |
|---|---|---|---|---|---|
| `Zpix-Regular` | `0x480000` | `0x480040` | 392,196 B（`0x5FC04`） | 2190 | `5a83cc17efd1e926852953326beab32733fd11497e79ae619e8d02a83cdee9ba` |
| `Alibaba PuHuiTi-Light` | `0x4DFC44` | `0x4DFC84` | 81,984 B（`0x14040`） | 560 | `806d08525a6535d5924eb084c3547e01c6c37db768f3024e0fab4bcaa30b8899` |
| `Alibaba PuHuiTi-Light` | `0x4FB7A4` | `0x4FB7E4` | 146,108 B（`0x23ABC`） | 880 | `e1b77728603ca7752b28c46eceb03bca8541116273dc189322c8c1de348ebd1f` |

FTF 容器 64 字节小端头格式如下：

```
0x00	"FTTF"
0x04	字体名（NUL 结尾，剩余填 0）
0x24	u32 TTF 数据长度
0x28	0xFFFFFFFF
0x2C	0x00010001
0x30	u32（2190 / 560 / 880）
0x34..0x3F	全 0
0x40	标准 TTF 数据起点
```

`0x51F2A0` 之后及 `0x520000..0x528884` 存有约 35 KB 无 FTF 头的 1 bpp 图形或字模位图缓存。由于阿里巴巴普惠体属于商业授权字体，绝对禁止公开提取分发该字体区内容。

## 8. 采样时历史状态与空白区现行用途

- **采样基线记录**：`r5`/`r6` 备份完后，早期测试曾在 `ota_0`（`0x20000`）写入测试版 `badapple`（689,872 B，SHA-256 `75b7b45c...`），而 `ota_1` 原厂 `1.3.739`、`otadata`、`nvs` 与 `0x480000` 字库区均完好无损。
- **空白区现行用途（`miaopaper_e2_e2s` v1.2+）**：原厂字库区结束位置（`0x528884`）之后至 `0x800000` 在 dump 中全为 `0xFF`。当前主线阅读器固件 `miaopaper_e2_e2s` 已将 **`0x530000`（魔数头 `"MPOTASTG"`）** 与 **`0x540000..0x72FFFF`（64 KiB 对齐镜像本体）** 划定为原生 BLE 原地自更新暂存区，切勿再将其当作无关空白区写入其他数据。
