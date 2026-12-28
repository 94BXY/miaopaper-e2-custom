# 喵喵机 E2 定制固件 | Miaopaper E2 Custom

基于开源项目 [ZhengXieGang/Miaopaper_e2_e2s](https://github.com/ZhengXieGang/Miaopaper_e2_e2s)（GNU GPLv3）深度定制的 **喵喵机单词卡 E2（ESP32-S3 / 2.13" 250×122 墨水屏 / ES8311 扬声器 / 128 MB SD NAND）** 四合一离线固件与配套安卓 App。

保留原厂双系统安全机制：**只写入 `ota_1` 槽**，绝不破坏 Bootloader、分区表、NVS 与 `ota_0` 原厂系统，随时可在机身【设置】中一键切回原厂固件。

![Miaopaper E2 Custom 界面预览](docs/images/custom_screens.png)

---

## 核心功能

### 1. 四卡片主桌面
`【单词】` `【小说】` `【音乐】` `【设置】`

### 2. 离线小说阅读（【小说】）
- **三档高密点阵字号**：`10px / 12px / 14px` 实时切换（`◀/▶` 调字号，`○` 下一页，`×` 上一页，`▭` 返回，长按 `▭` 打开目录/跳转/横竖屏）。
- **单本支持 15 MB**，配套 App 原生支持 **`.txt` 和 `.epub`**（手机端离线解析 EPUB 章节转码上传）。

### 3. 离线音乐播放器（【音乐】）
- **真机 ES8311 + I2S + 功放驱动**：完整适配 Paperang E2 实机音频硬件，支持内置曲目与 SD 卡音乐。
- **纯静态零动图省电界面**：播放时零逐秒刷屏，不费电。
- **4:1 IMA-ADPCM 高速压缩上传**：App 自动将手机里的 MP3 / M4A / AAC / OGG / WAV 转码为 16 kHz `.ima`（每分钟仅 480 KB），配合 **8 KiB RAM 写缓冲 + 满 MTU 滑动窗口**，蓝牙传输速率大幅提升。
- **任意曲目一键删除**：曲库选中任意歌曲，**长按 `× 叉键`** 即可永久删除（同时支持删 SD 卡歌曲与内置曲目）。

### 4. 离线背单词（【单词】）
- 支持 **看英想中 / 看中想英** 双模式（强反白顶栏与拼写填空区分）、双语例句翻页、点 `○/×` 揭晓释义、长按 `○/×` 改判、生词本复习。
- 自动扫描原厂 `/sdcard/bk/bk0`、`bk1` 目录以及通过 App 导入的 `/sdcard/vocab/*.txt`、`.csv` 自定义词书。

### 5. 3 槽壁纸 + 5 款时钟表盘 + 右键深睡唤醒（【设置】）
- 3 个自定义锁屏壁纸槽（`lock.bin / lock1.bin / lock2.bin`）+ 5 款 1-bit 时钟表盘（极简大字 / 壁纸悬浮卡 / 复古电子表 / 国风书斋历 / 极客仪表盘）。
- **全局 `长按 ▶ 右键` 锁屏**；锁屏/深睡状态下 **`短按 ▶ 右键`** 唤醒显示 5 秒时钟，**`长按 ▶ 右键`** 直接解锁回原界面。

### 6. OED (JD79653) 屏幕快速局刷
- 适配 Paperang E2 OED 面板 5 张 56 字节短波形局刷 LUT 与奇偶交替刷新序列（`~0.3 s` 无黑闪局刷，每累计 10 次局刷自动合并全刷清残影）。

---

## 使用方法

1. 前往 [Releases 页面](https://github.com/94BXY/miaopaper-e2-custom/releases) 下载最新版 `E2SFlash-custom.apk` 与 `miaopaper_e2_e2s.bin`，并在安卓手机上安装 APK。
2. **首次刷入（原厂系统）**：扫描并连接 `Paperang_E2`，选择 `miaopaper_e2_e2s.bin` 刷入即可。
3. **后续原地升级（免复原原厂）**：在 E2 进入 **【设置】→ 蓝牙 → 开**，App 中重新扫描并连接 **`MPP_E2S`**，直接选择新版 `miaopaper_e2_e2s.bin` 即可无线 OTA 覆盖升级。

---

## 五键统一说明

- `◀ 左键`（GPIO2） / `▶ 右键`（GPIO6）
- `▭ 胶囊键`（GPIO4）
- `○ 圆键`（GPIO8） / `× 叉键`（GPIO7）

---

## E2 实机硬件引脚补充（供开发者参考）

| 外设 | 引脚 / 参数 |
| --- | --- |
| ES8311 I2C | `I2C_NUM_0`，`SDA=GPIO35`，`SCL=GPIO18`，7-bit 地址 `0x18` |
| I2S 音频总线 | `MCLK=GPIO21`，`BCLK=GPIO17`，`WS=GPIO33`，`DOUT=GPIO38`（`MCLK = 256 × fs`） |
| 音频芯片供电 | `GPIO37`（低电平 `0` 通电，高电平 `1` 断电） |
| 扬声器功放 `PA_EN` | `GPIO46`（高电平 `1` 开启，低电平 `0` 静音） |
| 右键深睡唤醒 | `GPIO6`（`▶ 右键`，EXT1 低电平唤醒） |

---

## 目录结构

- `firmware/e2_e2s_mp/` — ESP-IDF v6.1 ESP32-S3 定制固件源码
- `app/E2SFlash/` — 配套 Android 刷机、传书（TXT/EPUB）、传壁纸、传音乐、导入词书 App 源码
- `.github/workflows/` — GitHub Actions 自动编译 `.bin` 与 `.apk` 工作流
- `docs/` — 上游硬件与协议参考文档

---

## 致谢与协议

- 感谢上游开源项目 [ZhengXieGang/Miaopaper_e2_e2s](https://github.com/ZhengXieGang/Miaopaper_e2_e2s) 提供的底层驱动、双系统安全恢复与 BLE 传输基础。
- **特别感谢社区贡献者 B站 `@不了解地`** 贡献 `v1.6.0`（固件 v95 / E2 工具箱 v26）大幅增强：新增工具/计时/游戏/休闲/诗书五大应用组（含深睡唤醒闹钟与 5 款墨水屏游戏）、10 槽壁纸与定时刷屏时钟、批量传书预检、音乐断点续播与 ~100 KB/s 高速传输等特性（完整包见 [v1.6.0 Release](https://github.com/94BXY/miaopaper-e2-custom/releases/tag/v1.6.0)）。
- 本项目沿用 **GNU General Public License v3.0 (GPLv3)** 开源协议，详见 [LICENSE](LICENSE)。
