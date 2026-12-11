# E2 与 E2S 第三方固件开发经验参考

本文总结在 Paperang E2 和 Paperang E2S（ESP32-S3，8 MiB Flash）上开发自定义阅读固件的实战经验。内容综合了早期原型工程 `badapple`（ESP-IDF v5.4.4）在原厂硬件链路探索期间踩过的底层陷阱，以及当前主线工程 `miaopaper_e2_e2s`（ESP-IDF v6.1.1，版本 `1.2.2`）在双面板兼容、射频复开自愈与原生原地自更新上的定型方案。

## 1. 最核心的十条安全与稳定性准则

1. **绝不覆盖底层和原厂槽**：Bootloader（`0x0`）、分区表（`0x8000`）、NVS（`0x9000`）、`phy_init`（`0x11000`）、原厂字库区（`0x480000..0x528884`）以及原厂固件所在 App 槽永远只读不动。
2. **`otadata` 切换必须耐受损坏与重复序列**：不要假设两条 `otadata` 记录状态互为镜像，切回原厂算法必须读取两扇区合法 `seq` 中的最大值加一，只擦写不持有最高 `seq` 的那个扇区并逐字校验写入。
3. **`ble_gap_adv_start()` 返回 0 不代表射频在发包**：验证 BLE 必须用外部扫描器实扫或直接连接验证；当关闭蓝牙并反初始化 BT 控制器后再重新开启时，ESP32-S3 上存在射频数字寄存器未恢复的问题（详见第 4 节）。
4. **NimBLE 的 GAP 启停必须线程安全地局限在 host 事件上下文中**：界面任务或按键任务只负责投递事件或设置状态标志，不跨线程裸调 GAP 接口。
5. **`app_main` 中蓝牙、SD 卡与电子纸初始化互不阻塞**：任何外设初始化失败只记录状态并降级运行（例如存储报错界面保留蓝牙和恢复原厂入口），不要用 `ESP_ERROR_CHECK` 直接中止启动。
6. **冷启动首帧电子纸必须执行全刷**：直接以局部刷新起步会因为黑白双 RAM 基准无效导致整屏不显示或残缺。
7. **面板物理刷新上限与真实耗时**：BOE 实测全刷约 1,312 ms（`0x20` 后 1,266 ms），局刷约 454 ms，局刷稳定帧率上限为 2 fps（500 ms 间隔）；3 fps 及以上帧率在 BOE 上必撕裂。
8. **`0x530000` Flash 空白区的演进用途**：早期原型 `badapple` 曾借用 `0x530000` 存放外部动画帧；现行 `miaopaper_e2_e2s` v1.2+ 已将 `0x530000`（魔数头）与 `0x540000`（64 KiB 对齐镜像本体）固定占用为原生 BLE 原地自更新暂存区，严禁向此处混写其它业务数据。
9. **低功耗与深睡必须先做引脚防倒灌隔离**：进入深睡前务必关闭 BLE 协议栈与 AW2023 I2C 总线、使面板进入深睡并将 SPI/SDMMC 信号线置为浮空输入，同时精确锁存外设供电引脚并在唤醒最早阶段解除 `gpio_hold`。
10. **利用面板与返回值构建自观测链路**：在无 UART 连接环境下，关键初始化阶段码、面板族（BOE 或 OED）与回归计数应直接反馈在界面与无线查询接口中。

## 2. Flash 布局、镜像格式与 OTA 策略演进

### 2.1 真实 Flash 分区结构（GD25Q64，8 MiB）

运行时以芯片 Flash 内 `0x8000` 的实际分区表为准，不要使用本地构建表去刷机（也不要运行 `idf.py flash`）：

| 分区 | 偏移地址 | 分区大小 | 开发约束 |
|---|---|---|---|
| `nvs` | `0x009000` | `0x006000` | 只读或完全不碰，内含出厂 `sn`、`key`、`bind`、`cal_data` |
| `otadata` | `0x00F000` | `0x002000` | 仅 `recovery_stock_commit()` 写入，用于切换回原厂槽 |
| `phy_init` | `0x011000` | `0x001000` | 原厂只读校准槽 |
| `ota_0` | `0x020000` | `0x1F0000` | App-only 槽 0（最大约 1.94 MiB） |
| `ota_1` | `0x210000` | `0x1F0000` | App-only 槽 1 |
| 原厂字库区（表外） | `0x480000` | `0x0A8884` | 原厂裸读取字体区，严格禁止覆盖 |
| 原地 OTA 暂存区 | `0x530000` | 最多 `0x200000` | `miaopaper_e2_e2s` v1.2+ 专用：`0x530000` 魔数头，`0x540000` 镜像 |

### 2.2 `otadata` 结构与恢复原厂算法

每扇区 32 B `esp_ota_select_entry_t` 包含 `ota_seq`（4 B）、`seq_label`（20 B）、`ota_state`（4 B，正常为 `0xFFFFFFFF` UNDEFINED）与 `crc`（4 B）。`crc` 仅对前 4 字节 `ota_seq` 计算 `esp_rom_crc32_le(UINT32_MAX, &seq, 4)`。切回原厂时从两扇区中选合法且 `ota_seq` 较大者加一并推至 `(seq - 1) % 2 == stock_slot`，然后擦除旧 `seq` 较小的另一扇区写入新记录，保证任意时刻至少有一条完好回退记录。提交前必须对原厂槽校验镜像魔数 `0xE9`、描述符魔数 `0xABCD5432`、`esp_image_verify`、芯片型号以及 `project_name == "paperang_e2"`。

### 2.3 OTA 升级路径对比

- **早期原厂辅助策略（如 `badapple`）**：第三方固件自身不带蓝牙 OTA 写操作，每次更新先切回原厂槽，借用原厂 A5 服务写入另一槽后再切换回来。
- **现行原地自更新策略（`miaopaper_e2_e2s` v1.2+）**：通过 `0x50..0x54` 协议将新镜像写至 `0x530000` 和 `0x540000` 暂存区，经 5 重校验确认全部一致且电量充足后，停用全部外设并在纯 IRAM 关 Cache 状态下调用芯片 Mask ROM SPI Flash 函数原地覆写当前第三方运行槽并软复位，整个过程完全不改动 `otadata` 与另一槽的原厂镜像（详细规范见 [PROTOCOL.md](PROTOCOL.md)）。

## 3. 电子纸面板驱动与双面板兼容关键细节

- **硬件参数**：逻辑缓冲 250×122（行宽 32 B，bit 1 为白）；面板实际传输 RAM 为 250 行 × 16 B（4,000 B），由驱动旋转加 Y 轴镜像映射，每行高 128 bit 的末尾 6 bit 填白。SPI 使用 `SPI3_HOST`（3 线半双工模式 0，10 MHz），手动控制 CS=GPIO40，传输回调按 `user` 参数驱动 DC=GPIO39，RST=GPIO48，BUSY=GPIO47，MOSI=GPIO41，SCLK=GPIO42。
- **BOE（type 1）驱动**：全刷总时长实测约 1,312 ms（发送 `0x20` 后约 1,266 ms）；局刷 `0x24` 新图 + `0x22 0xFC` + `0x20` 在 454 ms 回到空闲。早期固件中在 126 ms 就过早将 `0x26` 基准回写导致被繁忙面板丢弃，从而引起严重残影。必须改用严格连续 10 ms 低电平等待（`wait_idle_ms()`）确认 BUSY 彻底空闲后，再执行 `0x26` 基准回写；28 s 全刷延迟同样来自旧 `wait_reaction()` 等错方向的软件空等待，修复后全刷恢复约 1.3 s。
- **OED（JD79653，type 3）E2 黑屏根因与定型驱动**：E2 与部分 E2S 实机使用 OED 面板。旧 `badapple` 原型误将 5 张 56 B 表删减为 4 张 55 B 表（丢掉了首字节 `0x01` 与 `0x21` WW 表），导致刷入 E2 后直接黑屏。`miaopaper_e2_e2s`（`v1.2.1` 起）严格按照原厂 E2 `1.3.759` 反汇编修复：采用 `wdata_each()` 逐字节写入控制参数及 **5 张完整 56 B LUT**（含首字节 `0x01`），刷新只写 `0x13`（不写 `0x10`），发 `0x17 0xA5` 后按 **BUSY_N 低电平为忙、高电平为空闲** 等待连续 10 ms 高电平（未见拉低则按 800 ms 原厂保护窗兜底），并在前后补发 `0x41 0x07`。
- **面板硬件深睡**：`epd_deep_sleep()` 不可空置。BOE 需发送 `0x10 0x01`；OED 需发送 `0x41 0x07` 与 `0x07 0xA5`；随后必须卸载 SPI3 设备并把 6 根 EPD GPIO 全部重设为浮空输入，否则深睡时漏电。

## 4. BLE、射频重启恢复与硬件外设坑点

### 4.1 冷启动 PHY 校准与关后再开射频自愈

1. **NVS PHY 读取边界与蓝牙开启期 PM 策略**：由于绝对禁止初始化或改写原厂 NVS 分区，`CONFIG_ESP_PHY_CALIBRATION_AND_DATA_STORAGE` 常保持关闭状态。ESP32-S3 在关闭 `CONFIG_PM_SLP_IRAM_OPT` 时，Auto Light Sleep 的退出开销约 `8.6 ms`，而 BLE Modem Sleep 的定时唤醒提前量仅 `1.8 ms`，二者并存会导致深睡唤醒或轻睡重启蓝牙后射频唤醒失步哑火；同时打开 `CONFIG_PM_POWER_DOWN_CPU_IN_LIGHT_SLEEP` 也会引发轻睡后重开蓝牙 PHY/I2C 外设异常。因此固件对齐原厂 `1.3.739` 关闭 `CONFIG_BT_CTRL_MODEM_SLEEP` 与 `CONFIG_PM_POWER_DOWN_CPU_IN_LIGHT_SLEEP`，使蓝牙按需开启期间（最多 2–10 分钟）由控制器持有 `btLS` 与应用侧 `mp_ble_run`（禁轻睡 + CPU 240 MHz）锁共同稳定射频与协议栈运行，并同步控制原厂蓝牙使能脚 `GPIO3`（开启前置高稳态 10 ms、关闭后置低 10 ms）且在二次拉起后显式固化 `+9 dBm`（`ESP_PWR_LVL_P9`）发射功率；蓝牙关闭时彻底卸载协议栈并释放全部 PM 锁，随后 10 秒自动切入 Deep Sleep 保持微安级待机功耗。
2. **ESP32-S3 彻底停栈后的 PHY 恢复（`v1.2.2` / `v1.3` 修复）**：在 ESP-IDF v6.1.1 上，如果关闭蓝牙时执行了 `nimble_port_stop()`、`nimble_port_deinit()` 并停掉了 BT 控制器与 Modem 电源域，再次调用 `mp_ble_start()` 时常出现广播虽返回 0 但空中无信号发出的故障。根因在于控制器关闭释放了 PHY 数字寄存器备份缓冲区且 ESP32-S3 漏调 `phy_init_flag()`，导致重新拉起 Modem 时未重建频点表与寄存器基线。定型解决方案（见 `main/mp_ble.c`）：
   - 首次初始化阶段调用 `esp_phy_modem_init(SLEEP_MODEM_BT)` 钉住 84 B PHY 数字寄存器备份缓冲区；
   - 每次 `mp_ble_stop()` 停控并关闭 Modem 后对称调用 `ble_svc_gatt_deinit()` 与 `phy_init_flag()` 重置就绪标记，使下次重新上电时先重建 RF 频点表并恢复 21 个 PHY 数字寄存器；
   - 在启停与初始化关键期持有 `ESP_PM_CPU_FREQ_MAX`（240 MHz）与 `ESP_PM_NO_LIGHT_SLEEP` 锁，同步等待超时时间放宽至 `3000 ms` 并严格核对底层 `ble_gap_adv_active()` 真实态，未拉起即完整回滚并报错；
   - 主广播包（29 B）中同时直接携带完整设备名 `MPP_E2S` 与 `0x181A` Service Data，并将广播间隔缩短为 `100 ms`（`160 * 0.625 ms`），大幅提高手机被动扫描首包发现率。

### 4.2 按键、背光、充电与时钟硬件经验

- **五键实际物理引脚映射**：GPIO2 为左键 `◀`（`KEY_PREV`）、GPIO6 为右键 `▶`（`KEY_NEXT`）、GPIO4 为胶囊菜单键 `▭`（`KEY_FUNC`）、GPIO7 为取消键 `×`（`KEY_MENU`）、GPIO8 为确认键 `○`（`KEY_OK`），全部低电平有效。原厂配置并未开启硬件内部上拉，但固件中启用 GPIO 内部上拉与空闲低电平中断轻睡唤醒表现稳定可靠。
- **E2 与 E2S 背光自适应及休眠自愈**：E2S 搭载 AW2023 三通道驱动（I2C 地址 `0x45`，chip ID `0x09`，SDA=GPIO35，SCL=GPIO18，100 kHz 内部上拉），E2 硬件无此芯片。固件避免使用容易与 STANDBY/弱上拉冲突的 0-byte `i2c_master_probe()`，改为开机直读 `REG 0x00` 校验芯片 ID `0x09`，冷启动无应答立即干净移除设备并销毁 I2C 总线且禁用全部背光界面与手势，可同一份 `.bin` 通刷 E2 和 E2S。针对 ESP32-S3 开启 `CONFIG_PM_SLP_DISABLE_GPIO=y` 自动轻睡导致 `GPIO35`/`RTC_GPIO18` 引脚隔离、`i2c_master_bus_rm_device()` 在异常总线状态拒删设备造成 I2C 端口泄漏、以及芯片 `i2c_master_bus_reset()` 假成功缺陷：固件保证仅在持有 `ESP_PM_NO_LIGHT_SLEEP` 锁时维持 I2C 总线存活，重建前先解除 `RTC_GPIO18` 锁存与模拟态并先 reset 再删设备防泄漏，关背光/锁屏待机/深睡前无条件销毁总线（且不重复打扰已入 STANDBY 芯片）；对跨深睡 `s_rtc.has_backlight` 已明确记录为 E2S 的实机，早检阶段仅温和探测并交 `mp_app_boot()` 完整重试，即便发生瞬态 I2C 探测失败也严禁降级成 E2 隐藏设置项或屏蔽长按 `▭` 浮窗。
- **电源与充电控制**：GPIO45 为电池分压电路使能脚（采样时短暂拉高，深睡前必须拉低并锁存防漏电）；GPIO5 为充电插入检测输入脚（低电平表示正在充电，可用于中断亮屏和深睡 EXT1 唤醒，但在充电中切忌继续把 GPIO5 放进低电平唤醒掩码以免秒醒循环）；GPIO34 为内置 SD NAND 供电开关（低电平供电、高电平断电，轻睡期间需要 `gpio_hold_en(34)` 维持低电平防止掉卡，深睡前卸载并置高锁存同时把 6 根 SDMMC 信号线置浮空防 ESD 倒灌）。
- **外部 32.768 kHz 晶振与跨休眠时钟精度**：原厂 `1.3.739` 未配外置 I2C RTC 芯片，且空置 `GPIO15`/`GPIO16` 给外部 32.768 kHz 晶振。针对 ESP-IDF v6.1.1 新增的 `±500 ppm` 严苛晶振校验门限、退回内部 RC 后 10 周期睡前重校伴随休眠 RTC 域降压导致慢走，以及 `settimeofday()` / 睡前重复调用 `esp_sync_timekeeping_timers()` 引入的偏移跳变，现行固件已全面收敛为自适应慢时钟与快速唤醒流水线：`sdkconfig.defaults` 采用 `CONFIG_RTC_CLK_CAL_CYCLES=512` 将冷启动校验耗时减半，并在未知硬件态下由 `mp_clock_hw_kick_xtal32k()` 预热晶振、首帧提交后的墨水屏物理全刷并行窗口内经 `mp_clock_hw_finalize_slow_clk()` 按 `1024` 周期精校锁定 `XTAL32K`；若确认未焊 32k 晶振则关闭起振驱动改切 `RC_FAST_D256`（启用休眠 `NODROP` 稳压并在跨深睡唤醒跳过冗余晶振探测及误触重睡前通过 `mp_clock_hw_ensure_rc_fast_for_sleep()` 维持），杜绝 `RC_SLOW` 休眠降压降频；同时通过 `esp_set_time_from_rtc()` 先对齐偏移再写墙钟、移除睡前与 `esp_deep_sleep_start()` 重复的 `esp_sync_timekeeping_timers()` 调用，配合 `ESP_PD_DOMAIN_XTAL32K` 与 SD `/sdcard/mp/clock.bin` 快照保证运行、轻睡与跨深睡持续精准走时。

## 5. 开发与调试实用方法

1. **宿主机模拟闭环**：将纯 C 渲染（`mp_ui.c`、`mp_hints.c`）、分页（`mp_page.c`）、存储（`mp_store.c`）、目录（`mp_toc.c`）、OTA 验证（`mp_ota.c`）、电量滤波（`power_filter.c`）与面板状态机通过 `sim/` 在 Linux 上带 ASan 与 UBSan 编译回归，再把定型代码刷入真机，可极大幅度降低反复擦写真机 Flash 的风险与时间成本。
2. **严控局部改变量与镜像保留**：任何对启动链、时钟源或刷屏时序的修改先保留已知可工作的备份 `.bin` 与原厂恢复测试通道，确保哪怕新逻辑异常也能通过按键或蓝牙切回安全槽。
