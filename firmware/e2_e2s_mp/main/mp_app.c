/* mp_app.c — 应用状态机（CLOCK/SELECT/READ/SETTINGS/ABOUT/LOCK/EMPTY/ERROR/
 * RESTORE/BOOK_INFO/JUMP/DELETE/TIME_SET/TIME_DONE）。
 *
 * 所有权（PORT_SPEC §10.1）：本文件是 mp_store_* 的唯一调用者、display_post 的唯一
 * 调用者、按键归约与恢复流程的唯一实现。BLE 只会把包投进 mp_ble 的队列，由本任务
 * 抽出（mp_app_run 第一步）——因此 mp_store 永远单任务访问。
 *
 * 冻结的行为来源：
 *   - 按键矩阵：PORT_SPEC §2.4（Miaopaper 的三手势：CLICK / LONG / OK 双击）
 *   - OK 的 350 ms 多击门：PORT_SPEC §2.3（逐行照抄那段伪代码；READ 上双击=上一页）
 *   - 文案：docs/COPY_DECK.md（逐字；本文件只放 COPY_DECK 里有的字符串）
 *   - 刷新：PORT_SPEC §5（scene_commit / page_commit；锁屏与错误页 force_full=1）
 *   - 恢复原厂：PORT_SPEC §8（probe 通过才进确认页；确认页真的上屏才 armed；
 *     armed 之后还要见到新的 OK DOWN 才接受 OK LONG 提交）
 *   - 存储：只写 /sdcard/mp（全部经 mp_store_*）；不碰 NVS / 内部 flash / 分区表；
 *     otadata 只有 recovery_stock_commit() 会写。
 *
 * 按键结论（§2.1）：五键都只在 CLICK/LONG 上动作；DOWN 不产生动作（只用来取消
 * 别的键的待发 OK 单击 / 记录 restore_key_ok）；REPEAT 一律丢弃。
 *
 * 屏上不出现 MENU/OK/FUNC/PREV/NEXT 等键名：底栏由 mp_ui_render() 调
 * mp_hints_for()/mp_hints_draw() 画键帽图标（本文件不直接画底栏）。
 */
#include "mp_app.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_newlib.h"
#include "sdkconfig.h"
#ifdef CONFIG_PM_ENABLE
#include "esp_pm.h"
#endif
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp_heap_caps.h"
#include "esp_vfs_fat.h"

#include "driver/gpio.h"
#include "driver/rtc_io.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "board.h"
#include "display.h"
#include "input.h"
#include "mp_audio.h"
#include "mp_backlight.h"
#include "mp_clock_hw.h"
#include "mp_custom.h"
#include "mp_extra.h"
#include "mp_guard.h"
#include "mp_hints.h"
#include "mp_ltvox.h"
#include "mp_ota.h"
#include "mp_page.h"
#include "mp_store.h"
#include "mp_toc.h"
#include "mp_tts.h"
#include "mp_ui.h"
#include "mp_wifi.h"
#include "mp_net.h"
#include "mp_chess_net.h"
#include "power.h"
#include "rc_common.h"
#include "reader_cfg.h"
#include "recovery.h"
#include "storage.h"
#include "text.h"

/* 五键功能语义宏（对齐物理键位：左/右/胶囊菜单/○确认/×取消）。 */
#define MP_KEY_LEFT   KEY_PREV  /* GPIO2: 左 ◀ */
#define MP_KEY_RIGHT  KEY_NEXT  /* GPIO6: 右 ▶ */
#define MP_KEY_MENU   KEY_FUNC  /* GPIO4: 胶囊菜单 ▭ */
#define MP_KEY_OK     KEY_OK    /* GPIO8: 确认 ○ */
#define MP_KEY_CANCEL KEY_MENU  /* GPIO7: 取消/返回 × */

static const char *TAG = "mp_app";

/* mp_page.h 与 mp_store.h 都定义这两个宏；值必须一致（C 允许同值重复定义）。 */
_Static_assert(MP_ENC_ASCII == 0, "MP_ENC_ASCII drifted");
_Static_assert(MP_ENC_GB2312 == 1, "MP_ENC_GB2312 drifted");
_Static_assert(MP_FB_BYTES == READER_FB_BYTES, "frame size drifted");
_Static_assert(MP_TITLE_MAX == MP_BLE_TITLE_MAX, "title length drifted");

/* 未同步时的默认时间：2026-01-01 00:00:00（PORT_SPEC §7.5）。 */
#define MP_TIME_DEFAULT_UNIX 1767225600u
#define MP_TIME_DEFAULT_YEAR 2026
#define MP_TIME_DEFAULT_WEEK 4       /* 2026-01-01 = 周四（1=周一 … 7=周日） */
#define MP_TIME_MIN_VALID_UNIX 946684800u   /* 2000-01-01 00:00:00 */
#define MP_TIME_MAX_VALID_UNIX 4102444800u  /* 2100-01-01 00:00:00 */

/* 进度落盘节流：mp_app.h 已给 MP_POS_FLUSH_MS。 */

mp_app_state_t mp_app_state;

/* ------------------------------------------------------------------ *
 * 私有状态
 * ------------------------------------------------------------------ */

static const char *const k_week_cn[8] = {"", "周一", "周二", "周三",
                                         "周四", "周五", "周六", "周日"};

/* 帧 / 锁图：.bss（PORT_SPEC §9.7：4000 B 不许放栈上）。 */
static uint8_t s_fb[MP_FB_BYTES];
static uint8_t s_lock_img[MP_BLE_LOCK_BYTES];
static uint8_t s_lock_valid;
static uint8_t s_lock_up_slot;   /* 本次锁屏图上传的目标壁纸槽 0..9 */

/* 视图模型（~800 B，静态以避免吃主任务栈）。 */
static mp_ui_state_t s_ui;

/* 动态书库列表：仅缓存 DONE 槽号（每本 2 B），标题渲染时按可见 4 行窗口现读。 */
static uint16_t *s_done;
static uint16_t s_done_cap;
static uint16_t s_done_n;

/* 当前书的渲染属性（mp_app_state 里没有 enc/title 字段）。 */
typedef struct {
    uint16_t idx;
} book_ctx_t;
static book_ctx_t s_book_ctx;
static uint8_t s_book_enc = MP_ENC_ASCII;
static uint8_t s_title_enc = MP_STR_ASCII;
static char s_book_title[MP_TITLE_MAX + 1];
static uint16_t s_book_chars_k;      /* mp_store 目录项里的字数/1024 */

/* 走时。s_year 只用于闰年二月（PORT_SPEC §7.5 不重算 year，0xDD 会重发）。 */
static uint16_t s_year = MP_TIME_DEFAULT_YEAR;
static uint32_t s_day_index;         /* unix/86400，用于跨日进位 */

/* BLE 时间同步（host 任务写、app 任务读；先拷贝再清标志）。 */
static volatile uint8_t s_time_flag;
static mp_time_t s_time_inbox;
static volatile uint8_t s_conn_lost; /* 断连事件：会话要被回收 */
static volatile uint8_t s_conn_up;   /* 刚连上：2 s 后主动发一次 0x19（§7.6） */
static uint8_t s_status_pending;
static uint32_t s_status_due_ms;

/* BLE 上传会话（同一时刻只允许一个；WiFi HTTP 上传复用同一会话状态）。 */
enum { UP_NONE = 0, UP_BOOK, UP_FONT, UP_LOCK, UP_OTA, UP_MEDIA };
static uint8_t s_up_kind;
static uint16_t s_up_slot = MP_SLOT_INVALID;
static uint32_t s_up_written;
static uint32_t s_up_total;
static uint32_t s_up_notified;
static uint32_t s_up_chars;          /* 实时统计的字数（信息页用） */
static uint8_t s_up_enc;
static uint8_t s_up_gbk_lead;
static uint32_t s_ota_seq_last_written;
static uint32_t s_ota_seq_last_ms;

/* 错误页种类（MP_SCREEN_ERROR 的三种来源，PORT_SPEC §1.9.7 / COPY_DECK §2.8/§2.10）。 */
enum { ERR_NONE = 0, ERR_STORAGE, ERR_RECOVERY, ERR_DISPLAY };
static uint8_t s_error_kind;
static int s_error_rc;
/* 打开某本书失败（文件不存在/损坏）时的槽号：错误页长按 × 可删除这条失效目录。 */
static uint16_t s_open_fail_slot;
static bool s_open_fail_valid;

/* 电量与充电去重（用于 0x2A19 / 广播 / 插入充电器弹窗触发）。 */
static uint8_t s_last_batt;
static uint8_t s_batt_valid;
static uint8_t s_last_charging;

static uint8_t s_dirty;
static uint8_t s_booted;
static uint8_t s_stats_dirty;
static uint32_t s_read_ts_ms;
static uint16_t s_read_rem_ms;
static uint16_t s_read_page_secs; /* 当前页连续活跃阅读已累计秒数（封顶 MP_READ_PAGE_MAX_S） */
static uint8_t s_read_tracking;
static uint32_t s_stats_last_save_ms;
static TaskHandle_t s_app_task;
static uint32_t s_ble_recover_ms;      /* BLE 看门狗：下次允许重拉协议栈的时刻 */

/* 跨深睡保持状态：保存在 RTC 慢速内存（重启清零、深睡保留）。 */
#define MP_RTC_MAGIC 0x4D505333u
RTC_DATA_ATTR static struct {
    uint32_t magic;
    uint8_t deep_locked;       /* 1 = 由锁屏进入深睡，醒来按需回原画面 */
    uint8_t locked_from_read;  /* 1 = 唤醒后直接恢复上次阅读页 */
    uint16_t book_idx;
    uint8_t time_synced;       /* 1 = POSIX RTC 已初始化，可跨深睡连续走时 */
    uint8_t clock_calibrated;  /* 1 = 时间曾对时/恢复过，允许落盘 clock.bin */
    uint8_t has_backlight;     /* 1 = E2S 探测到 AW2023 背光芯片，唤醒后保留 E2S 背光适配提示 */
    uint8_t no_xtal32k;        /* 1 = 确认硬件无外部 32.768 kHz 晶振，休眠须保持 RC_FAST_D256 */
    uint32_t char_pos;
} s_rtc;
static uint8_t s_no_xtal32k;           /* 缓存本机是否确认缺少外部 32.768 kHz 晶振 */
static uint8_t s_woke_unlock;          /* 本次冷启动是否通过长按 ▶ 从锁屏深睡成功解锁 */
static uint8_t s_woke_show_time;       /* 本次冷启动是否通过短按 ▶ 从锁屏深睡唤醒看时间 */
static uint8_t s_woke_charge;          /* 本次冷启动是否由插充电器 EXT1 唤醒 */
static uint8_t s_woke_timer;           /* 本次冷启动是否由 RTC 定时唤醒（锁屏刷新/闹钟） */
static uint8_t s_woke_alarm;           /* 定时唤醒时是否命中闹钟 */
static uint32_t s_clock_saved_unix;    /* 上次写入 /sdcard/mp/clock.bin 的时间戳 */
/* RTC 慢时钟运行期周期重校准：无外部 32k 晶振时内部 RC 随温度漂移，
 * 定期用 1024 周期重校可抑制走时误差（原厂同为 1024 周期校准）。 */
#define MP_CLK_RECAL_PERIOD_MS 300000u
static uint32_t s_clk_recal_due_ms;
static uint8_t s_lock_ok_down;         /* 浅锁屏态正在按住 ○ 键等待满 1 秒唤醒 */
static uint32_t s_lock_ok_down_ms;     /* 浅锁屏态 ○ 键按下时刻 */
static uint8_t s_lock_unlock_swallow_ok; /* 浅锁屏 1 秒解锁后吞掉同一按住周期内残留 LONG/CLICK */
static uint8_t s_store_preloaded;      /* 由 main.c 标记 mp_store_init 已完成，boot 消费一次后清零 */

/* ---- 隐藏时钟界面（长按 ○+× 进入；界面内持续按住 ○+× 5 秒退出；屏上无退出提示） ----
 * 状态只驻留 RAM，不写 NVS/SD/RTC：拔电池或掉电重启后清零，开机固定回主桌面 HOME。 */
#define MP_CLOCK_HIDDEN_ENTRY_MS 800u    /* 两键同时按住满 800 ms 进入（与单键长按一致） */
#define MP_CLOCK_HIDDEN_EXIT_MS  5000u   /* 界面内持续按住 ○+× 满 5 秒才退出 */
#define MP_CLOCK_COMBO_POLL_MS   50u     /* 组合键按住期间 tick 轮询间隔 */
static uint8_t s_clock_hidden;           /* 1 = 隐藏时钟界面激活 */
static uint8_t s_clock_hidden_prev_screen; /* 进入前所在屏幕，退出时返回 */
static uint8_t s_combo_holding;          /* 1 = ○+× 正同时按住（计时中） */
static uint32_t s_combo_start_ms;        /* ○+× 同时按住的起始时刻 */
static uint8_t s_combo_fired;            /* 1 = 本次按住已触发过进入/退出，松手前不再重复 */
static uint32_t s_combo_swallow_until_ms; /* 组合按住及松手后短时间内吞掉 ○/× 单击 */

/* ---- 朗读（esp-tts）模式会话 ---- */
static bool s_tts_read;                /* 1 = 连续朗读：每页播完自动翻下一页，锁屏后继续 */
static char s_toast_text[64];
static uint32_t s_toast_until_ms;
static void tts_toast(const char *msg);
static void tts_stop_all(void);
static void tts_toggle(void);
static void tts_speed_cycle(void);

#ifdef CONFIG_PM_ENABLE
static esp_pm_lock_handle_t s_pm_cpu_lock;
static esp_pm_lock_handle_t s_pm_nosleep_lock;
static uint8_t s_pm_upload_held;
#endif

/* 视图文本缓冲（mp_ui_state 只存指针；同一时刻只渲染一屏）。 */
static char s_buf_date[48];
static char s_buf_mid[24];
static char s_buf_space[64];
static char s_buf_set[16][32];
static char s_buf_about[4][72];
static char s_buf_info[96];
static char s_buf_info_act[MP_INFO_ACT_ROWS][32];
static char s_buf_select[MP_LIST_ROWS][MP_TITLE_MAX + 1];

/* 章节目录页窗口缓存：仅保存当前屏幕可见 4 行，不在 RAM 常驻整本目录。 */
static mp_toc_entry_t s_toc_win[MP_LIST_ROWS];
static uint16_t s_toc_win_scroll;
static uint8_t s_toc_win_n;
static uint8_t s_toc_win_valid;

/* ------------------------------------------------------------------ *
 * 小工具
 * ------------------------------------------------------------------ */

static uint32_t now_ms(void)
{
    return (uint32_t)rc_now_ms();
}

void mp_app_set_no_xtal32k(bool no_xtal)
{
    s_no_xtal32k = no_xtal ? 1u : 0u;
    if (s_rtc.magic == MP_RTC_MAGIC) {
        s_rtc.no_xtal32k = s_no_xtal32k;
    }
}

bool mp_app_known_no_xtal32k(void)
{
    return (s_rtc.magic == MP_RTC_MAGIC && s_rtc.no_xtal32k != 0u);
}

static void IRAM_ATTR app_wake(void)
{
    if (s_app_task == NULL) {
        return;
    }
    if (xPortInIsrContext()) {
        BaseType_t hp = pdFALSE;
        vTaskNotifyGiveFromISR(s_app_task, &hp);
        if (hp) {
            portYIELD_FROM_ISR();
        }
    } else {
        xTaskNotifyGive(s_app_task);
    }
}

static void ble_touch(uint32_t now)
{
    mp_app_state.ble_active_ms = now;
}

static void upload_pm_acquire(void)
{
#ifdef CONFIG_PM_ENABLE
    if (s_pm_upload_held) {
        return;
    }
    if (s_pm_cpu_lock) {
        (void)esp_pm_lock_acquire(s_pm_cpu_lock);
    }
    if (s_pm_nosleep_lock) {
        (void)esp_pm_lock_acquire(s_pm_nosleep_lock);
    }
    s_pm_upload_held = 1;
#endif
}

static void upload_pm_release(void)
{
#ifdef CONFIG_PM_ENABLE
    if (!s_pm_upload_held) {
        return;
    }
    s_pm_upload_held = 0;
    if (s_pm_nosleep_lock) {
        (void)esp_pm_lock_release(s_pm_nosleep_lock);
    }
    if (s_pm_cpu_lock) {
        (void)esp_pm_lock_release(s_pm_cpu_lock);
    }
#endif
}

/* 锁存分压控制(GPIO45=低)与 SD 电源脚(GPIO34=高)，并释放 SD 数据线上拉防倒灌漏电。
 * 不调用 gpio_deep_sleep_hold_en()，避免全局锁死无关数字脚与外设引脚。 */
static void sleep_hold_power_pins(void)
{
    gpio_deep_sleep_hold_dis();

    /* SD 卡已通过 GPIO34=1 断电，将 6 根 SDMMC 信号线置浮空输入防止经 ESD 二极管倒灌漏电。 */
    static const gpio_num_t sd_pins[] = {
        (gpio_num_t)BOARD_SD_PIN_CLK, (gpio_num_t)BOARD_SD_PIN_CMD,
        (gpio_num_t)BOARD_SD_PIN_D0,  (gpio_num_t)BOARD_SD_PIN_D1,
        (gpio_num_t)BOARD_SD_PIN_D2,  (gpio_num_t)BOARD_SD_PIN_D3,
    };
    for (size_t i = 0; i < sizeof(sd_pins) / sizeof(sd_pins[0]); i++) {
        (void)gpio_reset_pin(sd_pins[i]);
        (void)gpio_set_pull_mode(sd_pins[i], GPIO_FLOATING);
    }

    /* 同步彻底浮空背光 I2C 引脚并关闭内部上拉，防止深睡期间向断电外设倒灌漏电。 */
    mp_backlight_pins_float();

    /* 先解除运行期锁存状态，再精确锁存分压使能(低)与 SD 电源(高)两脚。 */
    (void)gpio_hold_dis(BOARD_VBAT_EN_GPIO);
    (void)gpio_hold_dis(BOARD_SD_PWR_GPIO);
    (void)gpio_set_direction(BOARD_VBAT_EN_GPIO, GPIO_MODE_OUTPUT);
    (void)gpio_set_level(BOARD_VBAT_EN_GPIO, 0);
    (void)gpio_set_direction(BOARD_SD_PWR_GPIO, GPIO_MODE_OUTPUT);
    (void)gpio_set_level(BOARD_SD_PWR_GPIO, 1);
    (void)gpio_hold_en(BOARD_VBAT_EN_GPIO);
    (void)gpio_hold_en(BOARD_SD_PWR_GPIO);
}

/* 构造锁屏深睡 EXT1 唤醒掩码（定制映射：右键 ▶ GPIO6 唤醒，短按看时间、长按解锁）：
 *   - 未充电（GPIO5=高）：同时监听右键 GPIO6 与充电检测 GPIO5，插线即可唤醒；
 *   - 充电中（GPIO5=低）：仅监听右键 GPIO6，防止低电平 GPIO5 触发秒醒循环。 */
static uint64_t sleep_lock_wake_mask(void)
{
    uint64_t mask = (1ULL << BOARD_KEY_NEXT_GPIO);
    gpio_config_t chg_cfg = {
        .pin_bit_mask = 1ULL << BOARD_CHARGE_DET_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    (void)gpio_config(&chg_cfg);
    if (gpio_get_level(BOARD_CHARGE_DET_GPIO) != 0) {
        mask |= (1ULL << BOARD_CHARGE_DET_GPIO);
    }
    return mask;
}

/* 配置 EXT1 低电平唤醒并进入 deep sleep（永不返回）。
 * timer_s > 0 时同时启用 RTC 定时唤醒（锁屏定时刷新 / 闹钟）。 */
static void __attribute__((noreturn)) enter_ext1_deep_sleep(uint64_t wake_mask, uint32_t timer_s)
{
    if (wake_mask & (1ULL << BOARD_CHARGE_DET_GPIO)) {
        (void)rtc_gpio_hold_dis(BOARD_CHARGE_DET_GPIO);
        (void)rtc_gpio_init(BOARD_CHARGE_DET_GPIO);
        (void)rtc_gpio_set_direction(BOARD_CHARGE_DET_GPIO,
                                     RTC_GPIO_MODE_INPUT_ONLY);
        (void)rtc_gpio_pulldown_dis(BOARD_CHARGE_DET_GPIO);
        (void)rtc_gpio_pullup_en(BOARD_CHARGE_DET_GPIO);
    }
    if (wake_mask & (1ULL << BOARD_KEY_NEXT_GPIO)) {
        (void)rtc_gpio_hold_dis(BOARD_KEY_NEXT_GPIO);
        (void)rtc_gpio_init(BOARD_KEY_NEXT_GPIO);
        (void)rtc_gpio_set_direction(BOARD_KEY_NEXT_GPIO,
                                     RTC_GPIO_MODE_INPUT_ONLY);
        (void)rtc_gpio_pulldown_dis(BOARD_KEY_NEXT_GPIO);
        (void)rtc_gpio_pullup_en(BOARD_KEY_NEXT_GPIO);
    }
    (void)esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
#if SOC_PM_SUPPORT_RTC_PERIPH_PD
    /* 保持 RTC_PERIPH 供电：确保深睡期间 RTC 内部上拉真实有效，且阻止 IDF
     * ext1_wakeup_prepare() 对唤醒脚施加 RTC_CNTL_PAD_HOLD 锁死。 */
    (void)esp_sleep_pd_config(ESP_PD_DOMAIN_RTC_PERIPH, ESP_PD_OPTION_ON);
#endif
#if SOC_PM_SUPPORT_RTC_SLOW_MEM_PD
    (void)esp_sleep_pd_config(ESP_PD_DOMAIN_RTC_SLOW_MEM, ESP_PD_OPTION_ON);
#endif
#if SOC_PM_SUPPORT_XTAL32K_PD
    /* 深睡期间显式保持 32.768 kHz 外部晶振不断电，确保跨深睡走时不减速 */
    (void)esp_sleep_pd_config(ESP_PD_DOMAIN_XTAL32K, ESP_PD_OPTION_ON);
#endif
    (void)esp_sleep_enable_ext1_wakeup_io(wake_mask, ESP_EXT1_WAKEUP_ANY_LOW);
    if (timer_s > 0u) {
        (void)esp_sleep_enable_timer_wakeup((uint64_t)timer_s * 1000000ULL);
    }
    esp_deep_sleep_start();
}

void mp_app_early_wake_check(void)
{
    /* 必须最先解除数字与 RTC PAD HOLD，否则后续 rtc_gpio_deinit/gpio_config
     * 写寄存器会被硬件锁存器屏蔽，导致无法读取确认键实时低电平而反复退回深睡。 */
    gpio_deep_sleep_hold_dis();
    (void)gpio_hold_dis(BOARD_SD_PWR_GPIO);
    (void)gpio_hold_dis(BOARD_VBAT_EN_GPIO);
    (void)rtc_gpio_hold_dis(BOARD_CHARGE_DET_GPIO);
    (void)rtc_gpio_hold_dis(BOARD_KEY_NEXT_GPIO);
    (void)rtc_gpio_deinit(BOARD_CHARGE_DET_GPIO);
    (void)rtc_gpio_deinit(BOARD_KEY_NEXT_GPIO);

    uint32_t causes = esp_sleep_get_wakeup_causes();
    uint64_t ext1 = (causes & (1UL << ESP_SLEEP_WAKEUP_EXT1))
                        ? esp_sleep_get_ext1_wakeup_status()
                        : 0ULL;

    s_woke_unlock = 0;
    s_woke_show_time = 0;
    s_woke_charge = 0;
    s_woke_timer = 0;
    s_woke_alarm = 0;

    /* 插充电线触发 EXT1 唤醒（无论来自锁屏深睡还是低电深睡）：直接放行开机并弹充电弹窗。 */
    if (ext1 & (1ULL << BOARD_CHARGE_DET_GPIO)) {
        s_woke_charge = 1;
        if (s_rtc.magic == MP_RTC_MAGIC) {
            s_rtc.deep_locked = 0;
        }
        return;
    }

    if ((causes & (1UL << ESP_SLEEP_WAKEUP_EXT1)) &&
        s_rtc.magic == MP_RTC_MAGIC && s_rtc.deep_locked) {
        gpio_config_t next_cfg = {
            .pin_bit_mask = 1ULL << BOARD_KEY_NEXT_GPIO,
            .mode = GPIO_MODE_INPUT,
            .pull_up_en = GPIO_PULLUP_ENABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_DISABLE,
        };
        (void)gpio_config(&next_cfg);
        vTaskDelay(pdMS_TO_TICKS(10));

        /* 长按 ▶ 右键满 MP_WAKE_HOLD_MS：直接解锁；短按 ▶ 右键：唤醒并在锁屏页展示 5 秒时钟。 */
        uint32_t elapsed = 0;
        uint8_t high_streak = 0;
        while (elapsed < MP_WAKE_HOLD_MS) {
            if (gpio_get_level(BOARD_KEY_NEXT_GPIO) == 0) {
                high_streak = 0;
            } else {
                high_streak++;
                if (high_streak >= 2u) {
                    break;
                }
            }
            vTaskDelay(pdMS_TO_TICKS(20));
            elapsed += 20;
        }
        s_rtc.deep_locked = 0;
        if (elapsed >= MP_WAKE_HOLD_MS) {
            s_woke_unlock = 1;
        } else {
            s_woke_show_time = 1;
        }
        return;
    }

    /* RTC 定时唤醒（锁屏定时刷新 / 闹钟）：显示锁屏时钟 5 秒后自动回壁纸再睡。 */
    if ((causes & (1UL << ESP_SLEEP_WAKEUP_TIMER)) &&
        s_rtc.magic == MP_RTC_MAGIC && s_rtc.deep_locked) {
        s_rtc.deep_locked = 0;
        s_woke_timer = 1;
        s_woke_show_time = 1;
        return;
    }

    if (s_rtc.magic == MP_RTC_MAGIC) {
        s_rtc.deep_locked = 0;
    }
}

static uint32_t frames_now(void)
{
    display_stats_t ds;
    display_get_stats(&ds);
    return ds.frames;
}

/* 电量/时间在状态栏上是每屏都有的；power_get() 在 power_init 之前也可能被调。 */
static const power_status_t *pw(void)
{
    static const power_status_t dummy;
    const power_status_t *p = power_get();
    return p ? p : &dummy;
}

/* 标题的绘制编码：出现任意 >=0xA1 的字节就按 GB2312 画（PORT_SPEC §6.6-14）。
 * 纯 ASCII 书名按 GB2312 画会把每个字母画成全角。 */
static uint8_t title_enc(const char *t)
{
    const uint8_t *p = (const uint8_t *)t;
    if (!p) {
        return MP_STR_ASCII;
    }
    while (*p) {
        if (*p >= 0xA1) {
            return MP_STR_GB2312;
        }
        p++;
    }
    return MP_STR_ASCII;
}

/* ESP 的 FAT VFS 容量查询（mp_store.h 还没有 mp_store_space()；见交付说明）。
 * 只读，不写任何东西。 */
static int store_space(uint64_t *total, uint64_t *free_bytes)
{
    if (!mp_app_state.storage_ok || !total || !free_bytes) {
        return -1;
    }
    return esp_vfs_fat_info("/sdcard", total, free_bytes) == ESP_OK ? 0 : -1;
}

/* 目录重扫：DONE 槽按槽号升序（mp_store_list_done 的顺序），按需扩容 s_done。 */
static void rescan_books(void)
{
    s_done_n = 0;
    if (!mp_app_state.storage_ok) {
        return;
    }
    uint16_t cnt = mp_store_count_done();
    if (cnt == 0) {
        return;
    }
    if (cnt > s_done_cap) {
        uint32_t aligned = ((uint32_t)cnt + MP_SLOT_CHUNK - 1u) &
                           ~(uint32_t)(MP_SLOT_CHUNK - 1u);
        if (aligned > MP_MAX_SLOTS) {
            aligned = MP_MAX_SLOTS;
        }
        uint16_t *grown =
            (uint16_t *)realloc(s_done, (size_t)aligned * sizeof(uint16_t));
        if (grown) {
            s_done = grown;
            s_done_cap = (uint16_t)aligned;
        }
    }
    if (!s_done || s_done_cap == 0) {
        return;
    }
    s_done_n = mp_store_list_done(s_done, s_done_cap);
}

/* ------------------------------------------------------------------ *
 * 分页
 * ------------------------------------------------------------------ */

static int book_read_cb(void *ctx, uint32_t off, void *buf, size_t len)
{
    const book_ctx_t *c = (const book_ctx_t *)ctx;
    if (!c || !mp_app_state.storage_ok) {
        return -1;
    }
    return mp_store_read_book(c->idx, off, buf, len) == 0 ? 0 : -1;
}

static mp_book_ref_t book_ref(void)
{
    mp_book_ref_t b;
    b.read = book_read_cb;
    b.ctx = &s_book_ctx;
    b.len = mp_app_state.book_len;
    b.enc = s_book_enc;
    return b;
}

/* 按当前阅读方向与字号 (10/12/14px) 返回分页配置。 */
static mp_page_cfg_t read_page_cfg(void)
{
    uint8_t port = (mp_settings.read_dir == MP_READ_DIR_PORTRAIT) ? 1u : 0u;
    return mp_page_cfg_for_font(mp_settings.read_font_px, port);
}

/* 量当前书从 pos 开始的一页。返回 0 = 有行；-1 = 读失败（调用方显示错误页）。 */
static int measure_page(uint32_t pos)
{
    mp_book_ref_t b = book_ref();
    mp_page_cfg_t cfg = read_page_cfg();
    (void)mp_page_measure_cfg(&b, pos, &cfg, &mp_app_state.page);
    return mp_app_state.page.lines ? 0 : -1;
}

/* 进度百分比：at_end 必须先进 100，且与进度条共用同一个值（PORT_SPEC §4.6）。 */
static uint8_t read_percent(void)
{
    if (!mp_app_state.book_open) {
        return 0;
    }
    uint8_t pct = mp_app_state.page.at_end
                      ? 100
                      : mp_page_percent(mp_app_state.char_pos, mp_app_state.book_len);
    return pct > 100 ? 100 : pct;
}

/* ------------------------------------------------------------------ *
 * 刷新原语（PORT_SPEC §5.1）
 * ------------------------------------------------------------------ */

static int render(void)
{
    if (!display_ready()) {
        return -1;   /* display_post() 会静默丢帧（display.c 未就绪分支） */
    }
    if (!mp_app_view(&s_ui)) {
        return -1;
    }
    mp_ui_render(&s_ui, s_fb);
    s_dirty = 0;
    return 0;
}

/* 是否处于高频交互微调页（列表滚动 / 书籍菜单 / 进度滑块 / 时间调整 / 背光设置与快捷浮窗）：
 * 此类页面交互时走 DISPLAY_MODE_PARTIAL 暂缓自动 GC 全刷，保证连按方向键跟手，
 * 将挂起的 gc_pending 留到切回阅读/时钟等常规屏时一步合并清残影。 */
static bool is_interactive_tune_screen(void)
{
    if (mp_app_state.bl_popup) {
        return true;
    }
    switch (mp_app_state.screen) {
    case MP_SCREEN_SELECT:
    case MP_SCREEN_SETTINGS:
    case MP_SCREEN_BOOK_INFO:
    case MP_SCREEN_TOC:
    case MP_SCREEN_JUMP:
    case MP_SCREEN_TIME_SET:
    case MP_SCREEN_BACKLIGHT:
        return true;
    default:
        return false;
    }
}

/* 场景切换：按是否强刷一次性提交目标刷新模式，不再先局刷再阻塞等补全刷。
 * force_full：锁屏 / 解锁回阅读 / 开机首帧 / 错误页传 1；切入微调页传 0 时走
 * DISPLAY_MODE_PARTIAL 防卡顿，回到常规屏时走 DISPLAY_MODE_AUTO 顺手合并清残影。
 * 上传会话期间不重绘（§5.5）：只记脏标志，等会话结束后由主循环补画。 */
static void scene_commit(uint8_t force_full)
{
    if (!display_ready()) {
        ESP_LOGW(TAG, "panel not ready; frame dropped");
        return;
    }
    if (mp_app_state.uploading) {
        s_dirty = 1;
        return;
    }
    if (render() != 0) {
        return;
    }
    display_mode_t mode = force_full
                              ? DISPLAY_MODE_FULL
                              : (is_interactive_tune_screen()
                                     ? DISPLAY_MODE_PARTIAL
                                     : DISPLAY_MODE_AUTO);
    display_post(s_fb, mode);
}

/* 屏内动作（翻页 / 移光标 / 改值）：微调页走强局刷防卡顿，常规页走自动局刷 + 周期页内合并全刷。 */
static void page_commit(void)
{
    if (!display_ready() || mp_app_state.debug_mode) {
        return;
    }
    if (mp_app_state.uploading) {
        s_dirty = 1;
        return;
    }
    if (render() != 0) {
        return;
    }
    display_post(s_fb, is_interactive_tune_screen() ? DISPLAY_MODE_PARTIAL
                                                    : DISPLAY_MODE_AUTO);
}

static void mark_dirty(void)
{
    s_dirty = 1;
}

/* ------------------------------------------------------------------ *
 * 视图模型
 * ------------------------------------------------------------------ */

static void view_common(mp_ui_state_t *v)
{
    const power_status_t *p = pw();

    memset(v, 0, sizeof(*v));
    v->screen = mp_app_state.screen;
    v->hour = mp_app_state.hour;
    v->min = mp_app_state.min;
    v->year = s_year;
    v->month = mp_app_state.month;
    v->day = mp_app_state.day;
    v->week = mp_app_state.week;
    v->time_valid = 1;
    v->bt_on = mp_settings.ble_enabled ? 1 : 0;
    v->battery = p->percent;
    v->battery_valid = p->valid ? 1 : 0;
    v->charging = p->charging ? 1 : 0;
    v->read_font_px = mp_settings.read_font_px;
    v->book_count = s_done_n;
    v->lock_img = s_lock_img;
    v->lock_valid = s_lock_valid;
    v->percent = read_percent();
    v->bl_popup = mp_app_state.has_backlight ? mp_app_state.bl_popup : 0;
    v->charge_popup = mp_app_state.charge_popup;
    v->bl_level = (v->bl_popup ||
                   (mp_app_state.has_backlight &&
                    mp_app_state.screen == MP_SCREEN_BACKLIGHT))
                      ? mp_app_state.bl_edit_level
                      : mp_settings.backlight_level;
    if (s_toast_text[0] && (int32_t)(s_toast_until_ms - now_ms()) > 0) {
        v->toast_on = 1;
        v->toast_text = s_toast_text;
    }
}

static void view_clock(mp_ui_state_t *v)
{
    uint8_t w = mp_app_state.week;
    if (w < 1 || w > 7) {
        w = MP_TIME_DEFAULT_WEEK;
    }
    snprintf(s_buf_date, sizeof(s_buf_date), "%02u-%02u %s",
             (unsigned)(mp_app_state.month & 0xFFu),
             (unsigned)(mp_app_state.day & 0xFFu), k_week_cn[w]);
    v->left.text = s_buf_date;
    v->left.enc = MP_STR_UTF8;
    v->mid = NULL;
    v->time_valid = 0;           /* 主页只有大字时钟 */
}

static void view_select(mp_ui_state_t *v)
{
    /* 书数跟着标题走，状态栏中段留给居中时间（书籍数量不再设上限）。 */
    snprintf(s_buf_mid, sizeof(s_buf_mid), "书库 %u", (unsigned)s_done_n);
    v->left.text = s_buf_mid;
    v->left.enc = MP_STR_UTF8;
    v->mid = NULL;

    uint16_t rows = s_done_n;
    uint16_t sel = mp_app_state.sel;
    if (rows == 0) {
        sel = 0;
    } else if (sel >= rows) {
        sel = (uint16_t)(rows - 1u);
    }
    v->row_count = rows;
    v->sel = sel;
    v->scroll = mp_ui_list_scroll(sel, rows);

    for (uint8_t i = 0; i < MP_LIST_ROWS; i++) {
        uint32_t idx = (uint32_t)v->scroll + i;
        if (idx < s_done_n) {
            mp_book_t b;
            if (mp_store_read(s_done[idx], &b) == 0) {
                memcpy(s_buf_select[i], b.title, sizeof(b.title));
                s_buf_select[i][MP_TITLE_MAX] = '\0';
            } else {
                s_buf_select[i][0] = '\0';
            }
            v->row[i].label = s_buf_select[i];
            v->row[i].enc = title_enc(s_buf_select[i]);
        } else {
            v->row[i].label = NULL;
            v->row[i].enc = MP_STR_UTF8;
        }
    }
}

static void view_read(mp_ui_state_t *v)
{
    uint8_t pct = read_percent();

    v->left.text = s_book_title;
    v->left.enc = s_title_enc;
    v->mid = s_tts_read ? "朗读中" : NULL;   /* 朗读时顶栏显示状态；其余不显示进度 */

    v->line_enc = s_book_enc;
    v->read_portrait =
        (mp_settings.read_dir == MP_READ_DIR_PORTRAIT) ? 1u : 0u;
    v->read_font_px = mp_settings.read_font_px;
    mp_page_cfg_t cfg = read_page_cfg();
    uint8_t max_lines = cfg.lines;
    if (max_lines > MP_PAGE_MAX_LINES) {
        max_lines = MP_PAGE_MAX_LINES;
    }
    v->line_count = mp_app_state.page.lines;
    if (v->line_count > max_lines) {
        v->line_count = max_lines;
    }
    for (uint8_t i = 0; i < v->line_count; i++) {
        memcpy(v->line[i], mp_app_state.page.raw[i], MP_LINE_BYTES);
    }
    v->percent = pct;
}

/* 生成关于页使用的存储空间文本（MiB，十分位四舍五入，避免浮点运算）。 */
static void build_space_line(void)
{
    uint64_t total = 0;
    uint64_t freeb = 0;
    int rc = store_space(&total, &freeb);

    if (rc != 0 || total == 0) {
        snprintf(s_buf_space, sizeof(s_buf_space), "%s", "不可用");
        return;
    }

    const uint64_t mb = 1024ull * 1024ull;
    uint64_t used = total > freeb ? total - freeb : 0;
    uint64_t used_t = (used * 10u + mb / 2u) / mb;
    uint64_t total_t = (total * 10u + mb / 2u) / mb;
    snprintf(s_buf_space, sizeof(s_buf_space), "%u.%u/%u.%uMB",
             (unsigned)(used_t / 10u), (unsigned)(used_t % 10u),
             (unsigned)(total_t / 10u), (unsigned)(total_t % 10u));
}

/* 设置页项定义与动态顺序表（新增壁纸设定 3 槽 / 时间样式 5 款 / 小说字号 3 档）。 */
typedef enum {
    SET_ITEM_WP_SLOT = 0,
    SET_ITEM_CLOCK_STYLE,
    SET_ITEM_READ_FONT,
    SET_ITEM_READ_DIR,
    SET_ITEM_SLEEP,
    SET_ITEM_BLE,
    SET_ITEM_GC,
    SET_ITEM_BACKLIGHT,
    SET_ITEM_TIME,
    SET_ITEM_READ_STATS,
    SET_ITEM_ABOUT,
    SET_ITEM_BENCH,
    SET_ITEM_OTA_FIX,
    SET_ITEM_RESTORE,
    SET_ITEM_COUNT,
} set_item_t;

_Static_assert((size_t)SET_ITEM_COUNT <= sizeof(s_buf_set) / sizeof(s_buf_set[0]),
               "s_buf_set capacity mismatch");

/* 有背光（E2S）：11 行。 */
static const uint8_t k_set_items_bl[] = {
    SET_ITEM_WP_SLOT,
    SET_ITEM_CLOCK_STYLE,
    SET_ITEM_READ_FONT,
    SET_ITEM_READ_DIR,
    SET_ITEM_SLEEP,
    SET_ITEM_BLE,
    SET_ITEM_GC,
    SET_ITEM_BACKLIGHT,
    SET_ITEM_TIME,
    SET_ITEM_READ_STATS,
    SET_ITEM_ABOUT,
    SET_ITEM_BENCH,
    SET_ITEM_OTA_FIX,
    SET_ITEM_RESTORE,
};

/* 无背光（E2）：隐藏背光项。 */
static const uint8_t k_set_items_nobl[] = {
    SET_ITEM_WP_SLOT,
    SET_ITEM_CLOCK_STYLE,
    SET_ITEM_READ_FONT,
    SET_ITEM_READ_DIR,
    SET_ITEM_SLEEP,
    SET_ITEM_BLE,
    SET_ITEM_GC,
    SET_ITEM_TIME,
    SET_ITEM_READ_STATS,
    SET_ITEM_ABOUT,
    SET_ITEM_BENCH,
    SET_ITEM_OTA_FIX,
    SET_ITEM_RESTORE,
};

/* “修复OTA通道”两步确认：第一次按只武装，10 秒内再按一次才真写。
 * 只会在 0x530000 这一个 4 KiB 扇区里做擦写，绝不碰原厂槽。
 * s_otafix_rc：-1=本机还没执行过，0=成功，>0=失败步骤码。 */
static uint8_t s_otafix_arm;
static uint32_t s_otafix_arm_ms;
static int8_t s_otafix_rc = -1;

static const uint8_t *settings_items(uint8_t *count)
{
    if (mp_app_state.has_backlight) {
        *count = (uint8_t)(sizeof(k_set_items_bl) / sizeof(k_set_items_bl[0]));
        return k_set_items_bl;
    }
    *count = (uint8_t)(sizeof(k_set_items_nobl) / sizeof(k_set_items_nobl[0]));
    return k_set_items_nobl;
}

static const char *bl_level_value(uint8_t level)
{
    static const char *const names[MP_BACKLIGHT_LEVEL_COUNT] = {
        "关", "1档", "2档", "3档"
    };
    return names[level % MP_BACKLIGHT_LEVEL_COUNT];
}

static void settings_fill(mp_ui_state_t *v, const uint8_t *items, uint8_t count)
{
    uint8_t si = mp_settings.sleep_timeout_idx;
    if (si >= MP_SLEEP_TIMEOUT_COUNT) {
        si = MP_SLEEP_IDX_DEFAULT;
    }

    for (uint8_t i = 0; i < MP_LIST_ROWS; i++) {
        uint8_t idx = (uint8_t)(v->scroll + i);
        mp_ui_row_t *r = &v->row[i];
        memset(r, 0, sizeof(*r));
        r->enc = MP_STR_UTF8;
        if (idx >= count) {
            r->label = NULL;
            continue;
        }
        switch ((set_item_t)items[idx]) {
        case SET_ITEM_BLE:
            r->label = "蓝牙";
            r->kind = MP_ROW_TOGGLE;
            r->on = mp_settings.ble_enabled ? 1 : 0;
            break;
        case SET_ITEM_GC: {
            static const char *const gc_names[MP_GC_INTERVAL_COUNT] = {
                "每10次局刷", "每20次局刷", "每50次局刷",
                "每100次局刷", "每200次局刷", "关闭(仅手动)"
            };
            uint8_t gi = mp_settings.gc_interval_idx;
            if (gi >= MP_GC_INTERVAL_COUNT) {
                gi = 0;
            }
            r->label = "全刷频率";
            r->kind = MP_ROW_VALUE;
            r->value = gc_names[gi];
            break;
        }
        case SET_ITEM_SLEEP: {
            uint16_t sec = mp_sleep_timeout_s[si];
            r->label = "锁屏";
            r->kind = MP_ROW_VALUE;
            if (sec >= 60u && (sec % 60u) == 0u) {
                snprintf(s_buf_set[SET_ITEM_SLEEP],
                         sizeof(s_buf_set[SET_ITEM_SLEEP]), "%u分钟",
                         (unsigned)(sec / 60u));
            } else {
                snprintf(s_buf_set[SET_ITEM_SLEEP],
                         sizeof(s_buf_set[SET_ITEM_SLEEP]), "%u秒",
                         (unsigned)sec);
            }
            r->value = s_buf_set[SET_ITEM_SLEEP];
            break;
        }
        case SET_ITEM_WP_SLOT:
            r->label = "壁纸设定(3张)";
            r->kind = MP_ROW_VALUE;
            snprintf(s_buf_set[SET_ITEM_WP_SLOT],
                     sizeof(s_buf_set[SET_ITEM_WP_SLOT]), "壁纸 %u >",
                     (unsigned)(mp_settings.active_wp_slot % MP_WP_SLOT_COUNT) + 1u);
            r->value = s_buf_set[SET_ITEM_WP_SLOT];
            break;
        case SET_ITEM_CLOCK_STYLE:
            r->label = "时间样式(5款)";
            r->kind = MP_ROW_VALUE;
            snprintf(s_buf_set[SET_ITEM_CLOCK_STYLE],
                     sizeof(s_buf_set[SET_ITEM_CLOCK_STYLE]), "%s >",
                     mp_custom_clock_name(mp_settings.clock_style));
            r->value = s_buf_set[SET_ITEM_CLOCK_STYLE];
            break;
        case SET_ITEM_READ_FONT:
            r->label = "小说字号";
            r->kind = MP_ROW_VALUE;
            r->value = mp_custom_font_label(mp_settings.read_font_px);
            break;
        case SET_ITEM_READ_DIR:
            r->label = "阅读方向";
            r->kind = MP_ROW_VALUE;
            r->value = (mp_settings.read_dir == MP_READ_DIR_PORTRAIT)
                           ? "竖屏"
                           : "横屏";
            break;
        case SET_ITEM_BACKLIGHT:
            r->label = "背光";
            r->kind = MP_ROW_VALUE;
            snprintf(s_buf_set[SET_ITEM_BACKLIGHT],
                     sizeof(s_buf_set[SET_ITEM_BACKLIGHT]), "%s",
                     bl_level_value(mp_settings.backlight_level));
            r->value = s_buf_set[SET_ITEM_BACKLIGHT];
            break;
        case SET_ITEM_TIME:
            r->label = "时间设置";
            r->kind = MP_ROW_ACTION;
            break;
        case SET_ITEM_READ_STATS:
            r->label = "阅读统计";
            r->kind = MP_ROW_ACTION;
            break;
        case SET_ITEM_ABOUT:
            r->label = "关于";
            r->kind = MP_ROW_ACTION;
            break;
        case SET_ITEM_BENCH:
            r->label = "测速";
            r->kind = MP_ROW_ACTION;
            break;
        case SET_ITEM_OTA_FIX: {
            r->label = "修复OTA通道";
            r->kind = MP_ROW_VALUE;
            if (s_otafix_arm && (uint32_t)(now_ms() - s_otafix_arm_ms) > 10000u) {
                s_otafix_arm = 0;                 /* 超时自动撤销武装 */
            }
            if (s_otafix_arm) {
                r->value = "再按确认";
            } else if (s_otafix_rc == 0) {
                r->value = "已修复 可OTA";
            } else if (s_otafix_rc > 0) {
                snprintf(s_buf_set[SET_ITEM_OTA_FIX],
                         sizeof(s_buf_set[SET_ITEM_OTA_FIX]), "失败%d",
                         (int)s_otafix_rc);
                r->value = s_buf_set[SET_ITEM_OTA_FIX];
            } else {
                mp_ota_info_t info;
                mp_ota_get_info(&info);
                r->value = info.stage_ok ? "正常" : "异常 按确认";
            }
            break;
        }
        case SET_ITEM_RESTORE:
            r->label = "恢复原厂固件";
            r->kind = MP_ROW_ACTION;
            break;
        default:
            r->label = NULL;
            break;
        }
    }
}

static void view_settings(mp_ui_state_t *v)
{
    v->left.text = "设置";
    v->left.enc = MP_STR_UTF8;
    v->mid = NULL;

    uint8_t count = 0;
    const uint8_t *items = settings_items(&count);
    uint8_t sel = mp_app_state.set_sel;
    if (sel >= count) {
        sel = 0;
    }
    v->row_count = count;
    v->sel = sel;
    v->scroll = mp_ui_list_scroll(sel, count);
    settings_fill(v, items, count);
}

/* 将 esp_app_desc_t.date（如 "Nov 27 2026" 或 "Nov  7 2026"）格式化为 YYYY-MM-DD。 */
static void format_app_build_date(const char *idf_date, char *out, size_t cap)
{
    static const char *const k_mon[12] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun",
        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec",
    };
    if (!idf_date || !idf_date[0]) {
        snprintf(out, cap, "----");
        return;
    }
    unsigned mon = 0;
    for (unsigned i = 0; i < 12u; i++) {
        if (strncmp(idf_date, k_mon[i], 3u) == 0) {
            mon = i + 1u;
            break;
        }
    }
    unsigned day = 0;
    unsigned year = 0;
    if (mon > 0 && idf_date[3] == ' ' &&
        sscanf(idf_date + 4, "%u %u", &day, &year) == 2 &&
        day >= 1u && day <= 31u && year >= 2000u && year <= 2199u) {
        snprintf(out, cap, "%04u-%02u-%02u", year, mon, day);
        return;
    }
    snprintf(out, cap, "%s", idf_date);
}

static void view_about(mp_ui_state_t *v)
{
    v->left.text = "关于";
    v->left.enc = MP_STR_UTF8;
    v->mid = NULL;

    /* 每次渲染关于页时刷新存储占用（MB），版本号与构建日期直接读取镜像头单一真源。 */
    build_space_line();
    const esp_app_desc_t *app = esp_app_get_description();
    char bdate[20];
    format_app_build_date(app->date, bdate, sizeof(bdate));

    snprintf(s_buf_about[0], sizeof(s_buf_about[0]), "%s",
             mp_app_state.has_backlight ? "Miaopaper E2S" : "Miaopaper E2");
    snprintf(s_buf_about[1], sizeof(s_buf_about[1]), "固件 %s", app->version);
    snprintf(s_buf_about[2], sizeof(s_buf_about[2]), "构建 %s", bdate);
    snprintf(s_buf_about[3], sizeof(s_buf_about[3]), "存储 %s", s_buf_space);
    v->about_lines = 4;

    for (uint8_t i = 0; i < MP_LIST_ROWS; i++) {
        v->about_line[i].text = (i < v->about_lines) ? s_buf_about[i] : NULL;
        v->about_line[i].enc = MP_STR_UTF8;
    }
}

static void format_size(uint32_t len, char *out, size_t cap)
{
    if (len >= 1024u * 1024u) {
        uint32_t whole = len / (1024u * 1024u);
        uint32_t frac = ((len % (1024u * 1024u)) * 10u + 1024u * 512u) /
                        (1024u * 1024u);
        if (frac >= 10) {
            whole++;
            frac = 0;
        }
        snprintf(out, cap, "%u.%uMB", (unsigned)whole, (unsigned)frac);
    } else if (len >= 1024u) {
        snprintf(out, cap, "%uKB", (unsigned)((len + 512u) / 1024u));
    } else {
        snprintf(out, cap, "%uB", (unsigned)len);
    }
}

static void view_book_info(mp_ui_state_t *v)
{
    char size[16];
    char words[24];

    v->left.text = s_book_title;
    v->left.enc = s_title_enc;
    v->mid = NULL;

    if (s_book_chars_k > 0) {
        uint32_t chars = (uint32_t)s_book_chars_k * 1024u;
        if (chars >= 10000u) {
            snprintf(words, sizeof(words), "%u.%u万", (unsigned)(chars / 10000u),
                     (unsigned)((chars % 10000u) / 1000u));
        } else {
            snprintf(words, sizeof(words), "%u", (unsigned)chars);
        }
    } else {
        snprintf(words, sizeof(words), "--");
    }
    format_size(mp_app_state.book_len, size, sizeof(size));

    /* '\t' 分段：mp_ui_book_info 会按可用宽度均分间隔，避免"万进度"贴在一起。 */
    snprintf(s_buf_info, sizeof(s_buf_info), "字数 %s\t进度 %u%%\t大小 %s",
             words, (unsigned)read_percent(), size);
    v->meta.text = s_buf_info;
    v->meta.enc = MP_STR_UTF8;

    snprintf(s_buf_info_act[0], sizeof(s_buf_info_act[0]), "%s", "目录");
    snprintf(s_buf_info_act[1], sizeof(s_buf_info_act[1]), "%s", "跳转");
    snprintf(s_buf_info_act[2], sizeof(s_buf_info_act[2]), "%s", "重置进度");
    snprintf(s_buf_info_act[3], sizeof(s_buf_info_act[3]), "%s", "返回书库");
    snprintf(s_buf_info_act[4], sizeof(s_buf_info_act[4]), "%s", "删除本书");
    snprintf(s_buf_info_act[5], sizeof(s_buf_info_act[5]), "%s", "切换音色");

    v->row_count = MP_INFO_ACT_ROWS;
    v->sel = mp_app_state.info_sel < MP_INFO_ACT_ROWS ? mp_app_state.info_sel : 0;
    v->scroll = 0;
    for (uint8_t i = 0; i < MP_INFO_ACT_ROWS; i++) {
        v->row[i].label = s_buf_info_act[i];
        v->row[i].enc = MP_STR_UTF8;
        v->row[i].kind = MP_ROW_TEXT;
    }
}

static void view_toc_empty(mp_ui_state_t *v);

static void view_toc(mp_ui_state_t *v)
{
    uint16_t count = mp_app_state.toc_count;
    if (count == 0) {
        view_toc_empty(v);
        return;
    }
    uint16_t sel = mp_app_state.toc_sel;
    if (sel >= count) {
        sel = (uint16_t)(count - 1u);
    }
    uint16_t scroll = mp_ui_list_scroll(sel, count);

    v->left.text = "目录";
    v->left.enc = MP_STR_UTF8;
    v->time_valid = 0;
    snprintf(s_buf_mid, sizeof(s_buf_mid), "%u/%u",
             (unsigned)(sel + 1u), (unsigned)count);
    v->mid = s_buf_mid;
    v->row_count = count;
    v->sel = sel;
    v->scroll = scroll;

    if (!s_toc_win_valid || s_toc_win_scroll != scroll) {
        int n = mp_toc_read_window(mp_app_state.book_idx, scroll,
                                   MP_LIST_ROWS, s_toc_win);
        s_toc_win_n = (n > 0) ? (uint8_t)n : 0;
        s_toc_win_scroll = scroll;
        s_toc_win_valid = (n >= 0) ? 1u : 0u;
    }

    for (uint8_t i = 0; i < MP_LIST_ROWS; i++) {
        if (i < s_toc_win_n) {
            v->row[i].label = s_toc_win[i].title;
            v->row[i].enc = title_enc(s_toc_win[i].title);
            v->row[i].kind = MP_ROW_TEXT;
        } else {
            v->row[i].label = NULL;
            v->row[i].enc = MP_STR_UTF8;
        }
    }
}

static void view_jump(mp_ui_state_t *v)
{
    v->left.text = "跳转到";
    v->left.enc = MP_STR_UTF8;
    v->mid = NULL;
    v->time_valid = 0;
    v->jump_pct = mp_app_state.jump_pct;
}

static void view_time_set(mp_ui_state_t *v)
{
    v->left.text = "时间设置";
    v->left.enc = MP_STR_UTF8;
    snprintf(s_buf_mid, sizeof(s_buf_mid), "%u/5",
             (unsigned)(mp_app_state.time_step % MP_TIME_FIELDS + 1));
    v->mid = s_buf_mid;
    v->time_valid = 0;
    v->year = mp_app_state.set_year;
    v->month = mp_app_state.set_month;
    v->day = mp_app_state.set_day;
    v->hour = mp_app_state.set_hour;
    v->min = mp_app_state.set_min;
    v->time_step = mp_app_state.time_step;
}

static void view_read_stats(mp_ui_state_t *v)
{
    v->left.text = "阅读统计";
    v->left.enc = MP_STR_UTF8;
    v->mid = NULL;
    v->read_mins = mp_stats.read_secs / 60u;
    v->read_chars = mp_stats.read_chars;
}

static void view_lock(mp_ui_state_t *v)
{
    v->lock_img = s_lock_img;
    v->lock_valid = s_lock_valid;
    v->read_mins = mp_stats.read_secs / 60u;
    v->read_chars = mp_stats.read_chars;
    if (mp_settings.lock_display == MP_LOCK_DISP_IMAGE && s_lock_valid) {
        v->lock_mode = mp_app_state.lock_prompt ? MP_LOCK_MODE_PROMPT
                                                : MP_LOCK_MODE_IMAGE;
    } else {
        v->lock_mode = MP_LOCK_MODE_STATS;
    }
    v->time_valid = 0;           /* 锁屏不画状态栏 */
}

static void view_msg2(mp_ui_state_t *v, const char *title, const char *l1,
                      const char *l2)
{
    v->left.text = title;
    v->left.enc = MP_STR_UTF8;
    v->mid = NULL;
    v->msg_lines = 2;
    v->msg_line[0].text = l1;
    v->msg_line[0].enc = MP_STR_UTF8;
    v->msg_line[1].text = l2;
    v->msg_line[1].enc = MP_STR_UTF8;
    v->msg_line[2].text = NULL;
    v->msg_line[2].enc = MP_STR_UTF8;
}

static void view_msg1(mp_ui_state_t *v, const char *title, const char *l1)
{
    v->left.text = title;
    v->left.enc = MP_STR_UTF8;
    v->mid = NULL;
    v->msg_lines = 1;
    v->msg_line[0].text = l1;
    v->msg_line[0].enc = MP_STR_UTF8;
    v->msg_line[1].text = NULL;
    v->msg_line[2].text = NULL;
}

static void view_empty(mp_ui_state_t *v)
{
    view_msg2(v, "书库", "没有书", "用网页上传");
}

static void view_toc_empty(mp_ui_state_t *v)
{
    view_msg2(v, "目录", "未识别到章节", "可用进度跳转");
}

static void view_error(mp_ui_state_t *v)
{
    switch (s_error_kind) {
    case ERR_RECOVERY:
        switch (s_error_rc) {
        case RECOVERY_ERR_NO_STOCK:
            view_msg2(v, "无法恢复", "原厂固件不存在", "先刷原厂固件");
            break;
        case RECOVERY_ERR_LAYOUT:
            view_msg2(v, "无法恢复", "分区表不匹配", "先刷原厂固件");
            break;
        case RECOVERY_ERR_UNSUPPORTED:
            view_msg2(v, "无法恢复", "未开放此功能", "保持当前固件");
            break;
        case RECOVERY_ERR_WRITE:
            view_msg2(v, "无法恢复", "写入失败", "重启后重试");
            break;
        case RECOVERY_ERR_VERIFY:
            view_msg2(v, "无法恢复", "校验失败", "重启后重试");
            break;
        default:
            view_msg2(v, "无法恢复", "写入失败", "重启后重试");
            break;
        }
        break;
    case ERR_DISPLAY:
        view_msg2(v, "刷新失败", "画面停在上一帧", "重启设备");
        break;
    case ERR_STORAGE:
    default:
        if (s_open_fail_valid) {
            view_msg2(v, "存储错误", "打不开这本书", "长按×可删除本书");
        } else {
            view_msg2(v, "存储错误", "读不到内置存储", "重启设备");
        }
        break;
    }
}

static void view_restore(mp_ui_state_t *v)
{
    /* 标题带对象（恢复原厂固件），正文只留后果；原"切到原厂固件"与标题
     * 同义，删除（评审意见）。3 行版式仍由 mp_ui_msg 给（RESTORE 固定）。 */
    v->left.text = "恢复原厂固件";
    v->left.enc = MP_STR_UTF8;
    v->mid = NULL;
    v->msg_lines = 1;
    v->msg_line[0].text = "重启后生效";
    v->msg_line[0].enc = MP_STR_UTF8;
    v->msg_line[1].text = NULL;
    v->msg_line[1].enc = MP_STR_UTF8;
    v->msg_line[2].text = NULL;
    v->msg_line[2].enc = MP_STR_UTF8;
    v->hide_hints = 0;
    v->time_valid = 0;           /* 6 字标题 + 居中时间会挤在一起 */
}

static void view_delete(mp_ui_state_t *v)
{
    /* 标题已说明对象；正文只留后果，避免"删除本书？"与标题重复。 */
    view_msg1(v, "删除本书", "需重新上传");
}

static void view_time_done(mp_ui_state_t *v)
{
    view_msg1(v, "时间设置", "设置完成");
    v->hide_hints = 1;
}

static void view_no_lock_img(mp_ui_state_t *v)
{
    view_msg2(v, "锁屏展示", "未上传锁屏图", "用网页上传");
}

static void view_backlight(mp_ui_state_t *v)
{
    v->left.text = "背光";
    v->left.enc = MP_STR_UTF8;
    v->mid = NULL;
}

bool mp_app_view(mp_ui_state_t *out)
{
    if (!out) {
        return false;
    }
    view_common(out);
    switch (mp_app_state.screen) {
    case MP_SCREEN_CLOCK:
        view_clock(out);
        break;
    case MP_SCREEN_SELECT:
        view_select(out);
        break;
    case MP_SCREEN_READ:
        view_read(out);
        break;
    case MP_SCREEN_SETTINGS:
        view_settings(out);
        break;
    case MP_SCREEN_ABOUT:
        view_about(out);
        break;
    case MP_SCREEN_LOCK:
        view_lock(out);
        break;
    case MP_SCREEN_EMPTY:
        view_empty(out);
        break;
    case MP_SCREEN_ERROR:
        view_error(out);
        break;
    case MP_SCREEN_RESTORE:
        view_restore(out);
        break;
    case MP_SCREEN_BOOK_INFO:
        view_book_info(out);
        break;
    case MP_SCREEN_TOC:
        view_toc(out);
        break;
    case MP_SCREEN_TOC_EMPTY:
        view_toc_empty(out);
        break;
    case MP_SCREEN_JUMP:
        view_jump(out);
        break;
    case MP_SCREEN_DELETE:
        view_delete(out);
        break;
    case MP_SCREEN_TIME_SET:
        view_time_set(out);
        break;
    case MP_SCREEN_TIME_DONE:
        view_time_done(out);
        break;
    case MP_SCREEN_NO_LOCK_IMG:
        view_no_lock_img(out);
        break;
    case MP_SCREEN_BACKLIGHT:
        view_backlight(out);
        break;
    case MP_SCREEN_READ_STATS:
        view_read_stats(out);
        break;
    case MP_SCREEN_LOW_BATT:
        out->time_valid = 0;
        out->bl_popup = 0;
        break;
    case MP_SCREEN_HOME:
    case MP_SCREEN_VOCAB_BOOKS:
    case MP_SCREEN_VOCAB_STUDY:
    case MP_SCREEN_VOCAB_SUMMARY:
    case MP_SCREEN_MUSIC_LIST:
    case MP_SCREEN_MUSIC_PLAY:
    case MP_SCREEN_WP_SETTING:
    case MP_SCREEN_CLOCK_SETTING:
        break;
    default:
        view_clock(out);
        break;
    }
    return true;
}

/* 恢复成功页：与确认页同为 2 行版式（44/62），靠 hide_hints 去掉底栏
 *（COPY_DECK §2.10）。 */
static void render_restore_ok(void)
{
    view_common(&s_ui);
    s_ui.left.text = "恢复原厂固件";
    s_ui.left.enc = MP_STR_UTF8;
    s_ui.mid = NULL;
    s_ui.msg_lines = 2;
    s_ui.msg_line[0].text = "已切换";
    s_ui.msg_line[0].enc = MP_STR_UTF8;
    s_ui.msg_line[1].text = "3秒后重启";
    s_ui.msg_line[1].enc = MP_STR_UTF8;
    s_ui.msg_line[2].text = NULL;
    s_ui.msg_line[2].enc = MP_STR_UTF8;
    s_ui.hide_hints = 1;
    s_ui.time_valid = 0;             /* 与确认页一致：6 字标题不叠时间 */
    mp_ui_render(&s_ui, s_fb);
}

/* ------------------------------------------------------------------ *
 * 进度与阅读统计落盘（PORT_SPEC §6.4 的五个时机都走这里）
 * ------------------------------------------------------------------ */

static uint8_t copy_space(uint8_t c)
{
    return c == ' ' || c == '\r' || c == '\n' || c == '\t';
}

/* 统计本页非空白字符数，与 upload_count_chars() 同一口径。 */
static uint32_t count_page_chars(const mp_page_t *p, uint8_t enc)
{
    uint32_t chars = 0;
    if (!p) {
        return 0;
    }
    for (uint8_t r = 0; r < p->lines && r < MP_PAGE_MAX_LINES; r++) {
        const uint8_t *s = p->raw[r];
        uint8_t lead = 0;
        for (size_t i = 0; s[i] != '\0' && i < MP_LINE_BYTES; i++) {
            uint8_t c = s[i];
            if (enc == MP_ENC_GB2312) {
                if (lead) {
                    chars++;
                    lead = 0;
                    continue;
                }
                if (c >= 0xA1) {
                    lead = 1;
                } else if (!copy_space(c)) {
                    chars++;
                }
            } else if (!copy_space(c)) {
                chars++;
            }
        }
        if (lead) {
            chars++;
        }
    }
    return chars;
}

static void flush_stats(void)
{
    if (!s_stats_dirty || !mp_app_state.storage_ok) {
        return;
    }
    if (mp_stats_save() == 0) {
        s_stats_dirty = 0;
        s_stats_last_save_ms = now_ms();
    }
}

static void stats_add_sat(uint32_t *dst, uint32_t delta)
{
    if (*dst > UINT32_MAX - delta) {
        *dst = UINT32_MAX;
    } else {
        *dst += delta;
    }
}

static void read_page_window_reset(void)
{
    s_read_page_secs = 0;
}

/* 基于单调毫秒差分累计阅读时长，避免 Tickless Idle 下需要每秒唤醒计秒。
 * 防御重点：
 *   1) diff <= 0 时（含 poll_pending_ok 内刚推进过基准后的旧快照，或极端抖动）直接忽略，
 *      严禁回拨锚点或触发无符号减法下溢暴增；
 *   2) 仅在纯正阅读态（无上传/无调试/无背光或充电遮挡浮窗）才计入；
 *   3) 每停留同一页最多累计 MP_READ_PAGE_MAX_S 秒，超过后自动暂停，翻页重新开启额度。 */
static void read_time_flush(uint32_t now)
{
    if (mp_app_state.screen == MP_SCREEN_READ && mp_app_state.book_open &&
        !mp_app_state.uploading && !mp_app_state.debug_mode &&
        !mp_app_state.bl_popup && !mp_app_state.charge_popup) {
        if (s_read_tracking) {
            int32_t diff = (int32_t)(now - s_read_ts_ms);
            if (diff <= 0) {
                return;
            }
            s_read_ts_ms = now;
            if (s_read_page_secs < MP_READ_PAGE_MAX_S) {
                uint64_t dt = (uint64_t)(uint32_t)diff + (uint64_t)s_read_rem_ms;
                uint32_t sec = (uint32_t)(dt / 1000u);
                uint16_t rem = (uint16_t)(dt % 1000u);
                uint32_t cap = (uint32_t)(MP_READ_PAGE_MAX_S - s_read_page_secs);
                uint32_t add_s = sec;
                if (sec >= cap) {
                    add_s = cap;
                    s_read_page_secs = MP_READ_PAGE_MAX_S;
                    s_read_rem_ms = 0;
                } else {
                    s_read_page_secs = (uint16_t)(s_read_page_secs + sec);
                    s_read_rem_ms = rem;
                }
                if (add_s > 0) {
                    stats_add_sat(&mp_stats.read_secs, add_s);
                    s_stats_dirty = 1;
                }
            } else {
                s_read_rem_ms = 0;
            }
        } else {
            s_read_ts_ms = now;
            s_read_tracking = 1;
        }
        if (s_stats_dirty &&
            (int32_t)(now - s_stats_last_save_ms) >= 60000) {
            flush_stats();
        }
    } else {
        s_read_tracking = 0;
        s_read_rem_ms = 0;
    }
}

static void read_time_pause(uint32_t now)
{
    read_time_flush(now);
    s_read_tracking = 0;
    s_read_rem_ms = 0;
}

static void reset_read_stats(uint32_t now)
{
    mp_stats_defaults();
    s_read_tracking = 0;
    s_read_rem_ms = 0;
    s_read_page_secs = 0;
    s_read_ts_ms = now;
    s_stats_dirty = 1;
    if (mp_app_state.storage_ok) {
        flush_stats();
    }
    page_commit();
}

void mp_app_flush_progress(void)
{
    flush_stats();
    if (!mp_app_state.book_open || !mp_app_state.pos_dirty ||
        !mp_app_state.storage_ok) {
        return;
    }
    uint32_t pos = mp_page_clamp(mp_app_state.char_pos, mp_app_state.book_len);
    if (mp_progress_save(mp_app_state.book_idx, pos) == 0) {
        mp_app_state.pos_dirty = 0;
    }
}

static void mark_pos_dirty(uint32_t now)
{
    mp_app_state.pos_dirty = 1;
    mp_app_state.pos_dirty_ms = now;
}

/* ------------------------------------------------------------------ *
 * 屏幕切换
 * ------------------------------------------------------------------ */

static void lock_enter(void);
static void unlock(uint32_t now);
static void restore_enter(void);
static void retry_action(void);
static void upload_abort(void);
static void open_book_info(void);
static void read_enter_jump(void);
static void delete_enter(void);
static void enter_time_set(void);
static void bl_popup_discard_silent(void);
static uint8_t days_in_month(uint8_t m, uint16_t y);
static void apply_time(uint32_t unix_s, uint16_t year, uint8_t month,
                       uint8_t day, uint8_t week, uint32_t now);

/* §8.3：restore_armed 的**每一条**离开路径都必须清掉（含 BLE 0x21、DEBUG 退出）。 */
static void clear_restore_arm(void)
{
    mp_app_state.restore_armed = 0;
    mp_app_state.restore_key_ok = 0;
}

static void go_screen(uint8_t screen, uint8_t force_full)
{
    if (s_clock_hidden && screen != MP_SCREEN_CLOCK_SETTING) {
        return;   /* 隐藏时钟界面只能由 ○+× 长按 5 秒退出，禁止其它切屏路径带走 */
    }
    if (mp_app_state.screen == MP_SCREEN_RESTORE) {
        clear_restore_arm();
    }
    bl_popup_discard_silent();
    uint32_t now = now_ms();
    uint8_t prev_screen = mp_app_state.screen;
    if (prev_screen == MP_SCREEN_READ && screen != MP_SCREEN_READ) {
        read_time_flush(now);
        if (screen != MP_SCREEN_LOCK && screen != MP_SCREEN_BOOK_INFO) {
            tts_stop_all();       /* 进锁屏/书籍菜单保留朗读，其余离开阅读一律停 */
        }
    }
    if (prev_screen == MP_SCREEN_EXTRA && screen != MP_SCREEN_EXTRA) {
        mp_extra_exit();          /* 离开扩展应用时关闭 WiFi 直连等后台通道 */
    }
    mp_app_state.pending_ok = 0;      /* 任何切屏都取消待发的 OK 单击（§2.3） */
    mp_app_state.charge_popup = 0;
    mp_app_state.charge_popup_until_ms = 0;
    mp_app_state.screen = screen;
    if (screen == MP_SCREEN_READ && prev_screen != MP_SCREEN_READ) {
        read_page_window_reset();
    }
    read_time_flush(now);
    mark_dirty();
    scene_commit(force_full);
}

static void close_book(void)
{
    read_time_flush(now_ms());
    mp_app_flush_progress();
    s_read_tracking = 0;
    s_read_rem_ms = 0;
    s_read_page_secs = 0;
    mp_app_state.book_open = 0;
    mp_page_hist_reset();
    memset(&mp_app_state.page, 0, sizeof(mp_app_state.page));
    mp_app_state.char_pos = 0;
    mp_app_state.book_len = 0;
    mp_app_state.toc_count = 0;
    mp_app_state.toc_sel = 0;
    s_toc_win_valid = 0;
    s_toc_win_n = 0;
}

static uint32_t days_from_civil(uint16_t y, uint8_t m, uint8_t d);
static void civil_from_days(uint32_t days, uint16_t *year, uint8_t *month,
                            uint8_t *day);

/* 读取硬件 POSIX RTC 当前墙钟（秒 + 毫秒），范围外视为未就绪。 */
static bool wall_time_get(uint32_t *unix_s, uint32_t *msec)
{
    struct timeval tv;
    if (gettimeofday(&tv, NULL) != 0) {
        return false;
    }
    if (tv.tv_sec < (time_t)MP_TIME_MIN_VALID_UNIX ||
        tv.tv_sec >= (time_t)MP_TIME_MAX_VALID_UNIX) {
        return false;
    }
    if (unix_s) {
        *unix_s = (uint32_t)tv.tv_sec;
    }
    if (msec) {
        long us = tv.tv_usec;
        if (us < 0) {
            us = 0;
        } else if (us >= 1000000L) {
            us = 999999L;
        }
        *msec = (uint32_t)(us / 1000L);
    }
    return true;
}

/* 原子设置系统墙钟：先以硬件 RTC 对齐 s_microseconds_offset，再写入 boot_time，
 * 保证运行态读取与深睡硬件基准一致，绝不在 settimeofday 后重复调用
 * esp_sync_timekeeping_timers() 引入漂移跳变。 */
static void wall_time_set(uint32_t unix_s)
{
    struct timeval tv = {.tv_sec = (time_t)unix_s, .tv_usec = 0};
    esp_set_time_from_rtc();
    (void)settimeofday(&tv, NULL);
}

/* 按 Unix 秒更新年月日星期与时分显示字段，有变化返回 1。 */
static uint8_t wall_time_sync_fields(uint32_t ux)
{
    uint32_t days = ux / 86400u;
    uint16_t y = MP_TIME_DEFAULT_YEAR;
    uint8_t m = 1;
    uint8_t d = 1;
    civil_from_days(days, &y, &m, &d);

    uint8_t week = (uint8_t)((days + 3u) % 7u + 1u);
    uint8_t h = (uint8_t)((ux / 3600u) % 24u);
    uint8_t mi = (uint8_t)((ux / 60u) % 60u);
    uint8_t changed = 0;

    if (s_year != y || mp_app_state.month != m || mp_app_state.day != d ||
        mp_app_state.week != week || mp_app_state.hour != h ||
        mp_app_state.min != mi) {
        s_year = y;
        mp_app_state.month = m;
        mp_app_state.day = d;
        mp_app_state.week = week;
        mp_app_state.hour = h;
        mp_app_state.min = mi;
        changed = 1;
    }
    s_day_index = days;
    return changed;
}

/* 从硬件 RTC 立即拉取最新墙钟到状态字段，供切回时钟/解锁渲染前使用。 */
static void wall_time_refresh_now(void)
{
    uint32_t ux = 0;
    if (wall_time_get(&ux, NULL)) {
        (void)wall_time_sync_fields(ux);
    }
}

/* 将已校准的有效时间快照持久化到 /sdcard/mp/clock.bin，防止彻底掉电后归零回 1 月 1 日。
 * force=true 用于刚对时立即落盘；force=false 用于锁屏/深睡前按 >=60 s 节流落盘。 */
static void clock_snapshot_save(bool force)
{
    if (!mp_app_state.storage_ok || s_rtc.magic != MP_RTC_MAGIC ||
        !s_rtc.clock_calibrated) {
        return;
    }
    uint32_t ux = 0;
    if (!wall_time_get(&ux, NULL)) {
        return;
    }
    if (!force && s_clock_saved_unix != 0 && ux >= s_clock_saved_unix &&
        (ux - s_clock_saved_unix) < 60u) {
        return;
    }
    if (mp_clock_save(ux) == 0) {
        s_clock_saved_unix = ux;
    }
}

static void open_clock(uint8_t force_full)
{
    if (mp_app_state.book_open) {
        close_book();
    }
    wall_time_refresh_now();
    go_screen(MP_SCREEN_HOME, force_full);
}

static void show_error_storage(void)
{
    s_error_kind = ERR_STORAGE;
    s_error_rc = 0;
    s_open_fail_valid = false;
    mp_app_state.pending_ok = 0;
    if (s_clock_hidden) {
        return;                       /* 隐藏时钟界面不被错误页顶掉（退出只能靠 ○+× 5 秒） */
    }
    mp_app_state.screen = MP_SCREEN_ERROR;
    mark_dirty();
    scene_commit(1);                  /* 错误页 force_full=1（§5.1） */
}

static void show_error_display(void)
{
    s_error_kind = ERR_DISPLAY;
    s_error_rc = 0;
    mp_app_state.pending_ok = 0;
    if (s_clock_hidden) {
        return;
    }
    mp_app_state.screen = MP_SCREEN_ERROR;
    mark_dirty();
    scene_commit(1);
}

static void show_error_recovery(int rc)
{
    s_error_kind = ERR_RECOVERY;
    s_error_rc = rc;
    mp_app_state.pending_ok = 0;
    if (s_clock_hidden) {
        return;
    }
    mp_app_state.screen = MP_SCREEN_ERROR;
    mark_dirty();
    scene_commit(1);
}

static void open_settings(void)
{
    if (mp_app_state.screen == MP_SCREEN_CLOCK) {
        mp_app_state.set_sel = 0;     /* 从主时钟进设置时光标归零 */
    }
    go_screen(MP_SCREEN_SETTINGS, 0);
}

static void open_select(void)
{
    if (!mp_app_state.storage_ok) {
        show_error_storage();
        return;
    }
    rescan_books();
    mp_custom_rescan_media();
    if (s_done_n == 0) {
        mp_app_state.sel = 0;
        go_screen(MP_SCREEN_EMPTY, 0);
        return;
    }
    if (mp_app_state.sel >= s_done_n) {
        mp_app_state.sel = 0;
    }
    go_screen(MP_SCREEN_SELECT, 0);
}

/* 装载一本书（不切屏）。失败不改动当前状态，调用方决定显示什么。 */
static int book_open_slot(uint16_t slot)
{
    static mp_page_t s_tmp_page;
    mp_book_t b;
    uint32_t len;
    uint32_t pos = 0;
    uint8_t enc;

    if (!mp_app_state.storage_ok) {
        return -1;
    }
    if (mp_app_state.book_open) {
        mp_app_flush_progress();      /* 换书前先落盘（§6.4 时机 2） */
    }
    if (mp_store_read(slot, &b) != 0) {
        return -1;
    }
    len = mp_store_book_size(slot);
    if (len < 16) {
        return -1;                    /* 坏书（PORT_SPEC §6.6-11） */
    }
    enc = (b.enc == MP_ENC_GB2312) ? MP_ENC_GB2312 : MP_ENC_ASCII;

    (void)mp_progress_load(slot, &pos);
    pos = mp_page_clamp(pos, len);
    if (pos >= len) {
        pos = 0;
    }

    book_ctx_t ctx = {slot};
    mp_book_ref_t ref;
    ref.read = book_read_cb;
    ref.ctx = &ctx;
    ref.len = len;
    ref.enc = enc;
    mp_page_cfg_t cfg = read_page_cfg();
    (void)mp_page_measure_cfg(&ref, pos, &cfg, &s_tmp_page);
    if (s_tmp_page.lines == 0) {
        return -1;
    }

    mp_app_state.book_idx = slot;
    mp_app_state.book_len = len;
    mp_app_state.char_pos = pos;
    mp_app_state.page = s_tmp_page;
    mp_app_state.book_open = 1;
    mp_app_state.pos_dirty = 0;
    s_book_ctx.idx = slot;
    s_book_enc = enc;
    s_book_chars_k = b.chars_k;
    if (s_book_chars_k == 0) {
        /* 旧目录项没有字数：按编码粗估，信息页显示"约"。 */
        uint32_t est = (enc == MP_ENC_GB2312) ? (len / 2u) : len;
        s_book_chars_k = (uint16_t)((est + 1023u) / 1024u);
    }
    memcpy(s_book_title, b.title, sizeof(b.title));
    s_book_title[MP_TITLE_MAX] = '\0';
    s_title_enc = title_enc(s_book_title);
    mp_page_hist_reset();
    return 0;
}

static void open_book_from_ui(uint16_t slot)
{
    if (book_open_slot(slot) != 0) {
        show_error_storage();
        if (mp_app_state.storage_ok) {
            /* 存储本身正常、只是这本书打不开：目录里有这条但文件已丢/损坏 */
            s_open_fail_slot = slot;
            s_open_fail_valid = true;
            scene_commit(1);
        }
        return;
    }
    s_open_fail_valid = false;
    go_screen(MP_SCREEN_READ, 0);
}

/* 退出阅读：保存进度、关书，再切屏（§6.4 时机 1）。 */
static void read_exit(uint8_t to)
{
    close_book();
    go_screen(to, 0);
}

/* ------------------------------------------------------------------ *
 * 朗读（esp-tts）：开始/停止、页间自动翻页（与屏幕进度同步）
 * ------------------------------------------------------------------ */

static void tts_stop_all(void)
{
    s_tts_read = false;
    mp_tts_stop();
}

static void tts_toast(const char *msg)
{
    snprintf(s_toast_text, sizeof(s_toast_text), "%s", msg ? msg : "");
    s_toast_until_ms = now_ms() + 2500u;
    if (mp_app_state.screen == MP_SCREEN_READ &&
        !mp_app_state.uploading && !mp_app_state.debug_mode) {
        page_commit();
    }
}

static bool tts_start_current(void)
{
    if (!mp_app_state.book_open || mp_app_state.page.lines == 0u) {
        return false;
    }
    if (!mp_tts_speak_page(&mp_app_state.page, s_book_enc)) {
        s_tts_read = false;
        return false;
    }
    s_tts_read = true;
    return true;
}

static void tts_toggle(void)
{
    if (s_tts_read || mp_tts_is_speaking()) {
        tts_stop_all();
        tts_toast("已停止朗读");
        return;
    }
    if (tts_start_current()) {
        tts_toast("开始朗读");
    } else {
        tts_toast(mp_tts_last_error());
    }
}

/* 语速 0..5：0=原速 1.000x，每档 +1.5%，5=1.075x（引擎 RTF≈0.90，上限不能再快）。
 * 变速只在 pull 侧重采样，朗读中即时生效，不需要重读本页。 */
/* 长按 ◀：语速在 1~5 档之间循环（1→2→3→4→5→1），即时生效并提示。 */
static void tts_speed_cycle(void)
{
    static const char *const k_name[6] = { "原速", "偏慢", "稍慢", "标准", "较快", "最快" };
    uint8_t v = (uint8_t)((mp_settings.tts_speed % 5u) + 1u);
    if (v > 5u) v = 1u;
    mp_settings.tts_speed = v;
    mp_tts_set_speed(v);
    (void)mp_settings_save();
    char buf[48];
    snprintf(buf, sizeof(buf), "语速 %u/5 %s", (unsigned)v, k_name[v]);
    tts_toast(buf);
}

/* 音量 0..100，每档 10；朗读中即时写 ES8311 DAC 音量寄存器。 */
static void tts_volume_step(int delta)
{
    int v = (int)mp_tts_get_volume() + delta * 10;
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    mp_tts_set_volume((uint8_t)v);
    char buf[32];
    snprintf(buf, sizeof(buf), "音量 %d%%", v);
    tts_toast(buf);
}

/* 切换音色（0..2 循环）；正在朗读时用新音色从本页开头重读。 */
static void tts_voice_cycle(void)
{
    uint8_t v = (uint8_t)((mp_tts_get_voice() + 1u) % 3u);
    mp_tts_set_voice(v);
    if (s_tts_read && mp_app_state.book_open && mp_app_state.page.lines > 0u) {
        if (!mp_tts_speak_page(&mp_app_state.page, s_book_enc)) {
            s_tts_read = false;
            tts_toast(mp_tts_last_error());
            return;
        }
    }
    go_screen(MP_SCREEN_READ, 0);
    char buf[32];
    snprintf(buf, sizeof(buf), "音色 %d/3", (int)v + 1);
    tts_toast(buf);
}

static void tts_page_done(void)
{
    if (!s_tts_read) {
        return;
    }
    if (!mp_app_state.book_open) {
        s_tts_read = false;
        mp_tts_stop();
        return;
    }
    uint32_t next = mp_app_state.page.next;
    if (next <= mp_app_state.char_pos || next >= mp_app_state.book_len) {
        s_tts_read = false;
        mp_tts_end_stream();          /* 让环里尾音自然播完 */
        tts_toast("朗读完毕");
        return;
    }
    uint32_t page_chars = count_page_chars(&mp_app_state.page, s_book_enc);
    mp_page_hist_push(mp_app_state.char_pos);
    mp_app_state.char_pos = next;
    if (measure_page(next) != 0) {
        s_tts_read = false;
        mp_tts_stop();
        show_error_storage();
        return;
    }
    uint32_t now = now_ms();
    read_time_flush(now);
    read_page_window_reset();
    stats_add_sat(&mp_stats.read_chars, page_chars);
    s_stats_dirty = 1;
    mark_pos_dirty(now);

    /* 先让下一页开始合成（不停音频，环里尾音继续播），再刷新屏幕：
     * 文本规划与墨水屏刷新并行，翻页衔接不再空一拍。 */
    bool ok = mp_app_state.page.lines > 0u &&
              mp_tts_speak_next(&mp_app_state.page, s_book_enc);

    /* 屏幕进度跟随朗读：阅读页立即翻到新页；锁屏时只后台推进并落盘，解锁即显示当前页。 */
    if (mp_app_state.screen == MP_SCREEN_READ) {
        page_commit();
    } else if (mp_app_state.screen == MP_SCREEN_LOCK) {
        mp_app_flush_progress();
    }
    if (!ok) {
        s_tts_read = false;
        mp_tts_stop();
        tts_toast(mp_tts_last_error());
    }
}

/* ------------------------------------------------------------------ *
 * 阅读翻页
 * ------------------------------------------------------------------ */

static void read_next(void)
{
    tts_stop_all();
    uint32_t next = mp_app_state.page.next;
    if (next <= mp_app_state.char_pos || next >= mp_app_state.book_len) {
        return;                       /* 末页：不重画（§1.9.3） */
    }
    uint32_t page_chars = count_page_chars(&mp_app_state.page, s_book_enc);
    mp_page_hist_push(mp_app_state.char_pos);
    mp_app_state.char_pos = next;
    if (measure_page(next) != 0) {
        show_error_storage();
        return;
    }
    uint32_t now = now_ms();
    read_time_flush(now);
    read_page_window_reset();
    stats_add_sat(&mp_stats.read_chars, page_chars);
    s_stats_dirty = 1;
    mark_pos_dirty(now);
    page_commit();
}

static void read_prev(void)
{
    tts_stop_all();
    uint32_t prev = 0;
    if (!mp_page_hist_pop(&prev)) {
        mp_book_ref_t b = book_ref();
        mp_page_cfg_t cfg = read_page_cfg();
        prev = mp_page_prev_start_cfg(&b, mp_app_state.char_pos, &cfg);
    }
    if (prev >= mp_app_state.char_pos) {
        return;                       /* 无上一页（防御，§4.5） */
    }
    mp_app_state.char_pos = prev;
    if (measure_page(prev) != 0) {
        show_error_storage();
        return;
    }
    uint32_t now = now_ms();
    read_time_flush(now);
    read_page_window_reset();
    mark_pos_dirty(now);
    page_commit();
}

/* ------------------------------------------------------------------ *
 * 阅读信息页 / 跳转 / 删除
 * ------------------------------------------------------------------ */

static void open_book_info(void)
{
    if (!mp_app_state.book_open) {
        return;
    }
    mp_app_state.info_sel = 0;
    go_screen(MP_SCREEN_BOOK_INFO, 0);
}

static void read_enter_jump(void)
{
    if (!mp_app_state.book_open) {
        return;
    }
    mp_app_state.jump_pct = read_percent();
    go_screen(MP_SCREEN_JUMP, 0);
}

static void jump_apply(void)
{
    if (!mp_app_state.book_open) {
        return;
    }
    uint8_t pct = mp_app_state.jump_pct > 100 ? 100 : mp_app_state.jump_pct;
    uint32_t target = (uint32_t)(((uint64_t)mp_app_state.book_len * pct) / 100u);
    mp_book_ref_t b = book_ref();

    if (pct >= 100u || target >= mp_app_state.book_len) {
        mp_page_cfg_t cfg = read_page_cfg();
        target = mp_page_prev_start_cfg(&b, mp_app_state.book_len, &cfg);
    }
    if (target >= mp_app_state.book_len) {
        target = 0;
    }
    mp_app_state.char_pos = target;
    if (measure_page(target) != 0) {
        show_error_storage();
        return;
    }
    mp_page_hist_reset();
    mp_app_state.pos_dirty = 1;
    mp_app_state.pos_dirty_ms = now_ms();
    mp_app_flush_progress();
    go_screen(MP_SCREEN_READ, 0);
}

static void read_reset_progress(void)
{
    if (!mp_app_state.book_open) {
        return;
    }
    mp_app_state.char_pos = 0;
    if (measure_page(0) != 0) {
        show_error_storage();
        return;
    }
    mp_page_hist_reset();
    mp_app_state.pos_dirty = 0;
    (void)mp_progress_save(mp_app_state.book_idx, 0);
    page_commit();
}

static void delete_enter(void)
{
    if (!mp_app_state.book_open) {
        return;
    }
    go_screen(MP_SCREEN_DELETE, 0);
}

static void delete_commit(void)
{
    if (!mp_app_state.book_open) {
        return;
    }
    uint16_t idx = mp_app_state.book_idx;

    /* 先关书：close_book() 会 flush 进度；必须在删除前完成，否则会把刚被
     * mp_store_delete() 清掉的进度又写回该槽。 */
    mp_app_state.pos_dirty = 0;
    close_book();
    if (mp_store_delete(idx) != 0) {
        show_error_storage();
        return;
    }
    rescan_books();
    mp_custom_rescan_media();
    if (s_done_n == 0) {
        mp_app_state.sel = 0;
        go_screen(MP_SCREEN_EMPTY, 0);
    } else {
        if (mp_app_state.sel >= s_done_n) {
            mp_app_state.sel = 0;
        }
        go_screen(MP_SCREEN_SELECT, 0);
    }
}

static void toc_open(void)
{
    if (!mp_app_state.book_open) {
        return;
    }
    if (!mp_app_state.storage_ok) {
        show_error_storage();
        return;
    }
    uint16_t count = 0;
    if (mp_toc_ensure(mp_app_state.book_idx, mp_app_state.book_len,
                      s_book_enc, &count) != 0) {
        show_error_storage();
        return;
    }
    mp_app_state.toc_count = count;
    s_toc_win_valid = 0;
    s_toc_win_n = 0;
    if (count == 0) {
        mp_app_state.toc_sel = 0;
        go_screen(MP_SCREEN_TOC_EMPTY, 0);
        return;
    }
    mp_app_state.toc_sel =
        mp_toc_find_for_pos(mp_app_state.book_idx, count, mp_app_state.char_pos);
    go_screen(MP_SCREEN_TOC, 0);
}

static void toc_step(int delta)
{
    uint16_t count = mp_app_state.toc_count;
    if (count == 0) {
        return;
    }
    int cur = (int)mp_app_state.toc_sel;
    int nxt;
    if (delta == 1 || delta == -1) {
        /* 短按单步：首尾循环，与书库/设置列表手势一致。 */
        nxt = (cur + delta + (int)count) % (int)count;
    } else {
        /* 长按大步快翻：停在首/末章，防止翻过头回绕。 */
        nxt = cur + delta;
        if (nxt < 0) {
            nxt = 0;
        } else if (nxt >= (int)count) {
            nxt = (int)count - 1;
        }
    }
    if (nxt != cur) {
        mp_app_state.toc_sel = (uint16_t)nxt;
        page_commit();
    }
}

static void toc_activate(void)
{
    if (!mp_app_state.book_open || mp_app_state.toc_count == 0) {
        return;
    }
    uint16_t sel = mp_app_state.toc_sel;
    if (sel >= mp_app_state.toc_count) {
        sel = (uint16_t)(mp_app_state.toc_count - 1u);
    }

    mp_toc_entry_t ent;
    if (s_toc_win_valid && sel >= s_toc_win_scroll &&
        sel < (uint16_t)(s_toc_win_scroll + s_toc_win_n)) {
        ent = s_toc_win[sel - s_toc_win_scroll];
    } else if (mp_toc_read_entry(mp_app_state.book_idx, sel, &ent) != 0) {
        show_error_storage();
        return;
    }

    uint32_t target = ent.offset;
    if (target >= mp_app_state.book_len) {
        target = 0;
    }
    mp_app_state.char_pos = target;
    if (measure_page(target) != 0) {
        show_error_storage();
        return;
    }
    mp_page_hist_reset();
    mp_app_state.pos_dirty = 1;
    mp_app_state.pos_dirty_ms = now_ms();
    mp_app_flush_progress();
    go_screen(MP_SCREEN_READ, 0);
}

static void info_activate(void)
{
    switch (mp_app_state.info_sel) {
    case 0:
        toc_open();
        break;
    case 1:
        read_enter_jump();
        break;
    case 2:
        read_reset_progress();
        break;
    case 3:
        read_exit(MP_SCREEN_SELECT);
        break;
    case 4:
        delete_enter();
        break;
    case 5:
        tts_voice_cycle();
        break;
    default:
        break;
    }
}

static void info_step(int dir)
{
    mp_app_state.info_sel =
        (uint8_t)((mp_app_state.info_sel + dir + MP_INFO_ACT_ROWS) %
                  MP_INFO_ACT_ROWS);
    page_commit();
}

/* ------------------------------------------------------------------ *
 * 时间日期设置向导
 * ------------------------------------------------------------------ */

static uint32_t days_from_civil(uint16_t y, uint8_t m, uint8_t d)
{
    /* Howard Hinnant 的 days_from_civil；2020..2099 内不会溢出。 */
    uint32_t yy = y;
    yy -= (m <= 2) ? 1u : 0u;
    uint32_t era = yy / 400u;
    uint32_t yoe = yy - era * 400u;
    int mm = (int)m + (m > 2 ? -3 : 9);
    uint32_t doy = (uint32_t)((153 * mm + 2) / 5 + (int)d - 1);
    uint32_t doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return era * 146097u + doe - 719468u;
}

static void civil_from_days(uint32_t days, uint16_t *year, uint8_t *month,
                            uint8_t *day)
{
    /* Howard Hinnant 的 civil_from_days 算法，与 days_from_civil 互逆。 */
    int64_t z = (int64_t)days + 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    uint32_t doe = (uint32_t)(z - era * 146097);
    uint32_t yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
    int64_t y = (int64_t)yoe + era * 400;
    uint32_t doy = doe - (365u * yoe + yoe / 4u - yoe / 100u);
    uint32_t mp = (5u * doy + 2u) / 153u;
    uint32_t d = doy - (153u * mp + 2u) / 5u + 1u;
    uint32_t m = mp + (mp < 10u ? 3u : (uint32_t)-9);
    y += (m <= 2u) ? 1 : 0;
    *year = (uint16_t)y;
    *month = (uint8_t)m;
    *day = (uint8_t)d;
}

static void time_clamp_day(void)
{
    uint8_t max = days_in_month(mp_app_state.set_month, mp_app_state.set_year);
    if (mp_app_state.set_day < 1) {
        mp_app_state.set_day = 1;
    } else if (mp_app_state.set_day > max) {
        mp_app_state.set_day = max;
    }
}

static void enter_time_set(void)
{
    mp_app_state.set_year = s_year;
    mp_app_state.set_month = mp_app_state.month;
    mp_app_state.set_day = mp_app_state.day;
    mp_app_state.set_hour = mp_app_state.hour;
    mp_app_state.set_min = mp_app_state.min;
    mp_app_state.time_step = 0;
    go_screen(MP_SCREEN_TIME_SET, 0);
}

static void time_value_step(int dir)
{
    switch (mp_app_state.time_step % MP_TIME_FIELDS) {
    case 0: {
        int y = (int)mp_app_state.set_year + dir;
        if (y < 2020) {
            y = 2099;
        } else if (y > 2099) {
            y = 2020;
        }
        mp_app_state.set_year = (uint16_t)y;
        time_clamp_day();
        break;
    }
    case 1: {
        int m = (int)mp_app_state.set_month + dir;
        if (m < 1) {
            m = 12;
        } else if (m > 12) {
            m = 1;
        }
        mp_app_state.set_month = (uint8_t)m;
        time_clamp_day();
        break;
    }
    case 2: {
        int max = days_in_month(mp_app_state.set_month, mp_app_state.set_year);
        int d = (int)mp_app_state.set_day + dir;
        if (d < 1) {
            d = max;
        } else if (d > max) {
            d = 1;
        }
        mp_app_state.set_day = (uint8_t)d;
        break;
    }
    case 3:
        mp_app_state.set_hour =
            (uint8_t)((mp_app_state.set_hour + dir + 24) % 24);
        break;
    default:
        mp_app_state.set_min =
            (uint8_t)((mp_app_state.set_min + dir + 60) % 60);
        break;
    }
    page_commit();
}

static void time_commit(void)
{
    uint32_t days = days_from_civil(mp_app_state.set_year,
                                    mp_app_state.set_month,
                                    mp_app_state.set_day);
    uint32_t unix_s = days * 86400u +
                      (uint32_t)mp_app_state.set_hour * 3600u +
                      (uint32_t)mp_app_state.set_min * 60u;
    uint8_t week = (uint8_t)((days + 3u) % 7u + 1u);   /* 1970-01-01 = 周四 */
    uint32_t now = now_ms();

    apply_time(unix_s, mp_app_state.set_year, mp_app_state.set_month,
               mp_app_state.set_day, week, now);
    mp_app_state.time_done_until_ms = now + 1200u;
    go_screen(MP_SCREEN_TIME_DONE, 0);
}

static void time_next(void)
{
    if (mp_app_state.time_step + 1u < MP_TIME_FIELDS) {
        mp_app_state.time_step++;
        page_commit();
    } else {
        time_commit();
    }
}

static void load_lock_image_slot(uint8_t slot)
{
    s_lock_valid = 0;
    if (!mp_app_state.storage_ok || !mp_store_lock_valid_slot(slot)) {
        return;
    }
    if (mp_store_lock_read_slot(slot, s_lock_img, sizeof(s_lock_img)) == 0) {
        s_lock_valid = 1;
    }
}

static void load_lock_image(void)
{
    load_lock_image_slot(mp_settings.active_wp_slot);
}

/* ------------------------------------------------------------------ *
 * 隐藏时钟界面（长按 ○+× 进入；界面内持续按住 ○+× 5 秒退出；无退出提示）
 *   - 进入/退出只由 tick 里的 clock_hidden_combo_tick() 统一触发；
 *   - 界面沿用“设置 -> 时间样式”的时钟表盘页（mp_custom_render_clock_setting），
 *     屏上不显示任何退出提示；界面内只保留 ◀/▶ 换表盘、○ 应用样式；
 *   - s_clock_hidden 仅驻留 RAM，拔电池/掉电重启后必回主桌面 HOME。
 * ------------------------------------------------------------------ */

/* 当前屏幕是否允许进入隐藏时钟界面：锁屏、恢复原厂确认页、低电关机页等关键路径不接管。 */
static bool clock_hidden_entry_allowed(void)
{
    if (mp_app_state.debug_mode || mp_app_state.uploading) {
        return false;
    }
    if (mp_app_state.bl_popup || mp_app_state.charge_popup) {
        return false;
    }
    switch (mp_app_state.screen) {
    case MP_SCREEN_LOCK:
    case MP_SCREEN_RESTORE:
    case MP_SCREEN_LOW_BATT:
        return false;
    default:
        return true;
    }
}

static void clock_hidden_enter(uint32_t now)
{
    s_clock_hidden_prev_screen = mp_app_state.screen;
    s_clock_hidden = 1;
    mp_custom.clock_plain = 1;
    mp_custom.clock_preview_style = mp_settings.clock_style % MP_CLOCK_STYLE_COUNT;
    load_lock_image();
    ESP_LOGI(TAG, "hidden clock: enter from screen=%u",
             (unsigned)s_clock_hidden_prev_screen);
    go_screen(MP_SCREEN_CLOCK_SETTING, 0);
    mp_app_state.last_input_ms = now;
}

static void clock_hidden_exit(uint32_t now)
{
    uint8_t prev = s_clock_hidden_prev_screen;
    uint8_t dst = prev;
    s_clock_hidden = 0;
    mp_custom.clock_plain = 0;
    if (dst >= MP_SCREEN_COUNT || dst == MP_SCREEN_LOCK ||
        dst == MP_SCREEN_CLOCK_SETTING) {
        /* 从“设置 -> 时间样式”正常入口进入时回设置页；其余非法来源兜底回主桌面。 */
        dst = (prev == MP_SCREEN_CLOCK_SETTING) ? MP_SCREEN_SETTINGS : MP_SCREEN_HOME;
    }
    ESP_LOGI(TAG, "hidden clock: exit -> screen=%u", (unsigned)dst);
    go_screen(dst, 0);
    mp_app_state.last_input_ms = now;
}

/* 每个 tick 调用：监视 ○+× 同时按住，满 800 ms 进入隐藏时钟；在隐藏时钟内满 5 秒退出。
 * 两键同时按住期间置位 s_combo_swallow_until_ms，屏蔽 ○/× 单键单击副作用（松手后 400 ms 内仍屏蔽）。 */
static void clock_hidden_combo_tick(uint32_t now)
{
    bool both = input_key_held(KEY_OK) && input_key_held(KEY_MENU);

    if (!both) {
        if (s_combo_holding) {
            s_combo_swallow_until_ms = now + 400u;
        }
        s_combo_holding = 0;
        s_combo_start_ms = 0;
        s_combo_fired = 0;
        return;
    }

    mp_app_state.pending_ok = 0;      /* 组合按住期间取消待发的 ○ 单击 */
    s_combo_swallow_until_ms = now + 400u;

    if (!s_combo_holding) {
        s_combo_holding = 1;
        s_combo_start_ms = now;
        s_combo_fired = 0;
        return;
    }
    if (s_combo_fired) {
        return;                       /* 本次按住已触发过进入/退出，松手前不再重复 */
    }
    uint32_t held = (uint32_t)(now - s_combo_start_ms);
    if (s_clock_hidden) {
        if (held >= MP_CLOCK_HIDDEN_EXIT_MS) {
            s_combo_fired = 1;
            clock_hidden_exit(now);
        }
        return;
    }
    if (held >= MP_CLOCK_HIDDEN_ENTRY_MS && clock_hidden_entry_allowed()) {
        s_combo_fired = 1;
        clock_hidden_enter(now);
    }
}

static void lock_enter(void)
{
    if (s_clock_hidden) {
        return;                       /* 隐藏时钟界面内禁止锁屏/深睡，退出只能靠 ○+× 长按 5 秒 */
    }
    if (mp_app_state.screen == MP_SCREEN_LOCK) {
        return;
    }
    uint32_t now = now_ms();
    read_time_flush(now);
    /* 锁屏要先出图：上传会话期间不重绘（§5.5），所以先把会话回滚掉。
     * 半本书的槽本来也不会是 DONE。 */
    if (mp_app_state.uploading) {
        upload_abort();
    }
    mp_app_state.bl_popup = 0;
    mp_app_state.charge_popup = 0;
    mp_app_state.charge_popup_until_ms = 0;
    mp_app_state.prev_screen = mp_app_state.screen;
    mp_custom.lock_prev_screen = mp_app_state.screen;
    mp_custom.lock_show_time = 0;
    mp_custom.lock_time_until_ms = 0;
    mp_app_state.locked_from_read =
        (mp_app_state.screen == MP_SCREEN_READ ||
         mp_app_state.screen == MP_SCREEN_BOOK_INFO ||
         mp_app_state.screen == MP_SCREEN_TOC ||
         mp_app_state.screen == MP_SCREEN_TOC_EMPTY ||
         mp_app_state.screen == MP_SCREEN_JUMP) ? 1 : 0;
    mp_app_state.lock_prompt = 0;
    mp_app_state.lock_prompt_until_ms = 0;
    mp_app_state.pending_ok = 0;
    mp_app_state.lock_enter_ms = now;
    s_lock_ok_down = 0;
    s_lock_ok_down_ms = 0;
    mp_app_state.ble_off_ms = 0;
    clear_restore_arm();

    mp_app_flush_progress();          /* §6.4 时机 3：锁屏（scene_commit 之前） */
    clock_snapshot_save(false);       /* 锁屏前按需更新 SD 时间快照，防意外断电归零 */
    if (mp_app_state.has_backlight) {
        mp_backlight_suspend();       /* 锁屏关闭背光待机省电 */
    }
    mp_custom_wp_rotate();            /* 顺序/随机壁纸轮换 */
    load_lock_image();
    mp_app_state.screen = MP_SCREEN_LOCK;
    s_read_tracking = 0;
    s_read_rem_ms = 0;
    s_read_page_secs = 0;
    mark_dirty();
    scene_commit(1);                  /* 锁屏一律场景全刷（§1.5.6 / §5.2） */
}

/* 纯锁屏图模式下按其他键（或短按 OK）跳转解锁提示页，10 秒后自动复原。 */
static void lock_show_prompt(uint32_t now)
{
    if (mp_app_state.screen != MP_SCREEN_LOCK) {
        return;
    }
    if (mp_settings.lock_display != MP_LOCK_DISP_IMAGE || !s_lock_valid) {
        return;
    }
    mp_app_state.lock_prompt_until_ms = now + 10000u;
    if (!mp_app_state.lock_prompt) {
        mp_app_state.lock_prompt = 1;
        page_commit();
    }
}

static void unlock(uint32_t now)
{
    if (mp_app_state.screen != MP_SCREEN_LOCK) {
        return;
    }
    s_lock_ok_down = 0;
    s_lock_ok_down_ms = 0;
    mp_app_state.lock_prompt = 0;
    mp_app_state.lock_prompt_until_ms = 0;
    mp_app_state.pending_ok = 0;
    /* 满 1 秒解锁瞬间先恢复背光再读盘刷屏，零延迟反馈已唤醒可松手。 */
    if (mp_app_state.has_backlight) {
        (void)mp_backlight_set(mp_settings.backlight_level);
    }
    mp_custom.lock_show_time = 0;
    mp_custom.lock_time_until_ms = 0;
    if (mp_app_state.locked_from_read && mp_app_state.book_open) {
        mp_app_state.screen = MP_SCREEN_READ;
        mp_page_hist_reset();         /* §4.5：解锁回阅读要清历史 */
        if (measure_page(mp_app_state.char_pos) != 0) {
            show_error_storage();
        } else {
            scene_commit(1);          /* 回阅读并全刷当前页（§2.4） */
        }
    } else {
        wall_time_refresh_now();
        uint8_t dst = mp_custom.lock_prev_screen;
        if (dst == MP_SCREEN_LOCK || dst >= MP_SCREEN_COUNT || dst == MP_SCREEN_CLOCK) {
            dst = MP_SCREEN_HOME;
        }
        mp_app_state.screen = dst;
        scene_commit(0);
    }
    mp_app_state.locked_from_read = 0;
    {
        uint32_t cur = now_ms();
        if ((int32_t)(cur - now) > 0) {
            now = cur;
        }
    }
    mp_app_state.last_input_ms = now;
    if (mp_app_state.screen == MP_SCREEN_READ) {
        read_page_window_reset();
    }
    read_time_flush(now);
}

/* ------------------------------------------------------------------ *
 * 恢复原厂
 * ------------------------------------------------------------------ */

static void restore_enter(void)
{
    char detail[64];
    recovery_rc_t rc;

    /* 面板未就绪就拒绝：画什么都不会出现（§8.2），不写 flash、不切屏。 */
    if (!display_ready()) {
        ESP_LOGW(TAG, "restore: panel not ready");
        return;
    }
    if (mp_app_state.debug_mode) {
        return;
    }

    rc = recovery_stock_probe(detail, sizeof(detail));
    if (rc != RECOVERY_OK) {
        ESP_LOGW(TAG, "restore: probe rc=%d (%s)", (int)rc, detail);
        show_error_recovery(rc);
        return;
    }

    if (mp_app_state.uploading) {
        /* 提交前不留任何写会话（mp_store_sync_close() 的语义在这里用 abort 代替）。 */
        if (s_up_kind == UP_BOOK && s_up_slot < MP_MAX_SLOTS) {
            mp_store_abort(s_up_slot);
        }
        s_up_kind = UP_NONE;
        s_up_slot = MP_SLOT_INVALID;
        mp_app_state.uploading = 0;
        mp_ble_set_upload_active(0);
    }

    mp_app_state.prev_screen = MP_SCREEN_SETTINGS;
    mp_app_state.screen = MP_SCREEN_RESTORE;
    mp_app_state.restore_armed = 0;
    mp_app_state.restore_key_ok = 0;
    mp_app_state.pending_ok = 0;

    uint32_t before = frames_now();
    if (render() != 0) {
        return;
    }
    display_post(s_fb, DISPLAY_MODE_FULL);
    display_flush_wait(8000);
    if (frames_now() == before) {
        /* 面板就绪但这一帧没上屏（§8.3 的 frames 判定）。 */
        ESP_LOGW(TAG, "restore: frame did not reach the panel");
        show_error_display();
        return;
    }

    /* 这 8 s 里 input 任务还在入队：先抽干，再 armed（§8.3 的关键一步）。 */
    key_event_t ev;
    while (input_get(&ev, 0)) {
        /* 丢弃 */
    }
    mp_app_state.restore_armed = 1;
    ESP_LOGI(TAG, "restore armed");
}

static void restore_cancel(void)
{
    mp_app_state.restore_armed = 0;
    mp_app_state.restore_key_ok = 0;
    go_screen(MP_SCREEN_SETTINGS, 0);
}

static void restore_commit(void)
{
    char detail[64];
    recovery_rc_t rc;

    mp_app_flush_progress();          /* §6.4 时机 5：提交前保存进度 */
    rc = recovery_stock_commit(detail, sizeof(detail));
    mp_app_state.restore_armed = 0;
    mp_app_state.restore_key_ok = 0;

    if (rc == RECOVERY_OK) {
        if (!display_ready()) {
            esp_restart();
        }
        render_restore_ok();
        display_post(s_fb, DISPLAY_MODE_AUTO);
        display_flush_wait(8000);
        vTaskDelay(pdMS_TO_TICKS(3000));
        esp_restart();
    }

    ESP_LOGW(TAG, "restore: commit rc=%d (%s)", (int)rc, detail);
    show_error_recovery(rc);          /* 失败绝不重启 */
}

/* ------------------------------------------------------------------ *
 * 错误页的重试
 * ------------------------------------------------------------------ */

static void retry_action(void)
{
    switch (s_error_kind) {
    case ERR_STORAGE: {
        if (mp_app_state.uploading) {
            upload_abort();           /* 重新挂载前不能留着写句柄 */
        }
        if (!storage_sd_ok()) {
            (void)storage_init();
        } else {
            (void)storage_rescan();
        }
        if (storage_sd_ok() && mp_store_init() == 0) {
            mp_app_state.storage_ok = 1;
            rescan_books();
    mp_custom_rescan_media();
            s_error_kind = ERR_NONE;
            open_clock(1);
        } else {
            show_error_storage();
        }
        break;
    }
    case ERR_DISPLAY:
        /* 面板就绪但帧没上屏：重发一次错误页；还不行就保持原样。 */
        scene_commit(1);
        break;
    case ERR_RECOVERY:
        restore_enter();              /* 重新 probe，通过就回到确认页 */
        break;
    default:
        open_clock(0);
        break;
    }
}

/* ------------------------------------------------------------------ *
 * 列表 / 设置动作
 * ------------------------------------------------------------------ */

static void cursor_step(uint16_t *sel, uint16_t count, int dir)
{
    if (count == 0) {
        return;
    }
    int s = (int)*sel + dir;
    if (s < 0) {
        s = (int)count - 1;
    } else if (s >= (int)count) {
        s = 0;
    }
    *sel = (uint16_t)s;
}

static void select_activate(void)
{
    if (!mp_app_state.storage_ok) {
        show_error_storage();
        return;
    }
    if (mp_app_state.sel >= s_done_n) {
        return;                       /* 列表只有书；退出走 MENU/[×]返回 */
    }
    open_book_from_ui(s_done[mp_app_state.sel]);
}

static void enter_backlight(void)
{
    if (!mp_app_state.has_backlight) {
        return;
    }
    uint8_t lv = mp_settings.backlight_level % MP_BACKLIGHT_LEVEL_COUNT;
    mp_app_state.bl_saved_level = lv;
    mp_app_state.bl_edit_level = lv;
    go_screen(MP_SCREEN_BACKLIGHT, 0);
}

static void bl_step(int dir)
{
    if (!mp_app_state.has_backlight) {
        return;
    }
    int cur = (int)(mp_app_state.bl_edit_level % MP_BACKLIGHT_LEVEL_COUNT);
    int nxt = cur + dir;
    if (nxt < 0) {
        nxt = 0;
    } else if (nxt > MP_BL_LEVEL_MAX) {
        nxt = MP_BL_LEVEL_MAX;
    }
    if (nxt != cur) {
        mp_app_state.bl_edit_level = (uint8_t)nxt;
        (void)mp_backlight_set(mp_app_state.bl_edit_level);
        page_commit();
    }
}

static void bl_page_confirm(void)
{
    mp_settings.backlight_level =
        mp_app_state.bl_edit_level % MP_BACKLIGHT_LEVEL_COUNT;
    (void)mp_backlight_set(mp_settings.backlight_level);
    (void)mp_settings_save();
    go_screen(MP_SCREEN_SETTINGS, 0);
}

static void bl_page_cancel(void)
{
    uint8_t saved = mp_app_state.bl_saved_level % MP_BACKLIGHT_LEVEL_COUNT;
    mp_app_state.bl_edit_level = saved;
    (void)mp_backlight_set(saved);
    go_screen(MP_SCREEN_SETTINGS, 0);
}

static void bl_popup_open(void)
{
    if (!mp_app_state.has_backlight) {
        return;
    }
    uint32_t now = now_ms();
    read_time_pause(now);
    uint8_t lv = mp_settings.backlight_level % MP_BACKLIGHT_LEVEL_COUNT;
    mp_app_state.bl_saved_level = lv;
    mp_app_state.bl_edit_level = lv;
    mp_app_state.bl_popup = 1;
    mp_app_state.charge_popup = 0;
    mp_app_state.charge_popup_until_ms = 0;
    mp_app_state.pending_ok = 0;
    page_commit();
}

static void bl_popup_confirm(void)
{
    mp_settings.backlight_level =
        mp_app_state.bl_edit_level % MP_BACKLIGHT_LEVEL_COUNT;
    (void)mp_backlight_set(mp_settings.backlight_level);
    (void)mp_settings_save();
    mp_app_state.bl_popup = 0;
    mp_app_state.pending_ok = 0;
    read_time_flush(now_ms());
    page_commit();
}

static void bl_popup_cancel(void)
{
    uint8_t saved = mp_app_state.bl_saved_level % MP_BACKLIGHT_LEVEL_COUNT;
    mp_app_state.bl_edit_level = saved;
    (void)mp_backlight_set(saved);
    mp_app_state.bl_popup = 0;
    mp_app_state.pending_ok = 0;
    read_time_flush(now_ms());
    page_commit();
}

/* 静默关闭未确认的背光浮窗并恢复进入前亮度（用于切屏兜底，不额外触发旧屏重绘）。 */
static void bl_popup_discard_silent(void)
{
    if (!mp_app_state.bl_popup) {
        return;
    }
    uint8_t saved = mp_app_state.bl_saved_level % MP_BACKLIGHT_LEVEL_COUNT;
    mp_app_state.bl_edit_level = saved;
    if (mp_app_state.has_backlight) {
        (void)mp_backlight_set(saved);
    }
    mp_app_state.bl_popup = 0;
}

static void settings_step(int dir)
{
    uint8_t count = 0;
    (void)settings_items(&count);
    uint8_t sel = mp_app_state.set_sel;
    if (sel >= count) {
        sel = 0;
    }
    mp_app_state.set_sel = (uint8_t)(((int)sel + dir + (int)count) % (int)count);
}

static void settings_activate(void)
{
    uint8_t count = 0;
    const uint8_t *items = settings_items(&count);
    if (mp_app_state.set_sel >= count) {
        return;
    }
    switch ((set_item_t)items[mp_app_state.set_sel]) {
    case SET_ITEM_BLE:
        if (mp_settings.ble_enabled) {
            mp_settings.ble_enabled = 0;
            mp_ble_stop();
            /* 停栈后清掉残留连接事件，避免重开蓝牙后被旧断连标志干扰。 */
            s_conn_lost = 0;
            s_conn_up = 0;
            s_status_pending = 0;
            mp_app_state.ble_off_ms = now_ms();
        } else {
            mp_settings.ble_enabled = 1;
            ble_touch(now_ms());
            if (mp_ltvox_bench_running()) {
                /* 测速任务正占着内存：先保持“开”，测速结束后看门狗会自动拉起。 */
            } else {
                int brc = mp_ble_start();
                if (brc != 0) {
                    /* 起不来最常见的原因是引擎工作区（91 KB）占着堆：远程通道优先，
                     * 先把工作区还给堆再试一次（朗读需要时 arena_ensure 会再抢）。 */
                    mp_ltvox_drop_arena();
                    brc = mp_ble_start();
                }
                if (brc == 0) {
                    mp_ble_adv(1);
                    const power_status_t *p = pw();
                    if (p->valid) {
                        mp_ble_publish_battery(p->percent, p->mv);
                    }
                } else {
                    ESP_LOGE(TAG, "mp_ble_start failed; revert ble_enabled=0");
                    mp_settings.ble_enabled = 0;
                }
            }
        }
        (void)mp_settings_save();
        page_commit();
        break;
    case SET_ITEM_GC:
        mp_settings.gc_interval_idx =
            (uint8_t)((mp_settings.gc_interval_idx + 1) % MP_GC_INTERVAL_COUNT);
        display_set_gc((uint8_t)mp_gc_interval[mp_settings.gc_interval_idx], 0u);
        (void)mp_settings_save();
        page_commit();
        break;
    case SET_ITEM_SLEEP:
        mp_settings.sleep_timeout_idx =
            (uint8_t)((mp_settings.sleep_timeout_idx + 1) % MP_SLEEP_TIMEOUT_COUNT);
        (void)mp_settings_save();
        page_commit();
        break;
    case SET_ITEM_WP_SLOT:
        mp_custom.wp_preview_slot = mp_settings.active_wp_slot % MP_WP_SLOT_COUNT;
        load_lock_image_slot(mp_custom.wp_preview_slot);
        go_screen(MP_SCREEN_WP_SETTING, 0);
        break;
    case SET_ITEM_CLOCK_STYLE:
        mp_custom.clock_preview_style = mp_settings.clock_style % MP_CLOCK_STYLE_COUNT;
        load_lock_image();
        go_screen(MP_SCREEN_CLOCK_SETTING, 0);
        break;
    case SET_ITEM_READ_FONT:
        mp_settings.read_font_px = (mp_settings.read_font_px == 10u) ? 12u
                                 : (mp_settings.read_font_px == 12u) ? 14u
                                 : (mp_settings.read_font_px == 14u) ? 16u : 10u;
        if (mp_app_state.book_open) {
            mp_page_hist_reset();
            (void)measure_page(mp_app_state.char_pos);
        }
        (void)mp_settings_save();
        page_commit();
        break;
    case SET_ITEM_READ_DIR:
        mp_settings.read_dir = (mp_settings.read_dir == MP_READ_DIR_PORTRAIT)
                                   ? MP_READ_DIR_LANDSCAPE
                                   : MP_READ_DIR_PORTRAIT;
        if (mp_app_state.book_open) {
            mp_page_hist_reset();
            (void)measure_page(mp_app_state.char_pos);
        }
        (void)mp_settings_save();
        page_commit();
        break;
    case SET_ITEM_BACKLIGHT:
        if (mp_app_state.has_backlight) {
            enter_backlight();
        }
        break;
    case SET_ITEM_TIME:
        enter_time_set();
        break;
    case SET_ITEM_READ_STATS:
        go_screen(MP_SCREEN_READ_STATS, 0);
        break;
    case SET_ITEM_ABOUT:
        go_screen(MP_SCREEN_ABOUT, 0);
        break;
    case SET_ITEM_BENCH:
        /* 测速要 91 KB 工作区 + 12 KB 栈，蓝牙协议栈占约 60 KB，三者同时在场
         * 必然有一个拿不到（表现为点了没反应，或测完蓝牙再也打不开）。
         * 测速是手动的一次性操作，先把蓝牙让出去，测完由看门狗自动拉回来。 */
        if (mp_ble_running()) {
            mp_ble_stop();
        }
        mp_ltvox_bench_force();
        break;
    case SET_ITEM_OTA_FIX: {
        uint32_t now = now_ms();
        if (!s_otafix_arm || (uint32_t)(now - s_otafix_arm_ms) > 10000u) {
            /* 第一步：武装，不动 Flash。 */
            s_otafix_arm = 1;
            s_otafix_arm_ms = now;
            mark_dirty();
            page_commit();
            break;
        }
        /* 第二步：真写，只碰 0x530000 一个 4 KiB 扇区，耗时几十毫秒。 */
        s_otafix_arm = 0;
        uint8_t head[4] = { 0 };
        s_otafix_rc = (int8_t)mp_ota_stage_repair(head);
        mark_dirty();
        page_commit();
        break;
    }
    case SET_ITEM_RESTORE:
        restore_enter();              /* 唯一入口：OK 短按进确认页（D15） */
        break;
    default:
        break;
    }
}

/* ------------------------------------------------------------------ *
 * 按键归约
 * ------------------------------------------------------------------ */

static void manual_full(void)
{
    display_request_full();           /* §5.2：不阻塞、不等待 */
}

static void debug_draw(uint16_t y)
{
    if (s_clock_hidden) {
        return;                       /* 隐藏时钟界面不接受 DEBUG 画线，避免顶掉表盘 */
    }
    if (y > (MP_FB_H - 1)) {
        y = MP_FB_H - 1;
    }
    mp_app_state.debug_mode = 1;
    mp_app_state.debug_until_ms = now_ms() + 30000u;
    mp_app_state.pending_ok = 0;
    if (display_ready() && render() == 0) {
        /* 一条全宽横线：帧 bit=0 是黑。 */
        for (int x = 0; x < MP_FB_W; x++) {
            s_fb[y * MP_FB_ROW_BYTES + (x >> 3)] &= (uint8_t)~(0x80u >> (x & 7));
        }
        display_post(s_fb, DISPLAY_MODE_FULL);
        display_flush_wait(2000);
    }
}

static void debug_exit(void)
{
    if (!mp_app_state.debug_mode) {
        return;
    }
    mp_app_state.debug_mode = 0;
    mp_app_state.debug_until_ms = 0;
    if (s_clock_hidden) {
        /* 隐藏时钟界面不被 DEBUG 退出路径带走：只清 debug，保持时钟界面。 */
        mp_app_state.pending_ok = 0;
        scene_commit(0);
        return;
    }
    if (mp_app_state.book_open) {
        close_book();
    }
    clear_restore_arm();              /* DEBUG 也是离开确认页的一条路径 */
    mp_app_state.screen = MP_SCREEN_CLOCK;
    mp_app_state.pending_ok = 0;
    mark_dirty();
    scene_commit(1);
}

static void ok_single_action(uint32_t now)
{
    switch (mp_app_state.screen) {
    case MP_SCREEN_CLOCK:
        open_select();
        break;
    case MP_SCREEN_SELECT:
        select_activate();
        break;
    case MP_SCREEN_READ:
        read_next();
        break;
    case MP_SCREEN_SETTINGS:
        settings_activate();
        break;
    case MP_SCREEN_ABOUT:
        go_screen(MP_SCREEN_SETTINGS, 0);
        break;
    case MP_SCREEN_LOCK:
        lock_show_prompt(now);        /* 锁屏图短按 ○ 跳解锁提示页；长按 ○ 才解锁 */
        break;
    case MP_SCREEN_EMPTY:
        rescan_books();
    mp_custom_rescan_media();               /* [○]刷新：重扫目录 */
        if (s_done_n > 0) {
            open_select();
        } else {
            page_commit();
        }
        break;
    case MP_SCREEN_ERROR:
        retry_action();
        break;
    case MP_SCREEN_RESTORE:
        break;
    case MP_SCREEN_BOOK_INFO:
        info_activate();
        break;
    case MP_SCREEN_TOC:
        toc_activate();
        break;
    case MP_SCREEN_TOC_EMPTY:
        read_enter_jump();
        break;
    case MP_SCREEN_JUMP:
        jump_apply();
        break;
    case MP_SCREEN_TIME_SET:
        time_next();
        break;
    case MP_SCREEN_BACKLIGHT:
        bl_page_confirm();
        break;
    case MP_SCREEN_READ_STATS:
        break;
    case MP_SCREEN_DELETE:
    case MP_SCREEN_TIME_DONE:
    case MP_SCREEN_LOW_BATT:
    default:
        break;
    case MP_SCREEN_NO_LOCK_IMG:
        go_screen(MP_SCREEN_SETTINGS, 0);
        break;
    }
}

/* OK 的 350 ms 多击门（§2.3）。到点后补发本屏的单击动作。 */
static void poll_pending_ok(uint32_t now)
{
    if (!mp_app_state.pending_ok) {
        return;
    }
    if ((uint32_t)(now - mp_app_state.pending_ok_ms) <= MP_DCLICK_MS) {
        return;
    }
    mp_app_state.pending_ok = 0;
    ok_single_action(now);
}

static void on_ok_click(uint32_t now)
{
    if (mp_app_state.pending_ok &&
        (uint32_t)(now - mp_app_state.pending_ok_ms) <= MP_DCLICK_MS) {
        mp_app_state.pending_ok = 0;
        /* 双击：READ 上=上一页；其它屏=无动作且吞掉这对单击（§2.3）。 */
        if (mp_app_state.screen == MP_SCREEN_READ) {
            read_prev();
        }
        return;
    }
    mp_app_state.pending_ok = 1;
    mp_app_state.pending_ok_ms = now;
}

static void on_ok_long(uint32_t now)
{
    (void)now;
    mp_app_state.pending_ok = 0;      /* 长按优先（§2.3） */

    if (mp_app_state.screen == MP_SCREEN_RESTORE) {
        /* 唯一例外：armed && 见过新的 OK DOWN 才提交（§8.3）。 */
        if (mp_app_state.restore_armed && mp_app_state.restore_key_ok) {
            restore_commit();
        }
        return;
    }
    if (mp_app_state.screen == MP_SCREEN_LOCK) {
        /* 仅确认进入锁屏后收到过新的 OK DOWN 才就地解锁，防止长按锁屏未松手或误发自解锁。 */
        if (s_lock_ok_down) {
            s_lock_ok_down = 0;
            s_lock_unlock_swallow_ok = 0;
            unlock(now);
        }
        return;
    }
    if (mp_app_state.screen == MP_SCREEN_DELETE) {
        delete_commit();              /* 确认页：长按 OK 才真正删除 */
        return;
    }
    if (mp_app_state.screen == MP_SCREEN_READ_STATS) {
        reset_read_stats(now);        /* 统计页：长按 ○ 重置阅读统计，不触发锁屏 */
        return;
    }
    if (mp_app_state.screen == MP_SCREEN_TIME_SET ||
        mp_app_state.screen == MP_SCREEN_TIME_DONE ||
        mp_app_state.screen == MP_SCREEN_JUMP ||
        mp_app_state.screen == MP_SCREEN_BACKLIGHT ||
        mp_app_state.screen == MP_SCREEN_LOW_BATT) {
        return;                       /* 向导弹层/关机屏不把长按当锁屏 */
    }
    lock_enter();                     /* 普通屏 OK 长按 = 锁屏（§2.4） */
}

static void on_click(uint8_t key, uint32_t now)
{
    switch (mp_app_state.screen) {
    case MP_SCREEN_CLOCK:
        if (key == MP_KEY_LEFT) {
            open_settings();
        } else if (key == MP_KEY_RIGHT) {
            open_select();
        } else if (key == MP_KEY_MENU) {
            manual_full();
        }
        break;

    case MP_SCREEN_SELECT:
        if (key == MP_KEY_LEFT) {
            cursor_step(&mp_app_state.sel, s_done_n, -1);
            page_commit();
        } else if (key == MP_KEY_RIGHT) {
            cursor_step(&mp_app_state.sel, s_done_n, 1);
            page_commit();
        } else if (key == MP_KEY_CANCEL) {
            open_clock(0);
        } else if (key == MP_KEY_MENU) {
            manual_full();
        }
        break;

    case MP_SCREEN_READ:
        if (key == MP_KEY_LEFT) {
            read_prev();
        } else if (key == MP_KEY_RIGHT) {
            read_next();
        } else if (key == MP_KEY_MENU) {
            open_book_info();          /* 胶囊菜单短按打开书籍信息 */
        } else if (key == MP_KEY_CANCEL) {
            read_exit(MP_SCREEN_SELECT);
        }
        break;

    case MP_SCREEN_SETTINGS:
        if (key == MP_KEY_LEFT) {
            settings_step(-1);
            page_commit();
        } else if (key == MP_KEY_RIGHT) {
            settings_step(1);
            page_commit();
        } else if (key == MP_KEY_CANCEL) {
            open_clock(0);
        } else if (key == MP_KEY_MENU) {
            manual_full();
        }
        break;

    case MP_SCREEN_ABOUT:
        if (key == MP_KEY_CANCEL) {
            go_screen(MP_SCREEN_SETTINGS, 0);
        } else if (key == MP_KEY_MENU) {
            manual_full();
        }
        break;

    case MP_SCREEN_BOOK_INFO:
        if (key == MP_KEY_LEFT) {
            info_step(-1);
        } else if (key == MP_KEY_RIGHT) {
            info_step(1);
        } else if (key == MP_KEY_CANCEL) {
            go_screen(MP_SCREEN_READ, 0);
        } else if (key == MP_KEY_MENU) {
            manual_full();
        }
        break;

    case MP_SCREEN_TOC:
        if (key == MP_KEY_LEFT) {
            toc_step(-1);
        } else if (key == MP_KEY_RIGHT) {
            toc_step(1);
        } else if (key == MP_KEY_CANCEL) {
            go_screen(MP_SCREEN_BOOK_INFO, 0);
        } else if (key == MP_KEY_MENU) {
            manual_full();
        }
        break;

    case MP_SCREEN_TOC_EMPTY:
        if (key == MP_KEY_CANCEL) {
            go_screen(MP_SCREEN_BOOK_INFO, 0);
        } else if (key == MP_KEY_MENU) {
            manual_full();
        }
        break;

    case MP_SCREEN_JUMP:
        if (key == MP_KEY_LEFT) {
            mp_app_state.jump_pct =
                (uint8_t)(mp_app_state.jump_pct >= 1 ? mp_app_state.jump_pct - 1 : 0);
            page_commit();
        } else if (key == MP_KEY_RIGHT) {
            mp_app_state.jump_pct =
                (uint8_t)(mp_app_state.jump_pct <= 99 ? mp_app_state.jump_pct + 1 : 100);
            page_commit();
        } else if (key == MP_KEY_CANCEL) {
            go_screen(MP_SCREEN_BOOK_INFO, 0);
        }
        break;

    case MP_SCREEN_TIME_SET:
        if (key == MP_KEY_LEFT) {
            time_value_step(-1);
        } else if (key == MP_KEY_RIGHT) {
            time_value_step(1);
        } else if (key == MP_KEY_CANCEL) {
            go_screen(MP_SCREEN_SETTINGS, 0);
        }
        break;

    case MP_SCREEN_BACKLIGHT:
        if (key == MP_KEY_LEFT) {
            bl_step(-1);
        } else if (key == MP_KEY_RIGHT) {
            bl_step(1);
        } else if (key == MP_KEY_CANCEL) {
            bl_page_cancel();
        } else if (key == MP_KEY_MENU) {
            manual_full();
        }
        break;

    case MP_SCREEN_READ_STATS:
        if (key == MP_KEY_CANCEL) {
            go_screen(MP_SCREEN_SETTINGS, 0);
        } else if (key == MP_KEY_MENU) {
            manual_full();
        }
        break;

    case MP_SCREEN_DELETE:
        if (key == MP_KEY_CANCEL) {
            go_screen(MP_SCREEN_BOOK_INFO, 0);
        }
        break;

    case MP_SCREEN_TIME_DONE:
    case MP_SCREEN_LOW_BATT:
        break;

    case MP_SCREEN_EMPTY:
        if (key == MP_KEY_CANCEL) {
            open_clock(0);
        } else if (key == MP_KEY_MENU) {
            rescan_books();
    mp_custom_rescan_media();
            if (s_done_n > 0) {
                open_select();
            } else {
                page_commit();
            }
        }
        break;

    case MP_SCREEN_ERROR:
        if (key == MP_KEY_CANCEL) {
            open_clock(0);
        } else if (key == MP_KEY_MENU) {
            retry_action();
        }
        break;

    case MP_SCREEN_RESTORE:
        if (key == MP_KEY_CANCEL) {
            restore_cancel();
        }
        break;

    case MP_SCREEN_NO_LOCK_IMG:
        if (key == MP_KEY_CANCEL) {
            go_screen(MP_SCREEN_SETTINGS, 0);
        } else if (key == MP_KEY_MENU) {
            manual_full();
        }
        break;

    case MP_SCREEN_LOCK:
        lock_show_prompt(now);
        break;

    default:
        break;
    }
}

static void on_long(uint8_t key, uint32_t now)
{
    switch (mp_app_state.screen) {
    case MP_SCREEN_CLOCK:
        if (key == MP_KEY_LEFT) {
            open_settings();
        } else if (key == MP_KEY_RIGHT) {
            open_select();
        } else if (key == MP_KEY_CANCEL) {
            manual_full();
        } else if (key == MP_KEY_MENU) {
            bl_popup_open();
        }
        break;

    case MP_SCREEN_SELECT:
        if (key == MP_KEY_CANCEL) {
            open_clock(0);
        } else if (key == MP_KEY_MENU) {
            bl_popup_open();
        }
        break;

    case MP_SCREEN_READ:
        if (key == MP_KEY_CANCEL) {
            tts_toggle();                 /* 长按 ×：开始/停止朗读 */
        } else if (key == MP_KEY_MENU) {
            bl_popup_open();
        }
        break;

    case MP_SCREEN_SETTINGS:
        if (key == MP_KEY_CANCEL) {
            open_clock(0);
        } else if (key == MP_KEY_MENU) {
            bl_popup_open();
        }
        break;

    case MP_SCREEN_ABOUT:
        if (key == MP_KEY_CANCEL) {
            open_clock(0);
        } else if (key == MP_KEY_MENU) {
            bl_popup_open();
        }
        break;

    case MP_SCREEN_BOOK_INFO:
        if (key == MP_KEY_CANCEL) {
            go_screen(MP_SCREEN_READ, 0);
        } else if (key == MP_KEY_MENU) {
            bl_popup_open();
        }
        break;

    case MP_SCREEN_TOC:
        if (key == MP_KEY_LEFT || key == MP_KEY_RIGHT) {
            int step = (mp_app_state.toc_count > 40u) ? 10 : 4;
            toc_step(key == MP_KEY_LEFT ? -step : step);
        } else if (key == MP_KEY_CANCEL) {
            go_screen(MP_SCREEN_READ, 0);
        } else if (key == MP_KEY_MENU) {
            bl_popup_open();
        }
        break;

    case MP_SCREEN_TOC_EMPTY:
        if (key == MP_KEY_CANCEL) {
            go_screen(MP_SCREEN_READ, 0);
        } else if (key == MP_KEY_MENU) {
            bl_popup_open();
        }
        break;

    case MP_SCREEN_JUMP:
        if (key == MP_KEY_CANCEL) {
            go_screen(MP_SCREEN_BOOK_INFO, 0);
        }
        break;

    case MP_SCREEN_TIME_SET:
        if (key == MP_KEY_CANCEL) {
            go_screen(MP_SCREEN_SETTINGS, 0);
        }
        break;

    case MP_SCREEN_BACKLIGHT:
        if (key == MP_KEY_CANCEL) {
            bl_page_cancel();
        }
        break;

    case MP_SCREEN_READ_STATS:
        if (key == MP_KEY_CANCEL) {
            go_screen(MP_SCREEN_SETTINGS, 0);
        } else if (key == MP_KEY_MENU) {
            bl_popup_open();
        }
        break;

    case MP_SCREEN_DELETE:
        if (key == MP_KEY_CANCEL) {
            go_screen(MP_SCREEN_BOOK_INFO, 0);
        }
        break;

    case MP_SCREEN_TIME_DONE:
    case MP_SCREEN_LOW_BATT:
        break;

    case MP_SCREEN_EMPTY:
        if (key == MP_KEY_CANCEL) {
            open_clock(0);
        } else if (key == MP_KEY_MENU) {
            bl_popup_open();
        }
        break;

    case MP_SCREEN_ERROR:
        if (key == MP_KEY_CANCEL) {
            if (s_open_fail_valid) {
                /* 长按 ×：删掉这条“目录还在但文件已丢”的失效书目 */
                uint16_t slot = s_open_fail_slot;
                s_open_fail_valid = false;
                if (mp_store_delete(slot) == 0) {
                    rescan_books();
                    mp_custom_rescan_media();
                    if (s_done_n == 0) {
                        mp_app_state.sel = 0;
                        go_screen(MP_SCREEN_EMPTY, 0);
                    } else {
                        if (mp_app_state.sel >= s_done_n) {
                            mp_app_state.sel = 0;
                        }
                        go_screen(MP_SCREEN_SELECT, 0);
                    }
                    return;
                }
                /* 删除失败：回到错误页，仍保留长按删除入口 */
                show_error_storage();
                s_open_fail_slot = slot;
                s_open_fail_valid = true;
                scene_commit(1);
            } else {
                open_clock(0);
            }
        } else if (key == MP_KEY_MENU) {
            bl_popup_open();
        }
        break;

    case MP_SCREEN_RESTORE:
        break;

    case MP_SCREEN_NO_LOCK_IMG:
        if (key == MP_KEY_CANCEL) {
            go_screen(MP_SCREEN_SETTINGS, 0);
        } else if (key == MP_KEY_MENU) {
            bl_popup_open();
        }
        break;

    case MP_SCREEN_LOCK:
        if (key == MP_KEY_CANCEL && (s_tts_read || mp_tts_is_speaking())) {
            tts_stop_all();               /* 锁屏下长按 × 也能停掉后台朗读 */
        } else {
            lock_show_prompt(now);
        }
        break;

    default:
        break;
    }
}

/* ================================================================== *
 * 定制五键交互分发（1:1 对齐模拟器拍板规范）：
 *   - 锁屏态：短按右键=看时间(5秒自动回壁纸)，看时间时短按左键=换5款表盘，长按右键=解锁
 *   - 任意常规页：长按右键(▶)=立即锁屏
 *   - 四卡片桌面：左/右选卡片，圆键进入，胶囊键快进音乐/上次看书
 *   - 背单词：胶囊键=发音(长按切中/英)，左/右=翻例句(长按左键退出)，圆/叉=认识/不认识看解释(长按改判)
 *   - 看小说：圆键=下一页，叉键=上一页，左/右键=调字号(10/12/14px)，胶囊键=退出(长按目录/跳转)
 *   - 听音乐：左/右=调音量，圆键=播/停(长按切循环)，叉键=下一首(长按上一首)，胶囊键=回曲库
 * ================================================================== */
static bool custom_key_dispatch(uint8_t key, uint8_t ev, uint32_t now)
{
    if (ev != KEY_EV_CLICK && ev != KEY_EV_LONG) {
        return false;
    }
    bool is_long = (ev == KEY_EV_LONG);

    /* 0. 隐藏时钟（○+× 长按进入）：锁死为纯表盘，所有单键/长按都吞掉，
     *    唯一退出路径是持续按住 ○+× 满 5 秒（由 clock_hidden_combo_tick 触发）。 */
    if (s_clock_hidden) {
        return true;
    }

    /* 1. 锁屏态专属交互 */
    if (mp_app_state.screen == MP_SCREEN_LOCK) {
        if (key == MP_KEY_RIGHT) {
            if (is_long) {
                unlock(now);
            } else {
                mp_custom.lock_show_time = mp_custom.lock_show_time ? 0u : 1u;
                mp_custom.lock_time_until_ms = mp_custom.lock_show_time ? (now + 5000u) : 0u;
                wall_time_refresh_now();
                page_commit();
            }
            return true;
        }
        return true; /* 锁屏下忽略其它误触键（时间页也不提供表盘切换） */
    }

    /* 2. 任意常规页面：长按右键 (▶) -> 立即锁屏展示壁纸 */
    if (key == MP_KEY_RIGHT && is_long &&
        mp_app_state.screen != MP_SCREEN_RESTORE &&
        mp_app_state.screen != MP_SCREEN_LOW_BATT) {
        lock_enter();
        return true;
    }

    switch (mp_app_state.screen) {
    case MP_SCREEN_HOME:
        if (key == MP_KEY_LEFT) {
            mp_custom.home_sel = (uint8_t)((mp_custom.home_sel + 3u) % 4u);
            page_commit();
        } else if (key == MP_KEY_RIGHT) {
            mp_custom.home_sel = (uint8_t)((mp_custom.home_sel + 1u) % 4u);
            page_commit();
        } else if (key == MP_KEY_OK) {
            if (mp_custom.home_sel == 0u) {
                go_screen(MP_SCREEN_TOOLBOX, 0);
            } else if (mp_custom.home_sel == 1u) {
                rescan_books();
    mp_custom_rescan_media();
                go_screen(s_done_n ? MP_SCREEN_SELECT : MP_SCREEN_EMPTY, 0);
            } else if (mp_custom.home_sel == 2u) {
                mp_custom_music_resume_restore();
                go_screen(MP_SCREEN_MUSIC_LIST, 0);
            } else {
                go_screen(MP_SCREEN_SETTINGS, 0);
            }
        } else if (key == MP_KEY_MENU) {
            if (mp_custom.music_playing) {
                go_screen(MP_SCREEN_MUSIC_PLAY, 0);
            } else if (s_done_n > 0) {
                open_book_from_ui(s_done[0]);
            }
        }
        return true;

    case MP_SCREEN_TOOLBOX: {
        const int tb_total = 24;
        static const uint8_t tb_map[] = {
            0, 1, 2, 3, 4, 5, 8, 9, 10, 22, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21
        };
        if (key == MP_KEY_LEFT) {
            mp_custom.toolbox_sel = (uint8_t)((mp_custom.toolbox_sel + tb_total - 1) % tb_total);
            page_commit();
        } else if (key == MP_KEY_RIGHT) {
            mp_custom.toolbox_sel = (uint8_t)((mp_custom.toolbox_sel + 1) % tb_total);
            page_commit();
        } else if (key == MP_KEY_OK) {
            uint8_t s = mp_custom.toolbox_sel % tb_total;
            if (s == 0u) {
                go_screen(MP_SCREEN_VOCAB_BOOKS, 0);
            } else if (s == 1u) {
                mp_custom_pomo_enter();
                go_screen(MP_SCREEN_POMODORO, 0);
            } else if (s == 2u) {
                mp_custom_calc_enter();
                go_screen(MP_SCREEN_CALCULATOR, 0);
            } else {
                uint8_t app = (uint8_t)(s - 3u);
                if (app < sizeof(tb_map) / sizeof(tb_map[0])) {
                    app = tb_map[app];
                }
                mp_extra_enter(app);
                go_screen(MP_SCREEN_EXTRA, 0);
            }
        } else if (key == MP_KEY_CANCEL) {
            go_screen(MP_SCREEN_HOME, 0);
        }
        return true;
    }

    case MP_SCREEN_VOCAB_BOOKS: {
        uint8_t tot = (uint8_t)(mp_custom_vocab_book_count() + 1u);
        if (key == MP_KEY_LEFT) {
            mp_custom.vocab_book_sel = (uint8_t)((mp_custom.vocab_book_sel + tot - 1u) % tot);
            page_commit();
        } else if (key == MP_KEY_RIGHT) {
            mp_custom.vocab_book_sel = (uint8_t)((mp_custom.vocab_book_sel + 1u) % tot);
            page_commit();
        } else if (key == MP_KEY_MENU) {
            mp_settings.vocab_mode = (mp_settings.vocab_mode == MP_VOCAB_MODE_CN2EN)
                                         ? MP_VOCAB_MODE_EN2CN
                                         : MP_VOCAB_MODE_CN2EN;
            (void)mp_settings_save();
            page_commit();
        } else if (key == MP_KEY_OK) {
            if (mp_custom_vocab_start(mp_custom.vocab_book_sel)) {
                go_screen(MP_SCREEN_VOCAB_STUDY, 0);
            }
        } else if (key == MP_KEY_CANCEL) {
            if (is_long) {
                if (mp_custom_vocab_delete_idx(mp_custom.vocab_book_sel)) {
                    page_commit();
                }
            } else {
                go_screen(MP_SCREEN_TOOLBOX, 0);
            }
        }
        return true;
    }

    case MP_SCREEN_VOCAB_STUDY:
        if (key == MP_KEY_LEFT) {
            if (is_long) {
                go_screen(MP_SCREEN_VOCAB_BOOKS, 0);
            } else {
                mp_custom.vocab_sub_page = (uint8_t)((mp_custom.vocab_sub_page + 2u) % 3u);
                page_commit();
            }
        } else if (key == MP_KEY_RIGHT) {
            mp_custom.vocab_sub_page = (uint8_t)((mp_custom.vocab_sub_page + 1u) % 3u);
            page_commit();
        } else if (key == MP_KEY_MENU) {
            if (is_long) {
                mp_settings.vocab_mode = (mp_settings.vocab_mode == MP_VOCAB_MODE_CN2EN)
                                             ? MP_VOCAB_MODE_EN2CN
                                             : MP_VOCAB_MODE_CN2EN;
                (void)mp_settings_save();
                mp_custom.vocab_sub_page = 0;
                page_commit();
            } else {
                /* 短按胶囊键：通过 ES8311 + I2S + PA(GPIO37) 真机发音 */
                ESP_LOGI(TAG, "vocab pronounce trigger");
                mp_audio_set_volume(mp_custom.music_volume);
                mp_audio_play_word(mp_custom_vocab_current_word());
            }
        } else if (key == MP_KEY_OK) {
            if (is_long) {
                mp_custom.vocab_answered = 1;
                mp_custom.vocab_choice = 1;
                mp_custom.vocab_edited = 1;
                mp_custom.vocab_sub_page = 0;
                page_commit();
            } else if (!mp_custom.vocab_answered) {
                mp_custom.vocab_answered = 1;
                mp_custom.vocab_choice = 1;
                mp_custom.vocab_edited = 0;
                mp_custom.vocab_sub_page = 0;
                page_commit();
            } else {
                mp_custom_vocab_commit_next();
                if (mp_custom.vocab_queue_pos >= mp_custom.vocab_queue_len) {
                    go_screen(MP_SCREEN_VOCAB_SUMMARY, 0);
                } else {
                    page_commit();
                }
            }
        } else if (key == MP_KEY_CANCEL) {
            if (is_long) {
                mp_custom.vocab_answered = 1;
                mp_custom.vocab_choice = 2;
                mp_custom.vocab_edited = 2;
                mp_custom.vocab_sub_page = 0;
                page_commit();
            } else if (!mp_custom.vocab_answered) {
                mp_custom.vocab_answered = 1;
                mp_custom.vocab_choice = 2;
                mp_custom.vocab_edited = 0;
                mp_custom.vocab_sub_page = 0;
                page_commit();
            } else {
                mp_custom_vocab_commit_next();
                if (mp_custom.vocab_queue_pos >= mp_custom.vocab_queue_len) {
                    go_screen(MP_SCREEN_VOCAB_SUMMARY, 0);
                } else {
                    page_commit();
                }
            }
        }
        return true;

    case MP_SCREEN_VOCAB_SUMMARY:
        if (key == MP_KEY_OK) {
            if (mp_custom_vocab_start(mp_custom.vocab_book_sel)) {
                go_screen(MP_SCREEN_VOCAB_STUDY, 0);
            } else {
                go_screen(MP_SCREEN_VOCAB_BOOKS, 0);
            }
        } else if (key == MP_KEY_CANCEL || key == MP_KEY_MENU) {
            go_screen(MP_SCREEN_VOCAB_BOOKS, 0);
        }
        return true;

    case MP_SCREEN_MUSIC_LIST: {
        uint8_t n = mp_custom_music_count();
        if (key == MP_KEY_LEFT) {
            if (n > 0u) {
                mp_custom.music_sel = (uint8_t)((mp_custom.music_sel + n - 1u) % n);
                page_commit();
            }
        } else if (key == MP_KEY_RIGHT) {
            if (n > 0u) {
                mp_custom.music_sel = (uint8_t)((mp_custom.music_sel + 1u) % n);
                page_commit();
            }
        } else if (key == MP_KEY_OK) {
            if (n > 0u) {
                mp_custom.music_idx = mp_custom.music_sel;
                mp_custom.music_playing = 1;
                mp_audio_set_volume(mp_custom.music_volume);
                mp_custom_music_play_idx(mp_custom.music_idx);
                go_screen(MP_SCREEN_MUSIC_PLAY, 0);
            }
        } else if (key == MP_KEY_CANCEL) {
            if (is_long) {
                if (mp_custom_music_delete_idx(mp_custom.music_sel)) {
                    page_commit();
                }
            } else {
                go_screen(MP_SCREEN_HOME, 0);
            }
        } else if (key == MP_KEY_MENU) {
            go_screen(MP_SCREEN_HOME, 0);
        }
        return true;
    }

    case MP_SCREEN_MUSIC_PLAY: {
        uint8_t n = mp_custom_music_count();
        if (key == MP_KEY_LEFT) {
            if (mp_custom.music_volume >= 10u) mp_custom.music_volume -= 10u;
            mp_audio_set_volume(mp_custom.music_volume);
            page_commit();
        } else if (key == MP_KEY_RIGHT) {
            if (mp_custom.music_volume <= 90u) mp_custom.music_volume += 10u;
            mp_audio_set_volume(mp_custom.music_volume);
            page_commit();
        } else if (key == MP_KEY_OK) {
            if (is_long) {
                mp_custom.music_mode = (uint8_t)((mp_custom.music_mode + 1u) % 3u);
            } else {
                mp_custom.music_playing = mp_custom.music_playing ? 0u : 1u;
                if (mp_custom.music_playing) {
                    mp_audio_set_volume(mp_custom.music_volume);
                    mp_custom_music_play_idx(mp_custom.music_idx);
                } else {
                    mp_custom_music_resume_save();
                    mp_audio_stop();
                }
            }
            page_commit();
        } else if (key == MP_KEY_CANCEL) {
            if (n > 0u) {
                if (mp_custom.music_playing) mp_custom_music_resume_save();
                mp_custom.music_idx = (uint8_t)((mp_custom.music_idx + (is_long ? (n - 1u) : 1u)) % n);
                mp_custom.music_sel = mp_custom.music_idx;
                if (mp_custom.music_playing) {
                    mp_audio_set_volume(mp_custom.music_volume);
                    mp_custom_music_play_idx(mp_custom.music_idx);
                }
                page_commit();
            }
        } else if (key == MP_KEY_MENU) {
            if (mp_custom.music_playing) mp_custom_music_resume_save();
            go_screen(MP_SCREEN_MUSIC_LIST, 0);
        }
        return true;
    }

    case MP_SCREEN_WP_SETTING:
        if (key == MP_KEY_LEFT) {
            mp_custom.wp_preview_slot = (uint8_t)((mp_custom.wp_preview_slot + 2u) % MP_WP_SLOT_COUNT);
            load_lock_image_slot(mp_custom.wp_preview_slot);
            page_commit();
        } else if (key == MP_KEY_RIGHT) {
            mp_custom.wp_preview_slot = (uint8_t)((mp_custom.wp_preview_slot + 1u) % MP_WP_SLOT_COUNT);
            load_lock_image_slot(mp_custom.wp_preview_slot);
            page_commit();
        } else if (key == MP_KEY_OK) {
            mp_settings.active_wp_slot = mp_custom.wp_preview_slot;
            mp_settings.lock_display = MP_LOCK_DISP_IMAGE;
            (void)mp_settings_save();
            page_commit();
        } else if (key == MP_KEY_CANCEL || key == MP_KEY_MENU) {
            load_lock_image();
            go_screen(MP_SCREEN_SETTINGS, 0);
        }
        return true;

    case MP_SCREEN_CLOCK_SETTING:
        if (key == MP_KEY_LEFT) {
            mp_custom.clock_preview_style =
                (uint8_t)((mp_custom.clock_preview_style + MP_CLOCK_STYLE_COUNT - 1u) % MP_CLOCK_STYLE_COUNT);
            page_commit();
        } else if (key == MP_KEY_RIGHT) {
            mp_custom.clock_preview_style =
                (uint8_t)((mp_custom.clock_preview_style + 1u) % MP_CLOCK_STYLE_COUNT);
            page_commit();
        } else if (key == MP_KEY_OK) {
            mp_settings.clock_style = mp_custom.clock_preview_style;
            (void)mp_settings_save();
            page_commit();
        } else if (key == MP_KEY_CANCEL || key == MP_KEY_MENU) {
            go_screen(MP_SCREEN_SETTINGS, 0);
        }
        return true;

    case MP_SCREEN_POMODORO:
        if (key == MP_KEY_CANCEL && is_long) {
            mp_custom.pomo_running = 0;
            go_screen(MP_SCREEN_TOOLBOX, 0);
        } else {
            mp_custom_pomo_key(key, is_long);
            page_commit();
        }
        return true;

    case MP_SCREEN_CALCULATOR:
        if (key == MP_KEY_CANCEL && is_long) {
            go_screen(MP_SCREEN_TOOLBOX, 0);
        } else {
            mp_custom_calc_key(key, is_long);
            page_commit();
        }
        return true;

    case MP_SCREEN_EXTRA:
        if (key == MP_KEY_CANCEL && is_long) {
            go_screen(MP_SCREEN_TOOLBOX, 0);
        } else {
            mp_extra_key(key, is_long);
            page_commit();
        }
        return true;

    case MP_SCREEN_READ: {
        bool reading = s_tts_read || mp_tts_is_speaking();
        if (key == MP_KEY_OK) {
            if (is_long) {
                open_book_info();
            } else if (reading) {
                /* 朗读中短按 ○（原“下一页”）：只退出朗读，不翻页 */
                tts_stop_all();
                tts_toast("已退出朗读");
            } else {
                read_next();
            }
        } else if (key == MP_KEY_CANCEL) {
            if (is_long) {
                tts_toggle();          /* 长按 ×：开始/停止连续朗读 */
            } else if (reading) {
                /* 朗读中短按 ×（原“上一页”）：只退出朗读，不翻页 */
                tts_stop_all();
                tts_toast("已退出朗读");
            } else {
                read_prev();
            }
        } else if (key == MP_KEY_LEFT) {
            if (is_long) {
                tts_speed_cycle();     /* 长按 ◀：语速 1~5 循环切换 */
            } else if (reading) {
                tts_volume_step(-1);   /* 朗读中短按 ◀：音量 -10 */
            } else {
                read_prev();           /* 非朗读：短按 ◀ 上一页 */
            }
        } else if (key == MP_KEY_RIGHT) {
            if (reading) {
                if (!is_long) tts_volume_step(1);  /* 朗读中短按 ▶：音量 +10 */
            } else if (!is_long) {
                read_next();           /* 非朗读：短按 ▶ 下一页 */
            }
        } else if (key == MP_KEY_MENU) {
            if (is_long) open_book_info();
            else read_exit(MP_SCREEN_SELECT);
        }
        return true;
    }

    default:
        return false;
    }
}

static void mp_app_key_dispatch(uint8_t key, uint8_t ev, uint32_t now)
{
    /* 隐藏时钟界面的 ○+× 组合长按：
     *   - 两键同时按住时吞掉 ○/× 的单键 LONG，避免先触发锁屏/进卡片/回设置等动作；
     *   - 组合按住期间及松手后 400 ms 内吞掉 ○/× 的 CLICK，避免误触发单击功能。
     * 进入/退出统一由 clock_hidden_combo_tick() 按按住时长触发。 */
    if (key == MP_KEY_OK || key == MP_KEY_CANCEL) {
        if (ev == KEY_EV_LONG && input_key_held(KEY_OK) && input_key_held(KEY_MENU) &&
            (s_clock_hidden || clock_hidden_entry_allowed())) {
            return;
        }
        if (ev == KEY_EV_CLICK && (int32_t)(now - s_combo_swallow_until_ms) < 0) {
            return;
        }
    }
    if (custom_key_dispatch(key, ev, now)) {
        return;
    }
    /* 到期的 OK 单击先补发，保证"两次 CLICK 间隔 >350 ms"= 两次单击。 */
    poll_pending_ok(now);

    if (ev == KEY_EV_DOWN) {
        if (key == MP_KEY_OK) {
            /* 新一次按住周期开始：清除上一次 1 秒解锁后遗留的 OK 事件吞噬标志。 */
            s_lock_unlock_swallow_ok = 0;
            /* armed 之后必须见到新的 OK DOWN 才认 LONG（§8.3）；
             * 不清 pending_ok——§2.3 的冻结算法只在 CLICK 上判双击。 */
            if (mp_app_state.restore_armed) {
                mp_app_state.restore_key_ok = 1;
            }
            if (mp_app_state.screen == MP_SCREEN_LOCK) {
                s_lock_ok_down = 1;
                s_lock_ok_down_ms = now;
            }
        } else {
            /* 别的键按下就把待发的 OK 单击与锁屏长按计数作废（§2.1）。 */
            mp_app_state.pending_ok = 0;
            s_lock_ok_down = 0;
        }
        if (mp_app_state.screen == MP_SCREEN_RESTORE && key != MP_KEY_OK) {
            mp_app_state.restore_key_ok = 0;
        }
        return;
    }

    if (key == MP_KEY_OK) {
        if (ev == KEY_EV_LONG) {
            if (s_lock_unlock_swallow_ok) {
                /* 吞掉 1 秒解锁后同一按住周期内紧随到达的 LONG，防止刚刚解锁就被立即重锁。 */
                s_lock_unlock_swallow_ok = 0;
                return;
            }
            on_ok_long(now);
        } else if (ev == KEY_EV_CLICK) {
            s_lock_ok_down = 0;
            if (s_lock_unlock_swallow_ok) {
                /* 吞掉解锁后极速松手可能残留的 CLICK，避免误翻页或误触发主页点击。 */
                s_lock_unlock_swallow_ok = 0;
                return;
            }
            if (mp_app_state.screen == MP_SCREEN_RESTORE) {
                return;               /* 确认页 OK 短按无动作 */
            }
            on_ok_click(now);
        }
        return;
    }

    /* 非 OK 键：CLICK / LONG 都立刻取消待发的 OK 单击（§2.3）。 */
    mp_app_state.pending_ok = 0;
    s_lock_ok_down = 0;
    if (ev == KEY_EV_CLICK) {
        on_click(key, now);
    } else if (ev == KEY_EV_LONG) {
        on_long(key, now);
    }
}

void mp_app_key(uint8_t key, uint8_t ev, uint32_t now_ms_in)
{
    uint32_t now = now_ms_in;

    if (!s_booted) {
        return;
    }
    mp_app_state.last_input_ms = now;

    if (ev == KEY_EV_REPEAT) {
        return;                       /* 一律忽略（§2.1） */
    }

    if (mp_app_state.debug_mode) {
        /* DEBUG 期间只留一个按键出口：取消键长按退出。 */
        if (key == MP_KEY_CANCEL && ev == KEY_EV_LONG) {
            debug_exit();
        }
        return;
    }
    if (s_up_kind == UP_OTA) {
        /* 蓝牙固件更新期间屏蔽物理按键，避免误锁屏或中断刷写流程（设备端不切屏）。 */
        return;
    }

    if (s_clock_hidden) {
        /* 隐藏时钟界面：纯表盘，无任何切换/退出提示，所有按键吞掉；
         * 唯一退出路径是持续按住 ○+× 满 5 秒（由 clock_hidden_combo_tick 触发）。 */
        mp_app_state.pending_ok = 0;
        return;
    }

    if (mp_app_state.bl_popup) {
        if (!mp_app_state.has_backlight) {
            mp_app_state.bl_popup = 0;
        } else {
            /* 快捷背光浮窗拦截按键：左右实时调档，○ 确认关闭，×/▭ 取消恢复。 */
            mp_app_state.pending_ok = 0;
            if (ev == KEY_EV_DOWN) {
                return;
            }
            if (key == MP_KEY_LEFT && ev == KEY_EV_CLICK) {
                bl_step(-1);
            } else if (key == MP_KEY_RIGHT && ev == KEY_EV_CLICK) {
                bl_step(1);
            } else if (key == MP_KEY_OK && ev == KEY_EV_CLICK) {
                bl_popup_confirm();
            } else if (key == MP_KEY_CANCEL || key == MP_KEY_MENU) {
                bl_popup_cancel();
            }
            return;
        }
    }

    uint8_t dismiss_charge = 0;
    uint32_t prev_frames = 0;
    if (mp_app_state.charge_popup && ev != KEY_EV_DOWN) {
        /* 充电提示浮窗展示期间按键：直接收起浮窗并照常响应本次按键动作。 */
        dismiss_charge = 1;
        prev_frames = frames_now();
        mp_app_state.charge_popup = 0;
        mp_app_state.charge_popup_until_ms = 0;
    }

    mp_app_key_dispatch(key, ev, now);

    if (dismiss_charge && !mp_app_state.charge_popup &&
        !mp_app_state.bl_popup && !s_dirty && frames_now() == prev_frames) {
        page_commit();
    }
}

/* ------------------------------------------------------------------ *
 * BLE 上传会话
 * ------------------------------------------------------------------ */

static void upload_end_session(void)
{
    s_up_kind = UP_NONE;
    s_up_slot = MP_SLOT_INVALID;
    s_up_written = 0;
    s_up_total = 0;
    s_up_notified = 0;
    s_up_chars = 0;
    s_up_gbk_lead = 0;
    mp_app_state.uploading = 0;
    mp_ble_set_upload_active(0);
    upload_pm_release();
}

static void upload_abort(void)
{
    uint8_t kind = s_up_kind;
    if (kind == UP_BOOK && s_up_slot < MP_MAX_SLOTS) {
        mp_store_abort(s_up_slot);
    } else if (kind == UP_OTA) {
        mp_ota_abort();
    } else if (kind == UP_MEDIA) {
        mp_custom_up_abort();
    }
    /* font / lock 没有 abort API：下次 begin 会重建文件。 */
    ESP_LOGW(TAG, "upload aborted (kind=%u) at %u/%u", (unsigned)kind,
             (unsigned)s_up_written, (unsigned)s_up_total);
    upload_end_session();
}

/* 解析 1 B（旧客户端 0..254）或 2 B 小端（新客户端 0..MP_MAX_SLOTS-1）槽号。 */
static uint16_t parse_slot_req(const mp_ble_req_t *req)
{
    if (!req || req->len < 1) {
        return MP_SLOT_INVALID;
    }
    if (req->len >= 2) {
        return (uint16_t)req->data[0] | ((uint16_t)req->data[1] << 8);
    }
    return (uint16_t)req->data[0];
}

static void notify_u24(uint8_t op, uint32_t v)
{
    /* 0x11 / 0x17：累计已写字节的高水位（不是本包 ack）。 */
    uint8_t p[4];
    p[0] = op;
    p[1] = (uint8_t)((v >> 16) & 0xFF);
    p[2] = (uint8_t)((v >> 8) & 0xFF);
    p[3] = (uint8_t)(v & 0xFF);
    (void)mp_ble_notify(p, sizeof(p));
}

static void reply1(uint8_t op)
{
    uint8_t p = op;
    (void)mp_ble_notify(&p, 1);
}

static void reply_st(uint8_t op, uint8_t st)
{
    uint8_t p[2] = {op, st};
    (void)mp_ble_notify(p, 2);
}

static void reply_begin(uint8_t st, uint16_t slot)
{
    /* 0x10 应答扩展为 4 B：[0x10][st][slot_lo][slot_hi]。
     * 旧客户端只读前 3 B（slot < 255 时 slot_hi=0，失败时 0xFF/0xFF），完全向下兼容。 */
    uint8_t p[4] = {
        MP_OP_BOOK_BEGIN,
        st,
        (uint8_t)(slot & 0xFFu),
        (uint8_t)((slot >> 8) & 0xFFu),
    };
    (void)mp_ble_notify(p, sizeof(p));
}

static void reply_begin_fail(uint8_t st)
{
    reply_begin(st, MP_SLOT_INVALID);
}

static void reply_get_fail(uint16_t idx)
{
    /* 0x15 的失败应答：idx < 255 或无效槽保持 3 B [0x15][idx_lo][0xFF] 兼容旧客户端；
     * idx >= 255 时追加第 4 字节 idx_hi。 */
    if (idx >= 255u && idx < MP_SLOT_INVALID) {
        uint8_t p[4] = {
            MP_OP_BOOK_GET,
            (uint8_t)(idx & 0xFFu),
            MP_ST_FAIL,
            (uint8_t)((idx >> 8) & 0xFFu),
        };
        (void)mp_ble_notify(p, sizeof(p));
    } else {
        uint8_t p[3] = {MP_OP_BOOK_GET, (uint8_t)(idx & 0xFFu), MP_ST_FAIL};
        (void)mp_ble_notify(p, sizeof(p));
    }
}

/* 锁屏下被拒绝的 op：按各自的应答形状回失败，主机不会空等超时。 */
static void reply_locked_reject(uint8_t op)
{
    switch (op) {
    case MP_OP_BOOK_BEGIN:
        reply_begin_fail(MP_ST_FAIL);
        break;
    case MP_OP_BOOK_DATA:
    case MP_OP_FONT_DATA:
        notify_u24(op, 0);               /* “无会话”语义：written=0 */
        break;
    case MP_OP_BOOK_END: {
        uint8_t p[7] = {MP_OP_BOOK_END, MP_ST_FAIL, 0xFF, 0, 0, 0, 0xFF};
        (void)mp_ble_notify(p, sizeof(p));
        break;
    }
    case MP_OP_OTA_BEGIN:
    case MP_OP_OTA_DATA:
    case MP_OP_OTA_END:
    case MP_OP_OTA_ABORT:
        reply_st(op, MP_ST_OTA_LOCKED);
        break;
    case 0x65:
    case 0x66:
    case 0x67:
        /* 上传类单独回“锁屏”，与 SD 写失败/RAM 不足区分，APP 可据此提示先解锁 */
        reply_st(op, MP_ST_LOCKED);
        break;
    default:
        reply_st(op, MP_ST_FAIL);
        break;
    }
}

/* ------------------------------------------------------------------ *
 * BLE：各 op 的实现（PORT_SPEC §7.3 / §7.4）
 * ------------------------------------------------------------------ */

static void ble_book_begin(const mp_ble_req_t *req)
{
    const uint8_t *d = req->data;
    uint8_t n = req->len;
    uint8_t title_len;
    uint8_t take;
    char title[MP_TITLE_MAX + 1];

    if (n < 7) {                      /* 1 + req->len < 8 的等价式（§7.3） */
        reply_begin_fail(MP_ST_BAD_PARAM);
        return;
    }
    title_len = d[0];
    if (title_len < 2 || (uint32_t)n < (uint32_t)title_len + 5u) {
        reply_begin_fail(MP_ST_BAD_PARAM);
        return;
    }
    uint32_t total = ((uint32_t)d[1 + title_len] << 16) |
                     ((uint32_t)d[2 + title_len] << 8) |
                     (uint32_t)d[3 + title_len];
    uint8_t enc = d[4 + title_len];
    if (total == 0) {
        reply_begin_fail(MP_ST_BAD_PARAM);
        return;
    }
    if (mp_app_state.uploading) {
        reply_begin_fail(MP_ST_BUSY);
        return;
    }
    if (!mp_app_state.storage_ok) {
        reply_begin_fail(MP_ST_FAIL);
        return;
    }

    /* 先做可用空间门控，避免空间不足时无谓扩容目录表。 */
    uint64_t total_b = 0;
    uint64_t free_b = 0;
    if (store_space(&total_b, &free_b) == 0) {
        if (free_b < (uint64_t)total + 64u * 1024u) {
            reply_begin_fail(MP_ST_NO_SPACE);
            return;
        }
    }

    int32_t slot = mp_store_find_free_slot();
    if (slot < 0) {
        reply_begin_fail(MP_ST_SLOTS_FULL);
        return;
    }

    /* 标题截到 19 B，且不切断双字节（§6.6-10）。 */
    take = title_len > MP_TITLE_MAX ? MP_TITLE_MAX : title_len;
    if (take == MP_TITLE_MAX && title_len > take) {
        uint8_t last = d[take - 1];
        if (last >= 0xA1 && last <= 0xF7) {
            take--;
        }
    }
    memcpy(title, &d[1], take);
    title[take] = '\0';

    if (mp_store_begin((uint16_t)slot, title, total,
                       enc == MP_ENC_GB2312 ? MP_ENC_GB2312 : MP_ENC_ASCII) != 0) {
        reply_begin_fail(MP_ST_FAIL);
        return;
    }

    s_up_kind = UP_BOOK;
    s_up_slot = (uint16_t)slot;
    s_up_written = 0;
    s_up_total = total;
    s_up_notified = 0;
    s_up_chars = 0;
    s_up_enc = (enc == MP_ENC_GB2312) ? MP_ENC_GB2312 : MP_ENC_ASCII;
    s_up_gbk_lead = 0;
    mp_app_state.uploading = 1;
    mp_app_state.last_pkt_ms = now_ms();
    upload_pm_acquire();
    mp_ble_set_upload_active(1);

    reply_begin(MP_ST_OK, (uint16_t)slot);
    ESP_LOGI(TAG, "book begin slot=%u len=%u", (unsigned)slot, (unsigned)total);
}

/* 上传时顺带统计字数（信息页用）。GB2312 只把 hi>=0xA1 && lo>=0xA1 当一
 * 个全角字；其余字节按单字节算。空白不算字数。 */
static void upload_count_chars(const uint8_t *d, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        uint8_t c = d[i];
        if (s_up_enc == MP_ENC_GB2312) {
            if (s_up_gbk_lead) {
                if (c >= 0xA1) {
                    s_up_chars++;
                    s_up_gbk_lead = 0;
                    continue;
                }
                s_up_chars++;          /* 落单的 lead 也算一个字符 */
                s_up_gbk_lead = 0;
            }
            if (c >= 0xA1) {
                s_up_gbk_lead = 1;
            } else if (!copy_space(c)) {
                s_up_chars++;
            }
        } else if (!copy_space(c)) {
            s_up_chars++;
        }
    }
}

static void ble_data_chunk(const mp_ble_req_t *req, uint8_t kind)
{
    uint8_t op = req->op;
    if (s_up_kind != kind) {
        notify_u24(op, 0);            /* 无会话：回 written=0（M 的既有行为） */
        return;
    }
    if ((uint32_t)s_up_written + req->len > s_up_total) {
        upload_abort();
        notify_u24(op, s_up_written);
        return;
    }

    int rc;
    if (kind == UP_BOOK) {
        rc = mp_store_write(s_up_slot, s_up_written, req->data, req->len);
    } else {
        rc = mp_store_font_write(s_up_written, req->data, req->len);
    }
    if (rc != 0) {
        upload_abort();
        notify_u24(op, s_up_written);
        return;
    }

    s_up_written += req->len;
    if (kind == UP_BOOK) {
        upload_count_chars(req->data, req->len);
    }
    mp_app_state.last_pkt_ms = now_ms();

    if ((s_up_written / MP_BLE_NOTIFY_STEP) > (s_up_notified / MP_BLE_NOTIFY_STEP)) {
        s_up_notified = s_up_written;
        notify_u24(op, s_up_written);
    }
}

static void ble_book_end(void)
{
    /* 0x12 应答：前 6 B 保持原协议，末尾追加第 7 字节 slot_hi 兼容 16-bit 槽号。 */
    uint8_t out[7] = {MP_OP_BOOK_END, MP_ST_FAIL, 0xFF, 0, 0, 0, 0xFF};

    if (s_up_kind != UP_BOOK) {
        (void)mp_ble_notify(out, sizeof(out));
        return;
    }
    out[2] = (uint8_t)(s_up_slot & 0xFFu);
    out[3] = (uint8_t)((s_up_written >> 16) & 0xFF);
    out[4] = (uint8_t)((s_up_written >> 8) & 0xFF);
    out[5] = (uint8_t)(s_up_written & 0xFF);
    out[6] = (uint8_t)((s_up_slot >> 8) & 0xFFu);

    if (s_up_written != s_up_total) {
        ESP_LOGW(TAG, "book end short: %u/%u", (unsigned)s_up_written,
                 (unsigned)s_up_total);
        mp_store_abort(s_up_slot);
        upload_end_session();
        (void)mp_ble_notify(out, sizeof(out));   /* st 仍是 0xFF */
        return;
    }

    uint16_t idx = s_up_slot;
    if (s_up_gbk_lead) {
        s_up_chars++;                 /* 文件末尾落单的 GB2312 lead */
        s_up_gbk_lead = 0;
    }
    if (mp_store_set_chars(idx, s_up_chars) != 0 ||
        mp_store_finish(idx) != 0) {
        mp_store_abort(idx);
        upload_end_session();
        (void)mp_ble_notify(out, sizeof(out));
        return;
    }
    upload_end_session();
    rescan_books();
    mp_custom_rescan_media();
    out[1] = MP_ST_OK;
    (void)mp_ble_notify(out, sizeof(out));

    if (mp_app_state.screen == MP_SCREEN_SELECT) {
        page_commit();                /* 列表里立刻出现新书 */
    } else if (mp_app_state.screen == MP_SCREEN_EMPTY) {
        open_select();                /* 新书已入库，EMPTY 不再是事实 */
    }
}

static void ble_book_delete(const mp_ble_req_t *req)
{
    uint16_t idx = parse_slot_req(req);
    if (idx >= MP_MAX_SLOTS) {
        reply_st(MP_OP_BOOK_DELETE, MP_ST_FAIL);
        return;
    }
    if (mp_app_state.uploading && idx == s_up_slot) {
        reply_st(MP_OP_BOOK_DELETE, MP_ST_BUSY);
        return;
    }
    if (!mp_app_state.storage_ok || !mp_store_is_done(idx)) {
        reply_st(MP_OP_BOOK_DELETE, MP_ST_FAIL);
        return;
    }

    if (mp_app_state.book_open && mp_app_state.book_idx == idx) {
        uint8_t in_book =
            (mp_app_state.screen == MP_SCREEN_READ ||
             mp_app_state.screen == MP_SCREEN_BOOK_INFO ||
             mp_app_state.screen == MP_SCREEN_TOC ||
             mp_app_state.screen == MP_SCREEN_TOC_EMPTY ||
             mp_app_state.screen == MP_SCREEN_JUMP ||
             mp_app_state.screen == MP_SCREEN_DELETE) ? 1 : 0;
        mp_app_flush_progress();
        close_book();
        if (in_book) {
            go_screen(MP_SCREEN_CLOCK, 1);   /* §7.4：先回 CLOCK 再删 */
        }
    }

    if (mp_store_delete(idx) != 0) {
        reply_st(MP_OP_BOOK_DELETE, MP_ST_FAIL);
        return;
    }
    (void)mp_progress_save(idx, 0);
    rescan_books();
    mp_custom_rescan_media();
    if (mp_app_state.screen == MP_SCREEN_SELECT) {
        if (s_done_n == 0) {
            mp_app_state.sel = 0;
            go_screen(MP_SCREEN_EMPTY, 0);   /* 空列表进 EMPTY（§9.5） */
        } else {
            if (mp_app_state.sel >= s_done_n) {
                mp_app_state.sel = (uint16_t)(s_done_n - 1u);
            }
            page_commit();
        }
    }
    reply_st(MP_OP_BOOK_DELETE, MP_ST_OK);
}

static void ble_book_get(const mp_ble_req_t *req)
{
    uint16_t idx = parse_slot_req(req);
    mp_book_t b;

    memset(&b, 0, sizeof(b));   /* entry_title() 只写到首个 NUL：其余字节必须先清零 */
    if (idx >= MP_MAX_SLOTS) {
        reply_get_fail(idx);
        return;
    }
    if (!mp_app_state.storage_ok || !mp_store_is_done(idx) ||
        mp_store_read(idx, &b) != 0) {
        reply_get_fail(idx);
        return;
    }

    uint8_t p1[16];
    uint8_t p2[12];
    uint8_t p3[8];
    uint8_t ext = (idx >= 255u) ? 1u : 0u;
    uint8_t idx_lo = (uint8_t)(idx & 0xFFu);
    uint8_t idx_hi = (uint8_t)((idx >> 8) & 0xFFu);
    memset(p1, 0, sizeof(p1));
    memset(p2, 0, sizeof(p2));
    memset(p3, 0, sizeof(p3));
    p1[0] = MP_OP_BOOK_GET;
    p1[1] = idx_lo;
    p1[2] = 0x00;
    memcpy(&p1[3], b.title, 12);
    p1[15] = idx_hi;
    p2[0] = MP_OP_BOOK_GET;
    p2[1] = idx_lo;
    p2[2] = 0x01;
    memcpy(&p2[3], &b.title[12], 8);
    p2[11] = idx_hi;
    p3[0] = MP_OP_BOOK_GET;
    p3[1] = idx_lo;
    p3[2] = 0x02;
    p3[3] = (uint8_t)((b.len >> 16) & 0xFF);
    p3[4] = (uint8_t)((b.len >> 8) & 0xFF);
    p3[5] = (uint8_t)(b.len & 0xFF);
    p3[6] = b.enc == MP_ENC_GB2312 ? MP_ENC_GB2312 : MP_ENC_ASCII;
    p3[7] = idx_hi;

    (void)mp_ble_notify(p1, ext ? 16u : 15u);   /* 三条背靠背，不插延时 */
    (void)mp_ble_notify(p2, ext ? 12u : 11u);
    (void)mp_ble_notify(p3, ext ? 8u : 7u);
}

static void ble_status(void)
{
    uint16_t mtu = mp_ble_mtu();
    uint16_t cnt = mp_app_state.storage_ok ? mp_store_count_done() : 0u;
    uint8_t p[5];
    p[0] = MP_OP_STATUS;
    /* 内嵌 HZK16 永远可渲染，font_ok 不依赖 SD 是否挂载（PROTOCOL 0x19）。 */
    p[1] = mp_store_font_ok() ? 1 : 0;
    /* book_cnt 饱和到 255 保持 5 B 旧格式，真实总数由 0x14 扩展字段给出。 */
    p[2] = cnt > 255u ? 255u : (uint8_t)cnt;
    p[3] = mp_store_lock_valid() ? 1 : 0;
    p[4] = mtu > 255 ? 255 : (uint8_t)mtu;
    (void)mp_ble_notify(p, sizeof(p));
}

static void ble_font_begin(const mp_ble_req_t *req)
{
    uint32_t total = 0;
    if (req->len >= 3) {
        total = ((uint32_t)req->data[0] << 16) | ((uint32_t)req->data[1] << 8) |
                (uint32_t)req->data[2];
    } else {
        reply_st(MP_OP_FONT_BEGIN, MP_ST_BAD_PARAM);
        return;
    }
    if (mp_app_state.uploading) {
        reply_st(MP_OP_FONT_BEGIN, MP_ST_BUSY);
        return;
    }
    if (!mp_app_state.storage_ok || mp_store_font_begin() != 0) {
        reply_st(MP_OP_FONT_BEGIN, MP_ST_FAIL);
        return;
    }
    s_up_kind = UP_FONT;
    s_up_slot = MP_SLOT_INVALID;
    s_up_written = 0;
    s_up_total = total;
    s_up_notified = 0;
    mp_app_state.uploading = 1;
    mp_app_state.last_pkt_ms = now_ms();
    upload_pm_acquire();
    mp_ble_set_upload_active(1);
    reply_st(MP_OP_FONT_BEGIN, MP_ST_OK);
}

static void ble_font_end(void)
{
    if (s_up_kind != UP_FONT) {
        reply_st(MP_OP_FONT_END, MP_ST_FAIL);
        return;
    }
    if (s_up_written != MP_BLE_FONT_BYTES) {
        upload_end_session();
        reply_st(MP_OP_FONT_END, MP_ST_FAIL);
        return;
    }
    uint8_t st = mp_store_font_finish() == 0 ? MP_ST_OK : MP_ST_FAIL;
    upload_end_session();
    reply_st(MP_OP_FONT_END, st);
}

static void ble_lock_begin(const mp_ble_req_t *req)
{
    uint32_t total = 0;
    if (req->len >= 3) {
        total = ((uint32_t)req->data[0] << 16) | ((uint32_t)req->data[1] << 8) |
                (uint32_t)req->data[2];
    } else {
        reply_st(MP_OP_LOCK_BEGIN, MP_ST_BAD_PARAM);
        return;
    }
    if (total != MP_BLE_LOCK_BYTES) {
        reply_st(MP_OP_LOCK_BEGIN, MP_ST_BAD_PARAM);
        return;
    }
    if (mp_app_state.uploading) {
        reply_st(MP_OP_LOCK_BEGIN, MP_ST_BUSY);
        return;
    }
    uint8_t slot = (req->len >= 4u) ? (uint8_t)(req->data[3] % MP_WP_SLOT_COUNT)
                                    : (uint8_t)(mp_settings.active_wp_slot % MP_WP_SLOT_COUNT);
    if (!mp_app_state.storage_ok || mp_store_lock_begin_slot(slot) != 0) {
        reply_st(MP_OP_LOCK_BEGIN, MP_ST_FAIL);
        return;
    }
    s_lock_up_slot = slot;
    s_up_kind = UP_LOCK;
    s_up_slot = MP_SLOT_INVALID;
    s_up_written = 0;
    s_up_total = total;
    s_up_notified = 0;
    mp_app_state.uploading = 1;
    mp_app_state.last_pkt_ms = now_ms();
    upload_pm_acquire();
    mp_ble_set_upload_active(1);
    reply_st(MP_OP_LOCK_BEGIN, MP_ST_OK);
}

static void ble_lock_data(const mp_ble_req_t *req)
{
    if (s_up_kind != UP_LOCK || req->len < 3) {
        reply_st(MP_OP_LOCK_DATA, MP_ST_FAIL);
        return;
    }
    uint32_t off = ((uint32_t)req->data[0] << 8) | (uint32_t)req->data[1];
    uint8_t dlen = (uint8_t)(req->len - 2);
    if (off + dlen > MP_BLE_LOCK_BYTES) {
        reply_st(MP_OP_LOCK_DATA, MP_ST_FAIL);
        return;
    }
    if (mp_store_lock_write(off, &req->data[2], dlen) != 0) {
        reply_st(MP_OP_LOCK_DATA, MP_ST_FAIL);
        return;
    }
    mp_app_state.last_pkt_ms = now_ms();
    reply_st(MP_OP_LOCK_DATA, MP_ST_OK);
}

static void ble_lock_end(void)
{
    if (s_up_kind != UP_LOCK) {
        reply_st(MP_OP_LOCK_END, MP_ST_FAIL);
        return;
    }
    if (mp_store_lock_finish() == 0) {
        /* 仅当写入的是当前启用槽时才刷新 RAM 缓存。 */
        if (s_lock_up_slot == mp_settings.active_wp_slot) {
            load_lock_image();
        }
        upload_end_session();
        reply_st(MP_OP_LOCK_END, MP_ST_OK);
        return;
    }
    upload_end_session();
    reply_st(MP_OP_LOCK_END, MP_ST_FAIL);
}

static void ble_lock_read(const mp_ble_req_t *req)
{
    if (req->len < 2) {
        reply_st(MP_OP_LOCK_READ, MP_ST_BUSY);   /* 空包 = legacy，不支持 */
        return;
    }
    uint32_t off = ((uint32_t)req->data[0] << 8) | (uint32_t)req->data[1];
    if (off >= MP_BLE_LOCK_BYTES) {
        uint8_t p[3] = {MP_OP_LOCK_READ, MP_ST_LOCK_END_OFF, MP_ST_LOCK_END_OFF};
        (void)mp_ble_notify(p, sizeof(p));
        return;
    }

    uint32_t dlen = MP_BLE_LOCK_BYTES - off;
    if (dlen > MP_BLE_LOCK_CHUNK) {
        dlen = MP_BLE_LOCK_CHUNK;
    }
    /* 0x33 的块长恒为 160（web 固定步进，缩小会留空洞）。MTU 不够时
     * notify 会被 mp_ble 丢掉、主机每块等 2 s；这里立刻回“不支持”，
     * 让主机马上失败（PORT_SPEC §7.7 的“MTU<166 时明示”）。 */
    uint16_t mtu = mp_ble_mtu();
    if ((uint32_t)(3 + dlen) > (uint32_t)((mtu > 3 ? mtu : 3) - 3)) {
        ESP_LOGW(TAG, "0x33 needs MTU>=166, have %u", (unsigned)mtu);
        reply_st(MP_OP_LOCK_READ, MP_ST_BUSY);
        return;
    }
    if (!s_lock_valid) {
        load_lock_image();
    }
    if (!s_lock_valid) {
        memset(s_lock_img, 0, sizeof(s_lock_img));   /* 无图也回全 0 块（M 的怪癖） */
    }
    uint8_t out[3 + MP_BLE_LOCK_CHUNK];
    out[0] = MP_OP_LOCK_READ;
    out[1] = (uint8_t)((off >> 8) & 0xFF);
    out[2] = (uint8_t)(off & 0xFF);
    memcpy(&out[3], &s_lock_img[off], dlen);
    (void)mp_ble_notify(out, (uint16_t)(3 + dlen));
}

/* ------------------------------------------------------------------ *
 * WiFi HTTP 上传（由 mp_wifi.c 通过 app 任务桥接调用）
 * ------------------------------------------------------------------ */

int mp_app_wifi_up_begin(const mp_wifi_up_desc_t *d)
{
    if (d == NULL) {
        return MP_ST_BAD_PARAM;
    }
    if (mp_app_state.screen == MP_SCREEN_LOCK) {
        return MP_ST_LOCKED;
    }
    if (mp_app_state.uploading) {
        return MP_ST_BUSY;
    }
    if (!mp_app_state.storage_ok) {
        return MP_ST_FAIL;
    }

    const uint32_t total = d->total;
    if (d->type == 0u) {
        /* 电子书：0x10 等价流程 */
        if (total == 0u) {
            return MP_ST_BAD_PARAM;
        }
        size_t title_len = strlen(d->name);
        if (title_len < 2u) {
            return MP_ST_BAD_PARAM;
        }
        uint64_t total_b = 0;
        uint64_t free_b = 0;
        if (store_space(&total_b, &free_b) == 0 &&
            free_b < (uint64_t)total + 64u * 1024u) {
            return MP_ST_NO_SPACE;
        }
        int32_t slot = mp_store_find_free_slot();
        if (slot < 0) {
            return MP_ST_SLOTS_FULL;
        }
        uint8_t take = title_len > MP_TITLE_MAX ? MP_TITLE_MAX : (uint8_t)title_len;
        if (take == MP_TITLE_MAX && title_len > take) {
            uint8_t last = (uint8_t)d->name[take - 1];
            if (last >= 0xA1 && last <= 0xF7) {
                take--;
            }
        }
        char title[MP_TITLE_MAX + 1];
        memcpy(title, d->name, take);
        title[take] = '\0';
        uint8_t enc = (d->enc == MP_ENC_GB2312) ? MP_ENC_GB2312 : MP_ENC_ASCII;
        if (mp_store_begin((uint16_t)slot, title, total, enc) != 0) {
            return MP_ST_FAIL;
        }
        s_up_kind = UP_BOOK;
        s_up_slot = (uint16_t)slot;
        s_up_enc = enc;
        s_up_gbk_lead = 0;
        s_up_chars = 0;
    } else if (d->type == 1u) {
        if (total != MP_BLE_FONT_BYTES || mp_store_font_begin() != 0) {
            return MP_ST_FAIL;
        }
        s_up_kind = UP_FONT;
        s_up_slot = MP_SLOT_INVALID;
    } else if (d->type == 2u) {
        uint8_t slot = (uint8_t)(d->dir_id % MP_WP_SLOT_COUNT);
        if (total != MP_BLE_LOCK_BYTES || mp_store_lock_begin_slot(slot) != 0) {
            return MP_ST_FAIL;
        }
        s_lock_up_slot = slot;
        s_up_kind = UP_LOCK;
        s_up_slot = MP_SLOT_INVALID;
    } else if (d->type == 3u) {
        int rc = mp_custom_up_begin(d->dir_id, total, d->name);
        if (rc != 0) {
            return rc;
        }
        s_up_kind = UP_MEDIA;
        s_up_slot = MP_SLOT_INVALID;
    } else {
        return MP_ST_BAD_PARAM;
    }

    s_up_written = 0;
    s_up_total = total;
    s_up_notified = 0;
    mp_app_state.uploading = 1;
    mp_app_state.last_pkt_ms = now_ms();
    upload_pm_acquire();
    mp_ble_set_upload_active(1);
    return MP_ST_OK;
}

int mp_app_wifi_up_write(const void *data, size_t len)
{
    if (s_up_kind == UP_NONE) {
        return MP_ST_FAIL;
    }
    if (data == NULL || len == 0) {
        return MP_ST_OK;
    }
    if (len > (size_t)(s_up_total - s_up_written)) {
        upload_abort();
        return MP_ST_BAD_PARAM;
    }
    int rc = 0;
    switch (s_up_kind) {
    case UP_BOOK:
        rc = mp_store_write(s_up_slot, s_up_written, data, len);
        break;
    case UP_FONT:
        rc = mp_store_font_write(s_up_written, data, len);
        break;
    case UP_LOCK:
        rc = mp_store_lock_write(s_up_written, data, len);
        break;
    case UP_MEDIA:
        rc = mp_custom_up_write((const uint8_t *)data, len);
        break;
    default:
        rc = -1;
        break;
    }
    if (rc != 0) {
        upload_abort();
        return MP_ST_SD_WRITE;
    }
    s_up_written += (uint32_t)len;
    if (s_up_kind == UP_BOOK) {
        upload_count_chars((const uint8_t *)data, len);
    }
    mp_app_state.last_pkt_ms = now_ms();
    return MP_ST_OK;
}

int mp_app_wifi_up_end(void)
{
    uint8_t kind = s_up_kind;
    if (kind == UP_NONE) {
        return MP_ST_FAIL;
    }
    if (s_up_written != s_up_total) {
        upload_abort();
        return MP_ST_FAIL;
    }
    if (kind == UP_BOOK) {
        uint16_t idx = s_up_slot;
        if (s_up_gbk_lead) {
            s_up_chars++;
            s_up_gbk_lead = 0;
        }
        if (mp_store_set_chars(idx, s_up_chars) != 0 ||
            mp_store_finish(idx) != 0) {
            mp_store_abort(idx);
            upload_end_session();
            return MP_ST_FAIL;
        }
        upload_end_session();
        rescan_books();
        mp_custom_rescan_media();
        if (mp_app_state.screen == MP_SCREEN_SELECT) {
            page_commit();
        } else if (mp_app_state.screen == MP_SCREEN_EMPTY) {
            open_select();
        }
        return MP_ST_OK;
    }
    if (kind == UP_FONT) {
        uint8_t st = mp_store_font_finish() == 0 ? MP_ST_OK : MP_ST_FAIL;
        upload_end_session();
        return st;
    }
    if (kind == UP_LOCK) {
        if (mp_store_lock_finish() == 0) {
            if (s_lock_up_slot == mp_settings.active_wp_slot) {
                load_lock_image();
            }
            upload_end_session();
            return MP_ST_OK;
        }
        upload_end_session();
        return MP_ST_FAIL;
    }
    if (kind == UP_MEDIA) {
        uint32_t written = 0;
        int rc = mp_custom_up_end(&written);
        upload_end_session();
        return rc == 0 ? MP_ST_OK : MP_ST_SD_WRITE;
    }
    upload_end_session();
    return MP_ST_FAIL;
}

void mp_app_wifi_up_abort(void)
{
    if (s_up_kind != UP_NONE) {
        upload_abort();
    }
}

int mp_app_wifi_status(char *out, size_t cap)
{
    if (out == NULL || cap < 64) {
        return MP_ST_FAIL;
    }
    uint16_t cnt = mp_app_state.storage_ok ? mp_store_count_done() : 0u;
    int n = snprintf(out, cap,
                     "{\"ok\":true,\"storage\":%u,\"books\":%u,\"font\":%u,"
                     "\"lock\":%u,\"uploading\":%u,\"locked\":%u}",
                     mp_app_state.storage_ok ? 1u : 0u, (unsigned)cnt,
                     mp_store_font_ok() ? 1u : 0u,
                     mp_store_lock_valid() ? 1u : 0u,
                     mp_app_state.uploading ? 1u : 0u,
                     mp_app_state.screen == MP_SCREEN_LOCK ? 1u : 0u);
    return (n > 0 && (size_t)n < cap) ? MP_ST_OK : MP_ST_FAIL;
}

int mp_app_wifi_books(char *out, size_t cap)
{
    if (out == NULL || cap < 64) {
        return MP_ST_FAIL;
    }
    uint16_t slots[32];
    uint16_t n = 0;
    if (mp_app_state.storage_ok) {
        n = mp_store_list_done(slots, 32);
    }
    size_t pos = (size_t)snprintf(out, cap, "{\"ok\":true,\"books\":[");
    for (uint16_t k = 0; k < n && pos + 96 < cap; k++) {
        mp_book_t b;
        memset(&b, 0, sizeof(b));
        if (mp_store_read(slots[k], &b) != 0) {
            continue;
        }
        if (k > 0) {
            out[pos++] = ',';
        }
        pos += (size_t)snprintf(out + pos, cap - pos,
                                "{\"i\":%u,\"len\":%u,\"enc\":%u,\"title_hex\":\"",
                                (unsigned)slots[k], (unsigned)b.len,
                                (unsigned)b.enc);
        size_t tl = strlen(b.title);
        if (tl > MP_TITLE_MAX) tl = MP_TITLE_MAX;
        for (size_t i = 0; i < tl && pos + 3 < cap; i++) {
            pos += (size_t)snprintf(out + pos, cap - pos, "%02X",
                                    (unsigned)(uint8_t)b.title[i]);
        }
        if (pos + 2 < cap) {
            out[pos++] = '"';
            out[pos++] = '}';
        }
    }
    snprintf(out + pos, cap - pos, "]}");
    return MP_ST_OK;
}

int mp_app_wifi_set_time(uint32_t unix_s, uint16_t year, uint8_t month,
                         uint8_t day, uint8_t week)
{
    apply_time(unix_s, year, month, day, week, now_ms());
    return MP_ST_OK;
}

static void ble_settings_read(void)
{
    uint8_t p[6];
    p[0] = MP_OP_SETTINGS_READ;
    p[1] = mp_settings.ble_enabled ? 1 : 0;
    p[2] = mp_settings.sleep_timeout_idx;
    p[3] = READER_VERSION_MAJOR;
    p[4] = READER_VERSION_MINOR;
    p[5] = READER_VERSION_PATCH;
    (void)mp_ble_notify(p, sizeof(p));
}

static void ble_settings_write(const mp_ble_req_t *req)
{
    if (req->len < 2) {
        reply_st(MP_OP_SETTINGS_WRITE, MP_ST_BAD_PARAM);
        return;
    }
    uint8_t ble = req->data[0] ? 1 : 0;
    uint8_t idx = req->data[1];
    if (idx >= MP_SLEEP_TIMEOUT_COUNT) {
        idx = MP_SLEEP_IDX_DEFAULT;   /* 越界夹到 2（§7.3） */
    }
    mp_settings.ble_enabled = ble;
    mp_settings.sleep_timeout_idx = idx;
    if (ble) {
        ble_touch(now_ms());
        if (mp_ble_start() != 0) {
            ESP_LOGE(TAG, "ble_settings_write: mp_ble_start failed");
            mp_settings.ble_enabled = 0;
            ble = 0;
        }
    }
    mp_ble_adv(ble);
    int rc = mp_settings_save();
    reply_st(MP_OP_SETTINGS_WRITE, rc == 0 ? MP_ST_OK : MP_ST_FAIL);
    if (mp_app_state.screen == MP_SCREEN_SETTINGS && !mp_app_state.uploading) {
        page_commit();
    }
}

static void apply_time(uint32_t unix_s, uint16_t year, uint8_t month, uint8_t day,
                       uint8_t week, uint32_t now)
{
    mp_app_state.time_base_unix = unix_s;
    mp_app_state.time_base_ms = now;
    mp_app_state.month = (month >= 1 && month <= 12) ? month : 1;
    mp_app_state.day = (day >= 1 && day <= 31) ? day : 1;
    mp_app_state.week = (week >= 1 && week <= 7) ? week : MP_TIME_DEFAULT_WEEK;
    if (year >= 2000 && year <= 2100) {
        s_year = year;
    }
    mp_app_state.hour = (uint8_t)((unix_s / 3600u) % 24u);
    mp_app_state.min = (uint8_t)((unix_s / 60u) % 60u);
    s_day_index = unix_s / 86400u;

    /* 原子写入系统 POSIX RTC 与 boot_time，杜绝运行态与进深睡重复同步产生漂移跳变。 */
    wall_time_set(unix_s);
    s_rtc.magic = MP_RTC_MAGIC;
    s_rtc.time_synced = 1;
    s_rtc.clock_calibrated = 1;
    s_rtc.no_xtal32k = s_no_xtal32k;
    clock_snapshot_save(true);

    if (mp_app_state.screen == MP_SCREEN_CLOCK) {
        page_commit();
    }
}

static void ble_set_time(const mp_ble_req_t *req)
{
    if (req->len < 9) {
        return;
    }
    const uint8_t *d = req->data;
    uint32_t unix_s = ((uint32_t)d[0] << 24) | ((uint32_t)d[1] << 16) |
                      ((uint32_t)d[2] << 8) | (uint32_t)d[3];
    uint16_t year = (uint16_t)(((uint16_t)d[4] << 8) | d[5]);
    apply_time(unix_s, year, d[6], d[7], d[8], now_ms());
}

void mp_app_net_set_time(uint32_t local_unix)
{
    if (local_unix < (uint32_t)MP_TIME_MIN_VALID_UNIX ||
        local_unix >= (uint32_t)MP_TIME_MAX_VALID_UNIX) {
        return;
    }
    uint32_t days = local_unix / 86400u;
    uint16_t y = MP_TIME_DEFAULT_YEAR;
    uint8_t m = 1, d = 1;
    civil_from_days(days, &y, &m, &d);
    uint8_t week = (uint8_t)((days + 3u) % 7u + 1u);
    apply_time(local_unix, y, m, d, week, now_ms());
}

/* ------------------------------------------------------------------ *
 * 蓝牙原地固件自更新（0x50..0x54，不动官方槽/分区表/Bootloader）
 * ------------------------------------------------------------------ */

static void notify_ota_progress(uint8_t st, uint32_t written)
{
    uint8_t p[6];
    p[0] = MP_OP_OTA_DATA;
    p[1] = st;
    p[2] = (uint8_t)((written >> 24) & 0xFFu);
    p[3] = (uint8_t)((written >> 16) & 0xFFu);
    p[4] = (uint8_t)((written >> 8) & 0xFFu);
    p[5] = (uint8_t)(written & 0xFFu);
    (void)mp_ble_notify(p, sizeof(p));
}

static void ble_ota_info(void)
{
    mp_ota_info_t info;
    mp_ota_get_info(&info);
    const power_status_t *p = pw();

    uint8_t flags = 0;
    if (p->charging) {
        flags |= 1u << 0;
    }
    if (info.stage_ok) {
        flags |= 1u << 1;
    }
    if (info.other_is_stock) {
        flags |= 1u << 2;
    }
    if (mp_app_state.screen == MP_SCREEN_LOCK) {
        flags |= 1u << 3;
    }
    if (mp_app_state.has_backlight) {
        flags |= 1u << 4;
    }

    uint8_t buf[128];
    uint16_t pos = 0;
    buf[pos++] = MP_OP_OTA_INFO;
    buf[pos++] = MP_ST_OK;
    buf[pos++] = MP_OTA_PROTO_VER;
    buf[pos++] = (uint8_t)((info.max_size >> 24) & 0xFFu);
    buf[pos++] = (uint8_t)((info.max_size >> 16) & 0xFFu);
    buf[pos++] = (uint8_t)((info.max_size >> 8) & 0xFFu);
    buf[pos++] = (uint8_t)(info.max_size & 0xFFu);
    buf[pos++] = info.running_slot;
    buf[pos++] = flags;
    buf[pos++] = p->valid ? p->percent : 0xFFu;

    /* 若对端尚未协商大 MTU（如默认 23 B），仅回前 10 B 基础头避免 notify 超长失败。 */
    uint16_t mtu = mp_ble_mtu();
    uint16_t max_payload = (mtu > 3u) ? (uint16_t)(mtu - 3u) : 20u;
    size_t vlen = strnlen(info.version, 24u);
    size_t plen = strnlen(info.project, 24u);
    uint16_t full_len = (uint16_t)(pos + 32u + 1u + vlen + 1u + plen);
    if (full_len <= max_payload && full_len <= sizeof(buf)) {
        memcpy(&buf[pos], info.app_elf_sha256, 32u);
        pos += 32u;
        buf[pos++] = (uint8_t)vlen;
        if (vlen > 0) {
            memcpy(&buf[pos], info.version, vlen);
            pos += (uint16_t)vlen;
        }
        buf[pos++] = (uint8_t)plen;
        if (plen > 0) {
            memcpy(&buf[pos], info.project, plen);
            pos += (uint16_t)plen;
        }
        /* 向后兼容追加 6 B 暂存区诊断块（旧版 App 读完 project 即止，不受影响）。 */
        if (pos + 6u <= max_payload && pos + 6u <= sizeof(buf)) {
            buf[pos++] = info.stage_reason;
            buf[pos++] = info.flash_mb;
            memcpy(&buf[pos], info.stage_head, 4u);
            pos += 4u;
        }
    }
    (void)mp_ble_notify(buf, pos);
}

static void ble_ota_begin(const mp_ble_req_t *req)
{
    if (req->len < 36u || req->len > 37u) {
        reply_st(MP_OP_OTA_BEGIN, MP_ST_BAD_PARAM);
        return;
    }
    if (mp_app_state.uploading || mp_app_state.debug_mode ||
        mp_app_state.screen == MP_SCREEN_LOW_BATT) {
        reply_st(MP_OP_OTA_BEGIN, MP_ST_BUSY);
        return;
    }

    const uint8_t *d = req->data;
    uint32_t total = ((uint32_t)d[0] << 24) | ((uint32_t)d[1] << 16) |
                     ((uint32_t)d[2] << 8) | (uint32_t)d[3];
    const uint8_t *sha256 = d + 4;
    /* 可选第 37 字节选择目标槽：缺省 SELF（原地写运行槽）；1=STOCK（写非运行槽）。 */
    uint8_t target_mode = MP_OTA_TARGET_SELF;
    if (req->len == 37u) {
        target_mode = d[36];
        if (target_mode != MP_OTA_TARGET_SELF && target_mode != MP_OTA_TARGET_STOCK) {
            reply_st(MP_OP_OTA_BEGIN, MP_ST_BAD_PARAM);
            return;
        }
    }

    power_sample();
    const power_status_t *p = pw();
    uint8_t st = mp_ota_begin_ex(total, sha256, p->percent, p->valid, p->charging,
                                 target_mode);
    if (st != MP_ST_OK) {
        reply_st(MP_OP_OTA_BEGIN, st);
        return;
    }

    /* 落盘阅读进度，保持当前界面不变（OTA 进度只在手机 App 展示）。 */
    read_time_flush(now_ms());
    mp_app_flush_progress();
    mp_app_state.pending_ok = 0;

    s_up_kind = UP_OTA;
    s_up_slot = MP_SLOT_INVALID;
    s_up_written = 0;
    s_up_total = total;
    s_up_notified = 0;
    s_up_chars = 0;
    s_up_gbk_lead = 0;
    s_ota_seq_last_written = 0;
    s_ota_seq_last_ms = 0;
    mp_app_state.uploading = 1;
    mp_app_state.last_pkt_ms = now_ms();
    upload_pm_acquire();
    mp_ble_set_upload_active(1);

    uint16_t mtu = mp_ble_mtu();
    uint16_t chunk_max = (mtu > 7u) ? (uint16_t)(mtu - 7u) : 16u;
    if (chunk_max > (uint16_t)(MP_BLE_DATA_MAX - 3u)) {
        chunk_max = (uint16_t)(MP_BLE_DATA_MAX - 3u);
    }
    const uint16_t window_bytes = 8192u;
    uint8_t rsp[6] = {
        MP_OP_OTA_BEGIN,
        MP_ST_OK,
        (uint8_t)(chunk_max >> 8),
        (uint8_t)(chunk_max & 0xFFu),
        (uint8_t)(window_bytes >> 8),
        (uint8_t)(window_bytes & 0xFFu),
    };
    (void)mp_ble_notify(rsp, sizeof(rsp));
}

static void ble_ota_data(const mp_ble_req_t *req)
{
    if (s_up_kind != UP_OTA) {
        notify_ota_progress(MP_ST_FAIL, 0);
        return;
    }
    if (req->len < 4u) {
        notify_ota_progress(MP_ST_BAD_PARAM, s_up_written);
        return;
    }
    const uint8_t *d = req->data;
    uint32_t off = ((uint32_t)d[0] << 16) | ((uint32_t)d[1] << 8) | (uint32_t)d[2];
    size_t n = (size_t)(req->len - 3u);

    uint32_t prev_written = s_up_written;
    uint32_t written = s_up_written;
    uint8_t st = mp_ota_write(off, d + 3, n, &written);
    s_up_written = written;
    uint32_t now = now_ms();
    mp_app_state.last_pkt_ms = now;

    if (st == MP_ST_OTA_SEQ) {
        /* 对同水位的连续错序重传只回 1 条 ST_SEQ（150 ms 节流），防止手机端连续回退雪崩。 */
        if (s_ota_seq_last_ms != 0u &&
            s_ota_seq_last_written == written &&
            (uint32_t)(now - s_ota_seq_last_ms) < 150u) {
            return;
        }
        s_ota_seq_last_written = written;
        s_ota_seq_last_ms = now ? now : 1u;
        notify_ota_progress(MP_ST_OTA_SEQ, written);
        return;
    }

    if (st != MP_ST_OK) {
        notify_ota_progress(st, written);
        if (st == MP_ST_OTA_FLASH_ERR || st == MP_ST_BAD_PARAM) {
            upload_abort();
        }
        return;
    }

    if (written > prev_written) {
        s_ota_seq_last_ms = 0u;
    }

    /* 每跨过 2 KiB、收到重复旧包或到达最后一字节时回报最新高水位。 */
    bool dup_pkt = (written == prev_written);
    if (dup_pkt || written == s_up_total ||
        (written / 2048u) > (s_up_notified / 2048u)) {
        s_up_notified = written;
        notify_ota_progress(MP_ST_OK, written);
    }
}

static void ble_ota_end(void)
{
    if (s_up_kind != UP_OTA) {
        reply_st(MP_OP_OTA_END, MP_ST_FAIL);
        return;
    }

    const power_status_t *p = pw();
    uint8_t st = mp_ota_verify_staged(p->percent, p->valid, p->charging);
    if (st != MP_ST_OK) {
        reply_st(MP_OP_OTA_END, st);
        upload_abort();
        return;
    }

    /* 5 重校验全部通过：通知手机确认后直接关外设并执行纯 IRAM 自刷写与重启（不切屏）。 */
    reply_st(MP_OP_OTA_END, MP_ST_OK);
    vTaskDelay(pdMS_TO_TICKS(350));

    mp_ble_shutdown();
    display_sleep();
    if (mp_app_state.has_backlight) {
        mp_backlight_suspend();
    }
    storage_unmount();
    /* OTA 走纯 IRAM 硬重启，不经过 esp_deep_sleep_start()，须在此单次锚定活跃期走时至硬件 RTC。 */
    esp_sync_timekeeping_timers();
    vTaskDelay(pdMS_TO_TICKS(50));

    mp_ota_apply_and_reboot();
}

static void ble_ota_abort(void)
{
    if (s_up_kind == UP_OTA) {
        upload_abort();
    }
    reply_st(MP_OP_OTA_ABORT, MP_ST_OK);
}

void mp_app_ble_req(const mp_ble_req_t *req)
{
    if (!req) {
        return;
    }
    const uint8_t op = req->op;

    /* 锁屏白名单（§7.4）：只读/设置照常，切屏、调试、上传一律失败。
     * GATT 是 No_Security，锁屏期间任何对端都不能 unlink 锁图/字库、
     * 压缩目录或开始上传会话。 */
    if (mp_app_state.screen == MP_SCREEN_LOCK) {
        switch (op) {
        case MP_OP_BOOK_COUNT:
        case MP_OP_BOOK_GET:
        case MP_OP_STATUS:
        case MP_OP_LOCK_READ:
        case MP_OP_SETTINGS_READ:
        case MP_OP_SETTINGS_WRITE:
        case MP_OP_OTA_INFO:
        case 0x60:
        case 0x61:
        case 0x62:
        case 0x63:
        case 0x68:          /* 只读：测速日志/音频诊断回读，锁屏也放行 */
        case 0x69:
        case 0x6A:
        case 0x6B:
        case 0x6C:
            break;
        case MP_OP_EBOOK_CLOSE:
            mp_app_flush_progress();
            reply1(MP_OP_EBOOK_CLOSE);   /* 不切屏、不刷新 */
            return;
        default:
            /* 0x20/0x40/0x41/0x13 与全部上传类（0x10..0x12、0x16..0x18、
             * 0x1A、0x30..0x32）都走这里。 */
            reply_locked_reject(op);
            return;
        }
    }

    ble_touch(now_ms());

    switch (op) {
    case MP_OP_BOOK_BEGIN:
        ble_book_begin(req);
        break;
    case MP_OP_BOOK_DATA:
        ble_data_chunk(req, UP_BOOK);
        break;
    case MP_OP_BOOK_END:
        ble_book_end();
        break;
    case MP_OP_BOOK_DELETE:
        ble_book_delete(req);
        break;
    case MP_OP_BOOK_COUNT: {
        /* 0x14 扩展为 6 B：[0x14][cnt_sat][done_lo][done_hi][cap_lo][cap_hi]。
         * 旧客户端只读前 2 B，完全兼容；新客户端可获知真实总数与动态槽位上界。 */
        uint16_t done = mp_app_state.storage_ok ? mp_store_count_done() : 0u;
        uint16_t cap = mp_app_state.storage_ok ? mp_store_slot_capacity() : 0u;
        uint8_t p[6] = {
            MP_OP_BOOK_COUNT,
            done > 255u ? 255u : (uint8_t)done,
            (uint8_t)(done & 0xFFu),
            (uint8_t)((done >> 8) & 0xFFu),
            (uint8_t)(cap & 0xFFu),
            (uint8_t)((cap >> 8) & 0xFFu),
        };
        (void)mp_ble_notify(p, sizeof(p));
        break;
    }
    case MP_OP_BOOK_GET:
        ble_book_get(req);
        break;
    case MP_OP_FONT_BEGIN:
        ble_font_begin(req);
        break;
    case MP_OP_FONT_DATA:
        ble_data_chunk(req, UP_FONT);
        break;
    case MP_OP_FONT_END:
        ble_font_end();
        break;
    case MP_OP_STATUS:
        ble_status();
        break;
    case MP_OP_CATALOG_COMPACT:
        if (mp_app_state.uploading) {
            reply_st(MP_OP_CATALOG_COMPACT, MP_ST_BUSY);
        } else if (!mp_app_state.storage_ok) {
            reply_st(MP_OP_CATALOG_COMPACT, MP_ST_FAIL);
        } else {
            int rc = mp_store_compact();
            rescan_books();
    mp_custom_rescan_media();
            reply_st(MP_OP_CATALOG_COMPACT, rc == 0 ? MP_ST_OK : MP_ST_FAIL);
        }
        break;
    case MP_OP_EBOOK_OPEN: {
        uint16_t idx = parse_slot_req(req);
        if (mp_app_state.debug_mode || mp_app_state.uploading) {
            reply_st(MP_OP_EBOOK_OPEN, MP_ST_BUSY);
            break;
        }
        if (mp_app_state.storage_ok && idx < MP_MAX_SLOTS &&
            book_open_slot(idx) == 0) {
            go_screen(MP_SCREEN_READ, 0);
            reply_st(MP_OP_EBOOK_OPEN, MP_ST_OK);
        } else {
            reply_st(MP_OP_EBOOK_OPEN, MP_ST_FAIL);   /* 保持当前屏 */
        }
        break;
    }
    case MP_OP_EBOOK_CLOSE:
        mp_app_flush_progress();
        if (mp_app_state.debug_mode) {
            reply1(MP_OP_EBOOK_CLOSE);
            break;
        }
        if (mp_app_state.book_open) {
            close_book();
        }
        clear_restore_arm();             /* BLE 0x21 也是离开确认页的一条路径 */
        mp_app_state.pending_ok = 0;     /* 切屏取消待发 OK 单击（§2.3） */
        if (s_clock_hidden) {
            /* 隐藏时钟界面不因 BLE 关书切屏，保持时钟常显。 */
            reply1(MP_OP_EBOOK_CLOSE);
            break;
        }
        mp_app_state.screen = MP_SCREEN_CLOCK;
        mark_dirty();
        scene_commit(1);                 /* §7.3：保存进度、回 CLOCK、全刷 */
        reply1(MP_OP_EBOOK_CLOSE);
        break;
    case MP_OP_LOCK_BEGIN:
        ble_lock_begin(req);
        break;
    case MP_OP_LOCK_DATA:
        ble_lock_data(req);
        break;
    case MP_OP_LOCK_END:
        ble_lock_end();
        break;
    case MP_OP_LOCK_READ:
        ble_lock_read(req);
        break;
    case MP_OP_SETTINGS_READ:
        ble_settings_read();
        break;
    case MP_OP_SETTINGS_WRITE:
        ble_settings_write(req);
        break;
    case MP_OP_DEBUG_DRAW: {
        if (req->len < 2) {
            reply_st(MP_OP_DEBUG_DRAW, MP_ST_BAD_PARAM);
            break;
        }
        uint16_t y = (uint16_t)(((uint16_t)req->data[0] << 8) | req->data[1]);
        if (y > (MP_FB_H - 1)) {
            y = MP_FB_H - 1;
        }
        debug_draw(y);
        uint8_t p[3] = {MP_OP_DEBUG_DRAW, MP_ST_OK, (uint8_t)y};
        (void)mp_ble_notify(p, sizeof(p));
        break;
    }
    case MP_OP_DEBUG_EXIT:
        debug_exit();
        reply_st(MP_OP_DEBUG_EXIT, MP_ST_OK);
        break;
    case MP_OP_PC1_WEAK_PD:
    case MP_OP_PC1_STRONG_PD:
    case MP_OP_PC1_HIZ: {
        /* E2S 没有 PC1：回充电检测脚 GPIO5 的电平（1=高，0=低），不驱动引脚。 */
        uint8_t level = pw()->charging ? 0 : 1;
        reply_st(op, level);
        break;
    }
    case MP_OP_SET_TIME:
        ble_set_time(req);
        break;
    case MP_OP_OTA_INFO:
        ble_ota_info();
        break;
    case MP_OP_OTA_BEGIN:
        ble_ota_begin(req);
        break;
    case MP_OP_OTA_DATA:
        ble_ota_data(req);
        break;
    case MP_OP_OTA_END:
        ble_ota_end();
        break;
    case MP_OP_OTA_ABORT:
        ble_ota_abort();
        break;
    case MP_OP_WIFI_CTRL:
        mp_wifi_ble_ctrl(req);
        break;
    case 0x7C: { /* 今日天气：手机推送 UTF-8 文本 */
        int rc = mp_extra_weather_set(req->data, req->len);
        reply_st(0x7C, rc == 0 ? MP_ST_OK : MP_ST_FAIL);
        break;
    }
    case 0x7A: { /* 联机象棋：远端（对方）走子 [from][to] */
        uint8_t st = MP_ST_BAD_PARAM;
        if (req->len >= 2u) {
            int rc = mp_extra_chess_remote(req->data[0], req->data[1]);
            st = (rc == 0) ? MP_ST_OK : (rc == 1 ? MP_ST_FAIL : MP_ST_BAD_PARAM);
        }
        uint8_t p[2] = {0x7A, st};
        (void)mp_ble_notify(p, sizeof(p));
        break;
    }
    case 0x79: { /* 联机象棋：设置本机执子方 [side] 并重置棋局 */
        uint8_t st = MP_ST_BAD_PARAM;
        if (req->len >= 1u) {
            int rc = mp_extra_chess_set_side(req->data[0]);
            st = (rc == 0) ? MP_ST_OK : (rc == 1 ? MP_ST_FAIL : MP_ST_BAD_PARAM);
        }
        uint8_t p[2] = {0x79, st};
        (void)mp_ble_notify(p, sizeof(p));
        break;
    }
    case 0x7D: { /* 设备 WiFi 联网配置（ssid/pass/lat/lon/city/tz 文本） */
        int rc = mp_net_save_config(req->data, req->len);
        reply_st(0x7D, rc == 0 ? MP_ST_OK : MP_ST_FAIL);
        break;
    }
    case 0x7E: { /* 扫描附近 WiFi：回 [0x7E][status][换行分隔 SSID 列表] */
        char *sbuf = (char *)malloc(200);
        uint8_t *pkt = (uint8_t *)malloc(204);
        uint8_t st = MP_ST_FAIL;
        uint16_t n = 0;
        if (sbuf && pkt) {
            int rc = mp_net_scan_ssids(sbuf, 200);
            if (rc == 0) {
                st = MP_ST_OK;
                size_t len = strlen(sbuf);
                uint16_t mtu = mp_ble_mtu();
                uint16_t maxp = (mtu > 3u) ? (uint16_t)(mtu - 3u) : 20u;
                if (maxp > 204u) maxp = 204u;
                if (len > (size_t)(maxp - 2u)) len = (size_t)(maxp - 2u);
                n = (uint16_t)len;
            }
            pkt[0] = 0x7E;
            pkt[1] = st;
            if (n > 0u) memcpy(pkt + 2, sbuf, n);
            (void)mp_ble_notify(pkt, (uint16_t)(2u + n));
        } else {
            uint8_t p[2] = {0x7E, MP_ST_FAIL};
            (void)mp_ble_notify(p, sizeof(p));
        }
        free(sbuf);
        free(pkt);
        break;
    }
    case 0x60:
    case 0x61:
    case 0x62:
    case 0x63:
    case 0x65:
    case 0x66:
    case 0x67:
    case 0x68:
    case 0x69:
    case 0x6A:
    case 0x6B:
    case 0x6C: {
        uint8_t resp[220];
        uint16_t rlen = 0;
        int rc = mp_custom_ble_probe(op, req->data, req->len, resp, sizeof(resp), &rlen);
        if (rc == 0) {
            if (rlen > 0) {
                (void)mp_ble_notify(resp, rlen);
            }
        } else {
            reply_st(op, MP_ST_FAIL);
        }
        break;
    }
    default:
        break;
    }
}

/* ------------------------------------------------------------------ *
 * BLE 回调（host 任务：只允许置标志/拷数据）
 * ------------------------------------------------------------------ */

static void on_ble_time(const mp_time_t *t)
{
    if (!t) {
        return;
    }
    s_time_inbox = *t;
    s_time_flag = 1;
}

static void on_ble_conn(uint8_t connected)
{
    if (connected) {
        s_conn_up = 1;
    } else {
        s_conn_lost = 1;
    }
}

/* ------------------------------------------------------------------ *
 * 走时
 * ------------------------------------------------------------------ */

static uint8_t days_in_month(uint8_t m, uint16_t y)
{
    static const uint8_t days[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (m < 1 || m > 12) {
        return 31;
    }
    if (m == 2 && ((y % 4u == 0 && y % 100u != 0) || y % 400u == 0)) {
        return 29;
    }
    return days[m - 1];
}

static void take_pending_time(uint32_t now)
{
    mp_time_t t;
    if (!s_time_flag) {
        return;
    }
    t = s_time_inbox;                 /* 先拷贝再清标志：期间再来一包会下一拍重放 */
    s_time_flag = 0;
    ble_touch(now);
    apply_time(t.unix, t.year, t.month, t.day, t.week, now);
}

static void time_update(uint32_t now)
{
    uint32_t t = 0;
    if (!wall_time_get(&t, NULL)) {
        /* 仅当 POSIX RTC 异常未就绪时才用单调毫秒差分兜底（无符号差防回绕）。 */
        uint32_t elapsed_s = (uint32_t)(now - mp_app_state.time_base_ms) / 1000u;
        t = mp_app_state.time_base_unix + elapsed_s;
    }

    uint8_t changed = wall_time_sync_fields(t);

    /* 分钟变化只重绘时钟页（M §7.4）：阅读时不去打扰，锁屏/DEBUG/上传也不画。
     * 隐藏时钟界面同样按分钟重绘表盘，保证常显走时准确。 */
    if (changed && (mp_app_state.screen == MP_SCREEN_CLOCK ||
                    (s_clock_hidden && mp_app_state.screen == MP_SCREEN_CLOCK_SETTING)) &&
        !mp_app_state.uploading && !mp_app_state.debug_mode) {
        page_commit();
    }
}

/* ------------------------------------------------------------------ *
 * 自动锁屏 / 蓝牙自动关闭 / 深睡关机 / 事件驱动 tick
 * ------------------------------------------------------------------ */

static void __attribute__((noreturn)) low_batt_shutdown(void)
{
    ESP_LOGW(TAG, "low battery shutdown: flushing state and entering deep sleep");
    mp_app_state.bl_popup = 0;
    mp_app_state.pending_ok = 0;
    clear_restore_arm();
    if (mp_app_state.uploading) {
        upload_abort();
    }
    read_time_flush(now_ms());
    mp_app_flush_progress();
    clock_snapshot_save(true);
    s_rtc.deep_locked = 0;
    mp_wifi_stop();
    mp_ble_shutdown();

    /* 终态空电池全刷（不使用 scene_commit 的异步 request_full，必须等刷完再睡）。 */
    mp_app_state.screen = MP_SCREEN_LOW_BATT;
    if (display_ready() && render() == 0) {
        display_post(s_fb, DISPLAY_MODE_FULL);
        display_flush_wait(8000);
    }

    display_sleep();
    mp_audio_shutdown();
    mp_backlight_deep_sleep();
    storage_unmount();
    sleep_hold_power_pins();
    vTaskDelay(pdMS_TO_TICKS(1000));

    /* 更新 no_xtal32k 跨深睡状态并直接进入深睡；esp_deep_sleep_start() 内部会自动单次锚定 RTC。 */
    s_rtc.magic = MP_RTC_MAGIC;
    s_rtc.no_xtal32k = s_no_xtal32k;
    enter_ext1_deep_sleep((1ULL << BOARD_CHARGE_DET_GPIO) |
                          (1ULL << BOARD_KEY_NEXT_GPIO), 0u);
}

static bool low_batt_triggered(const power_status_t *p)
{
    return p && p->valid && !p->charging && p->percent < MP_LOW_BATT_SHUTDOWN_PCT;
}

static uint8_t auto_lock_blocked(void)
{
    if (s_clock_hidden) {
        return 1;                     /* 隐藏时钟界面常显：禁止自动锁屏/深睡，只能 ○+× 长按 5 秒退出 */
    }
    if (mp_app_state.screen == MP_SCREEN_LOCK ||
        mp_app_state.screen == MP_SCREEN_RESTORE ||
        mp_app_state.screen == MP_SCREEN_BOOK_INFO ||
        mp_app_state.screen == MP_SCREEN_TOC ||
        mp_app_state.screen == MP_SCREEN_TOC_EMPTY ||
        mp_app_state.screen == MP_SCREEN_JUMP ||
        mp_app_state.screen == MP_SCREEN_DELETE ||
        mp_app_state.screen == MP_SCREEN_TIME_SET ||
        mp_app_state.screen == MP_SCREEN_TIME_DONE ||
        mp_app_state.screen == MP_SCREEN_BACKLIGHT ||
        mp_app_state.screen == MP_SCREEN_LOW_BATT) {
        return 1;
    }
    if (mp_app_state.debug_mode || mp_app_state.uploading ||
        mp_app_state.charge_popup || mp_app_state.bl_popup) {
        return 1;
    }
    if (mp_ble_connected()) {
        return 1;                     /* 连接期间不自动锁（M app.c:190-208） */
    }
    return 0;
}

static uint8_t auto_lock_due(uint32_t now)
{
    uint8_t idx;
    uint32_t timeout_ms;

    if (auto_lock_blocked()) {
        return 0;
    }
    idx = mp_settings.sleep_timeout_idx;
    if (idx >= MP_SLEEP_TIMEOUT_COUNT) {
        idx = MP_SLEEP_IDX_DEFAULT;
    }
    timeout_ms = (uint32_t)mp_sleep_timeout_s[idx] * 1000u;
    return (uint32_t)(now - mp_app_state.last_input_ms) >= timeout_ms;
}

static void ble_auto_disable(uint32_t now, const char *reason)
{
    mp_settings.ble_enabled = 0;
    mp_ble_stop();
    s_conn_lost = 0;
    s_conn_up = 0;
    s_status_pending = 0;
    (void)mp_settings_save();
    mp_app_state.ble_off_ms = now ? now : 1u;
    ESP_LOGI(TAG, "ble auto off: %s", reason);
    if (mp_app_state.screen != MP_SCREEN_LOCK &&
        mp_app_state.screen != MP_SCREEN_READ &&
        mp_app_state.screen != MP_SCREEN_LOW_BATT &&
        mp_app_state.screen != MP_SCREEN_TIME_DONE &&
        !mp_app_state.uploading && !mp_app_state.debug_mode) {
        page_commit();
    }
}

static void ble_auto_off_check(uint32_t now)
{
    if (!mp_settings.ble_enabled || mp_app_state.uploading) {
        return;
    }
    if (mp_app_state.screen == MP_SCREEN_LOCK &&
        (uint32_t)(now - mp_app_state.lock_enter_ms) >= MP_BLE_LOCK_OFF_MS &&
        (uint32_t)(now - mp_app_state.ble_active_ms) >= MP_BLE_LOCK_OFF_MS) {
        ble_auto_disable(now, "lock 2m");
        return;
    }
    if ((uint32_t)(now - mp_app_state.ble_active_ms) >= MP_BLE_IDLE_OFF_MS) {
        ble_auto_disable(now, "idle 10m");
    }
}

static uint8_t lock_deep_sleep_due(uint32_t now)
{
    if (mp_app_state.screen != MP_SCREEN_LOCK || mp_app_state.lock_prompt ||
        mp_app_state.charge_popup || s_lock_ok_down ||
        mp_custom.lock_show_time || mp_audio_is_playing() || mp_extra_busy() ||
        (input_mask() & (1u << BOARD_KEY_NEXT_GPIO)) != 0u ||
        mp_app_state.uploading || mp_app_state.debug_mode ||
        mp_settings.ble_enabled || mp_ble_running() || mp_ble_connected() ||
        mp_wifi_running()) {
        return 0;
    }
    if (mp_app_state.ble_off_ms != 0) {
        return (uint32_t)(now - mp_app_state.ble_off_ms) >=
               MP_LOCK_SLEEP_AFTER_BLE_MS;
    }
    return (uint32_t)(now - mp_app_state.lock_enter_ms) >=
           MP_LOCK_SLEEP_GRACE_MS;
}

/* 每分钟检查一次闹钟：设备醒着（亮屏/阅读/充电/蓝牙连接）时也能响铃。 */
static uint32_t s_alarm_fired_key;
static void alarm_check(void)
{
    if (!mp_settings.alarm_enabled) {
        return;
    }
    if (mp_app_state.hour != mp_settings.alarm_hour ||
        mp_app_state.min != mp_settings.alarm_min) {
        return;
    }
    uint32_t key = ((((uint32_t)mp_app_state.month * 32u + mp_app_state.day) * 24u +
                     mp_app_state.hour) * 60u) + mp_app_state.min;
    if (key == s_alarm_fired_key) {
        return;
    }
    s_alarm_fired_key = key;
    (void)mp_audio_play_melody(0, false);
    ESP_LOGI(TAG, "alarm fired %02u:%02u", (unsigned)mp_settings.alarm_hour,
             (unsigned)mp_settings.alarm_min);
}

/* 计算下一次深睡定时唤醒秒数：闹钟优先，其次锁屏定时刷新（10/30 分钟）。 */
static uint32_t deep_sleep_timer_s(void)
{
    if (mp_settings.alarm_enabled) {
        int now_min = (int)mp_app_state.hour * 60 + (int)mp_app_state.min;
        int alarm_min = (int)mp_settings.alarm_hour * 60 + (int)mp_settings.alarm_min;
        int diff = alarm_min - now_min;
        if (diff <= 0) diff += 24 * 60;
        uint32_t secs = (uint32_t)diff * 60u + 2u;
        if (secs < 30u) secs = 30u;
        return secs;
    }
    if (mp_settings.lock_refresh == MP_LOCK_REFRESH_10M) return 600u;
    if (mp_settings.lock_refresh == MP_LOCK_REFRESH_30M) return 1800u;
    return 0u;
}

/* 锁屏后无蓝牙时进入超低功耗 deep sleep：完整保存状态与引脚锁存，保留电子纸画面。 */
static void lock_deep_sleep_enter(void)
{
    read_time_flush(now_ms());
    mp_app_flush_progress();
    clock_snapshot_save(false);

    if (gpio_get_level(BOARD_KEY_NEXT_GPIO) == 0 ||
        (input_mask() & (1u << BOARD_KEY_NEXT_GPIO)) != 0u) {
        /* 落盘期间用户已按下右键 ▶：立即放弃本次深睡，留在浅锁屏响应看时间/解锁。 */
        mp_app_state.lock_enter_ms = now_ms();
        mp_app_state.ble_off_ms = 0;
        ESP_LOGI(TAG, "abort deep sleep: right key held");
        return;
    }

    s_rtc.magic = MP_RTC_MAGIC;
    s_rtc.deep_locked = 1;
    s_rtc.locked_from_read = mp_app_state.locked_from_read;
    s_rtc.book_idx = mp_app_state.book_idx;
    s_rtc.has_backlight = mp_app_state.has_backlight;
    s_rtc.no_xtal32k = s_no_xtal32k;
    s_rtc.char_pos = mp_app_state.char_pos;

    mp_audio_shutdown();
    mp_wifi_stop();
    mp_ble_shutdown();
    display_sleep();
    if (mp_app_state.has_backlight) {
        mp_backlight_deep_sleep();
    }
    storage_unmount();
    sleep_hold_power_pins();

    /* 避免右键 ▶ 仍处于按下状态时直接触发 EXT1 立即唤醒。 */
    uint32_t wait = 0;
    while (gpio_get_level(BOARD_KEY_NEXT_GPIO) == 0 && wait < 2000u) {
        vTaskDelay(pdMS_TO_TICKS(20));
        wait += 20u;
    }
    vTaskDelay(pdMS_TO_TICKS(100));

    uint64_t wake_mask = sleep_lock_wake_mask();
    uint32_t timer_s = deep_sleep_timer_s();
    ESP_LOGI(TAG, "enter lock deep sleep (wake_mask=0x%llx timer=%us)",
             (unsigned long long)wake_mask, (unsigned)timer_s);
    /* esp_deep_sleep_start() 内部会自动单次锚定活跃期走时至硬件 RTC，此处禁止重复调用同步。 */
    enter_ext1_deep_sleep(wake_mask, timer_s);
}

/* 消费 GPIO5 充电插拔跳变：插入弹出 5 秒充电提示并点亮状态栏小闪电，拔出立即消除。 */
static void poll_charging(uint32_t now)
{
    (void)power_charge_poll(NULL);
    const power_status_t *p = pw();
    uint8_t chg = p->charging ? 1u : 0u;
    if (chg == s_last_charging) {
        return;
    }
    s_last_charging = chg;

    if (!mp_app_state.uploading) {
        power_sample();
        p = pw();
        if (p->valid) {
            s_last_batt = p->percent;
            s_batt_valid = 1;
            if (mp_ble_running()) {
                mp_ble_publish_battery(p->percent, p->mv);
            }
        }
    }

    if (chg) {
        ESP_LOGI(TAG, "charger inserted (batt=%u%% valid=%u)",
                 (unsigned)p->percent, (unsigned)p->valid);
        if (!mp_app_state.uploading && !mp_app_state.debug_mode &&
            mp_app_state.screen != MP_SCREEN_LOW_BATT) {
            if (!mp_app_state.bl_popup) {
                read_time_pause(now);
                mp_app_state.charge_popup = 1;
                uint32_t until = now + MP_CHARGE_POPUP_MS;
                mp_app_state.charge_popup_until_ms = until ? until : 1u;
            }
            page_commit();
        }
    } else {
        ESP_LOGI(TAG, "charger removed");
        uint8_t had_popup = mp_app_state.charge_popup;
        mp_app_state.charge_popup = 0;
        mp_app_state.charge_popup_until_ms = 0;
        if (had_popup) {
            read_time_flush(now);
        }
        if (!mp_app_state.uploading && !mp_app_state.debug_mode &&
            mp_app_state.screen != MP_SCREEN_LOW_BATT &&
            (mp_app_state.screen != MP_SCREEN_LOCK || had_popup)) {
            page_commit();
        }
    }
}

/* 浅锁屏态轮询 ○ 键按住时长：持续按满 MP_LOCK_UNLOCK_MS (1 秒) 即刻唤醒，无需松手。 */
static void poll_lock_unlock(uint32_t now)
{
    if (!s_lock_ok_down) {
        return;
    }
    if (mp_app_state.screen != MP_SCREEN_LOCK) {
        s_lock_ok_down = 0;
        return;
    }
    if (!input_key_held(MP_KEY_OK)) {
        s_lock_ok_down = 0;
        lock_show_prompt(now);
        return;
    }
    if ((uint32_t)(now - s_lock_ok_down_ms) >= MP_LOCK_UNLOCK_MS) {
        s_lock_unlock_swallow_ok = 1;
        s_lock_ok_down = 0;
        unlock(now);
    }
}

void mp_app_tick(uint32_t now)
{
    if (!s_booted) {
        return;
    }

    clock_hidden_combo_tick(now);
    poll_lock_unlock(now);
    poll_pending_ok(now);
    poll_charging(now);

    if (mp_app_state.charge_popup && mp_app_state.charge_popup_until_ms &&
        (int32_t)(now - mp_app_state.charge_popup_until_ms) >= 0) {
        mp_app_state.charge_popup = 0;
        mp_app_state.charge_popup_until_ms = 0;
        if (!mp_app_state.uploading && !mp_app_state.debug_mode) {
            page_commit();
        }
    }

    if (s_toast_text[0] && (int32_t)(now - s_toast_until_ms) >= 0) {
        s_toast_text[0] = '\0';
        if (!mp_app_state.uploading && !mp_app_state.debug_mode) {
            page_commit();
        }
    }

    if (mp_app_state.screen == MP_SCREEN_LOCK && mp_custom.lock_show_time &&
        mp_custom.lock_time_until_ms &&
        (int32_t)(now - mp_custom.lock_time_until_ms) >= 0) {
        mp_custom.lock_show_time = 0;
        mp_custom.lock_time_until_ms = 0;
        page_commit();                /* 锁屏看时间超时，自动切回纯净壁纸 */
    }

    if (mp_app_state.screen == MP_SCREEN_LOCK && mp_app_state.lock_prompt &&
        mp_app_state.lock_prompt_until_ms &&
        (int32_t)(now - mp_app_state.lock_prompt_until_ms) >= 0) {
        mp_app_state.lock_prompt = 0;
        mp_app_state.lock_prompt_until_ms = 0;
        page_commit();                /* 解锁提示超时，自动回到纯锁屏图 */
    }

    if (mp_app_state.screen == MP_SCREEN_TIME_DONE &&
        mp_app_state.time_done_until_ms &&
        (int32_t)(now - mp_app_state.time_done_until_ms) >= 0) {
        mp_app_state.time_done_until_ms = 0;
        go_screen(MP_SCREEN_SETTINGS, 0);
    }

    /* poll_pending_ok() 等回调内读 SD/排版可能已推进了 s_read_ts_ms，刷新快照避免回绕。 */
    {
        uint32_t cur = now_ms();
        if ((int32_t)(cur - now) > 0) {
            now = cur;
        }
    }
    read_time_flush(now);

    if (mp_app_state.debug_mode && (int32_t)(now - mp_app_state.debug_until_ms) >= 0) {
        ESP_LOGI(TAG, "debug timeout");
        debug_exit();
    }

    if (s_conn_lost) {
        s_conn_lost = 0;
        if (mp_app_state.uploading) {
            upload_abort();
        }
        ble_touch(now);
        if (!mp_settings.ble_enabled && mp_ble_running()) {
            mp_ble_stop();
            mp_app_state.ble_off_ms = now ? now : 1u;
        }
    }
    if (s_conn_up) {
        s_conn_up = 0;
        ble_touch(now);
        s_status_due_ms = now + 2000u;
        s_status_pending = 1;
    }
    if (s_status_pending && (int32_t)(now - s_status_due_ms) >= 0) {
        s_status_pending = 0;
        if (mp_ble_connected()) {
            ble_status();              /* 连接后 2 s 主动发一次（§7.6，双保险） */
        }
    }

    take_pending_time(now);
    time_update(now);
    alarm_check();

    /* 运行期周期重校准 RTC 慢时钟（上传期间跳过，避免 15 ms 级阻塞挤掉收包预算）。 */
    if (!mp_app_state.uploading &&
        (s_clk_recal_due_ms == 0u || (int32_t)(now - s_clk_recal_due_ms) >= 0)) {
        mp_clock_hw_recalibrate();
        s_clk_recal_due_ms = now + MP_CLK_RECAL_PERIOD_MS;
    }

    /* 上传期间不采样（power_sample 阻塞 ≥10 ms 且下跌重试可拉长，会挤掉收包预算，§5.5）。 */
    if (!mp_app_state.uploading) {
        power_tick();
        const power_status_t *p = pw();
        if (p->valid) {
            if (!s_batt_valid || p->percent != s_last_batt) {
                s_last_batt = p->percent;
                s_batt_valid = 1;
                if (mp_app_state.screen == MP_SCREEN_CLOCK) {
                    page_commit();
                }
            }
            if (mp_ble_running()) {
                /* mp_ble 内部按"值变化或 60 s"节流（§7.6）。 */
                mp_ble_publish_battery(p->percent, p->mv);
            }
            if (low_batt_triggered(p)) {
                /* 复采一次防单次 ADC 尖峰误关机。 */
                power_sample();
                if (low_batt_triggered(pw())) {
                    low_batt_shutdown();
                }
            }
        }
        if (mp_ble_running()) {
            mp_ble_publish_temp(25);      /* E2S 无温度传感器；同样 60 s 节流 */
        }
    }

    if (mp_app_state.uploading &&
        (uint32_t)(now - mp_app_state.last_pkt_ms) > 60000u) {
        upload_abort();               /* 60 s 无数据（§7.4） */
    }

    if (mp_app_state.pos_dirty &&
        (int32_t)(now - mp_app_state.pos_dirty_ms) >= (int32_t)MP_POS_FLUSH_MS) {
        mp_app_flush_progress();      /* §6.4 时机 4：空闲 2 s */
    }

    ble_auto_off_check(now);
    mp_wifi_tick(now);
    mp_net_tick(now);
    if (mp_app_state.screen == MP_SCREEN_POMODORO && mp_custom_pomo_tick(now)) {
        page_commit();
    }
    if (mp_app_state.screen == MP_SCREEN_EXTRA && mp_extra_tick(now)) {
        page_commit();
    }

    /* BLE 看门狗：设置里显示“蓝牙开”时，广播必须真的在发。
     * 广播掉了立刻在 app 任务里重拉；协议栈连续拉不起来就整体重启，
     * 避免出现“显示开着却搜不到、必须手动开关一次才恢复”的假开启状态。 */
    if (mp_ble_running()) {
        if (mp_ble_poll() != 0) {
            ESP_LOGW(TAG, "ble watchdog: adv stuck, restarting stack");
            mp_ble_stop();
            s_ble_recover_ms = now + 500u;
        }
    } else if (mp_settings.ble_enabled && !mp_app_state.uploading &&
               !mp_ltvox_bench_running() &&
               (int32_t)(now - s_ble_recover_ms) >= 0) {
        s_ble_recover_ms = now + 3000u;
        int brc = mp_ble_start();
        if (brc != 0) {
            /* 起不来最常见的原因是堆被引擎工作区（91 KB）占住。
             * 远程通道优先：把工作区还给堆，再试一次。 */
            mp_ltvox_drop_arena();
            brc = mp_ble_start();
        }
        if (brc == 0) {
            mp_ble_adv(1);
            const power_status_t *p = pw();
            if (p->valid) {
                mp_ble_publish_battery(p->percent, p->mv);
            }
            ESP_LOGI(TAG, "ble watchdog: stack restarted");
        } else {
            ESP_LOGW(TAG, "ble start rc=%d free=%u", brc,
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        }
    }

    if (auto_lock_due(now)) {
        lock_enter();
    }

    if (!s_tts_read && lock_deep_sleep_due(now)) {
        lock_deep_sleep_enter();       /* 朗读中不深睡，保持出声 */
    }
}

/* ------------------------------------------------------------------ *
 * 启动 / 事件驱动主循环
 * ------------------------------------------------------------------ */

void mp_app_mark_store_ready(void)
{
    s_store_preloaded = 1;
}

void mp_app_boot(void)
{
    uint8_t ok;
    uint8_t preloaded = s_store_preloaded;

    s_store_preloaded = 0;
    memset(&mp_app_state, 0, sizeof(mp_app_state));
    memset(s_lock_img, 0, sizeof(s_lock_img));
    memset(&s_ui, 0, sizeof(s_ui));
    s_lock_valid = 0;
    s_done_n = 0;
    s_error_kind = ERR_NONE;
    s_up_kind = UP_NONE;
    s_up_slot = MP_SLOT_INVALID;
    s_batt_valid = 0;
    s_last_batt = 0;
    s_last_charging = 0;
    s_stats_dirty = 0;
    s_read_ts_ms = 0;
    s_read_rem_ms = 0;
    s_read_page_secs = 0;
    s_read_tracking = 0;
    s_toc_win_valid = 0;
    s_toc_win_n = 0;
    s_lock_ok_down = 0;
    s_lock_ok_down_ms = 0;
    s_lock_unlock_swallow_ok = 0;
    s_tts_read = false;
    s_toast_text[0] = '\0';
    s_toast_until_ms = 0;

    s_app_task = xTaskGetCurrentTaskHandle();
    input_set_wake_cb(app_wake);
    mp_ble_set_wake_cb(app_wake);
    mp_wifi_set_wake_cb(app_wake);
    power_set_charge_wake_cb(app_wake);

#ifdef CONFIG_PM_ENABLE
    if (!s_pm_cpu_lock) {
        (void)esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "up_cpu",
                                 &s_pm_cpu_lock);
    }
    if (!s_pm_nosleep_lock) {
        (void)esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "up_slp",
                                 &s_pm_nosleep_lock);
    }
    s_pm_upload_held = 0;
#endif

    uint32_t boot_now = now_ms();
    mp_custom_init();
    mp_app_state.screen = MP_SCREEN_HOME;
    mp_app_state.prev_screen = MP_SCREEN_HOME;
    /* 隐藏时钟界面只存在于 RAM：每次开机（含拔电池冷启动）必回主桌面 HOME。 */
    s_clock_hidden = 0;
    s_clock_hidden_prev_screen = MP_SCREEN_HOME;
    s_combo_holding = 0;
    s_combo_start_ms = 0;
    s_combo_fired = 0;
    s_combo_swallow_until_ms = 0;
    mp_app_state.week = MP_TIME_DEFAULT_WEEK;
    mp_app_state.day = 1;
    mp_app_state.month = 1;
    mp_app_state.hour = 0;
    mp_app_state.min = 0;
    mp_app_state.time_base_unix = MP_TIME_DEFAULT_UNIX;
    mp_app_state.time_base_ms = boot_now;
    mp_app_state.set_sel = 0;
    mp_app_state.sel = 0;
    mp_app_state.info_sel = 0;
    mp_app_state.jump_pct = 0;
    mp_app_state.time_step = 0;
    mp_app_state.set_year = MP_TIME_DEFAULT_YEAR;
    mp_app_state.set_month = 1;
    mp_app_state.set_day = 1;
    mp_app_state.set_hour = 0;
    mp_app_state.set_min = 0;
    mp_app_state.time_done_until_ms = 0;
    s_book_chars_k = 0;
    s_year = MP_TIME_DEFAULT_YEAR;
    s_day_index = MP_TIME_DEFAULT_UNIX / 86400u;
    s_clock_saved_unix = 0;

    /* 1) 存储先就绪：这样冷启动若硬件 RTC 因彻底掉电丢失，可从 /sdcard/mp/clock.bin 恢复。
     *    若 main.c 已调用过 mp_store_init() 并标记预加载，直接复用结果跳过重复读盘。 */
    ok = storage_sd_ok() ? 1 : 0;
    if (ok && !preloaded) {
        ok = mp_store_init() == 0 ? 1 : 0;
    }
    mp_app_state.storage_ok = ok;

    /* 2) 墙钟恢复优先级：硬件 POSIX RTC（深睡一秒不差）> SD clock.bin（彻底断电兜底）> 默认值。 */
    uint32_t ux = 0;
    uint32_t ms = 0;
    if (s_rtc.magic == MP_RTC_MAGIC && s_rtc.time_synced &&
        wall_time_get(&ux, &ms)) {
        (void)wall_time_sync_fields(ux);
        mp_app_state.time_base_unix = ux;
        /* 保留亚秒毫秒偏移，避免深睡唤醒后整分钟边沿漂移。 */
        mp_app_state.time_base_ms = (boot_now >= ms) ? (boot_now - ms) : 0u;
        s_rtc.no_xtal32k = s_no_xtal32k;
        if (s_rtc.clock_calibrated) {
            s_clock_saved_unix = ux;
        }
    } else {
        uint32_t init_ux = MP_TIME_DEFAULT_UNIX;
        uint8_t restored_from_sd = 0;
        if (ok && mp_clock_load(&ux) && ux >= MP_TIME_MIN_VALID_UNIX &&
            ux < MP_TIME_MAX_VALID_UNIX) {
            init_ux = ux;
            restored_from_sd = 1;
            ESP_LOGI(TAG, "clock restored from SD snapshot: unix=%u",
                     (unsigned)init_ux);
        }
        (void)wall_time_sync_fields(init_ux);
        mp_app_state.time_base_unix = init_ux;
        mp_app_state.time_base_ms = boot_now;
        wall_time_set(init_ux);
        s_rtc.magic = MP_RTC_MAGIC;
        s_rtc.time_synced = 1;
        s_rtc.clock_calibrated = restored_from_sd;
        s_rtc.no_xtal32k = s_no_xtal32k;
        s_clock_saved_unix = restored_from_sd ? init_ux : 0u;
    }

    if (!ok) {
        /* §6.7：存储坏也必须有一份有效设置（蓝牙开、锁屏 3 分钟、展示阅读数据、横屏阅读、关背光、场景全刷、GC 10）。 */
        mp_settings.ble_enabled = 1;
        mp_settings.sleep_timeout_idx = MP_SLEEP_IDX_DEFAULT;
        mp_settings.epd_partial_enabled = 0;
        mp_settings.gc_interval_idx = 0;
        mp_settings.lock_display = MP_LOCK_DISP_STATS;
        mp_settings.backlight_level = MP_BACKLIGHT_DEFAULT;
        mp_settings.read_dir = MP_READ_DIR_LANDSCAPE;
        mp_stats_defaults();
        ESP_LOGW(TAG, "storage not ready (%s)", storage_last_error());
    }
    if (mp_settings.sleep_timeout_idx >= MP_SLEEP_TIMEOUT_COUNT) {
        mp_settings.sleep_timeout_idx = MP_SLEEP_IDX_DEFAULT;
    }
    if (mp_settings.gc_interval_idx >= MP_GC_INTERVAL_COUNT) {
        mp_settings.gc_interval_idx = 0;
    }
    mp_settings.ble_enabled = mp_settings.ble_enabled ? 1 : 0;
    mp_settings.epd_partial_enabled = mp_settings.epd_partial_enabled ? 1 : 0;
    mp_settings.backlight_level %= MP_BACKLIGHT_LEVEL_COUNT;
    mp_settings.read_dir =
        (mp_settings.read_dir == MP_READ_DIR_PORTRAIT)
            ? MP_READ_DIR_PORTRAIT
            : MP_READ_DIR_LANDSCAPE;
    mp_settings.lock_display = MP_LOCK_DISP_IMAGE;
    if (mp_settings.read_font_px != 10u && mp_settings.read_font_px != 12u &&
        mp_settings.read_font_px != 14u && mp_settings.read_font_px != 16u) {
        mp_settings.read_font_px = 14u;
    }
    if (mp_settings.tts_speed > 5u) {
        mp_settings.tts_speed = 4u;
    }
    mp_tts_set_speed(mp_settings.tts_speed);
    mp_settings.clock_style %= MP_CLOCK_STYLE_COUNT;
    mp_settings.active_wp_slot %= MP_WP_SLOT_COUNT;
    mp_settings.vocab_mode = (mp_settings.vocab_mode == MP_VOCAB_MODE_CN2EN)
                                 ? MP_VOCAB_MODE_CN2EN
                                 : MP_VOCAB_MODE_EN2CN;
    load_lock_image();

    /* 开机应用周期页内合并 GC 阈值（默认每 10 次局刷自动合并全刷，关闭空闲突袭全刷）。 */
    display_set_gc((uint8_t)mp_gc_interval[mp_settings.gc_interval_idx], 0u);
    if (mp_ble_running()) {
        mp_ble_adv(mp_settings.ble_enabled);
    }

    mp_ble_set_time_cb(on_ble_time);
    mp_ble_set_conn_cb(on_ble_conn);

    if (!pw()->valid) {
        power_sample();               /* power_init 已完成首采时直接复用，立省 120 ms 冷启动耗时 */
    }
    const power_status_t *p = pw();
    s_last_charging = p->charging ? 1u : 0u;
    if (low_batt_triggered(p)) {
        low_batt_shutdown();
    }
    if (p->valid) {
        s_last_batt = p->percent;
        s_batt_valid = 1;
        if (mp_ble_running()) {
            mp_ble_publish_battery(p->percent, p->mv);
        }
    }

    rescan_books();
    mp_custom_rescan_media();
    if (!ok) {
        s_error_kind = ERR_STORAGE;
        mp_app_state.screen = MP_SCREEN_ERROR;
    } else if (s_woke_show_time) {
        s_woke_show_time = 0;
        load_lock_image();
        mp_app_state.screen = MP_SCREEN_LOCK;
        mp_app_state.lock_enter_ms = now_ms();
        mp_custom.lock_show_time = 1;
        uint32_t until = now_ms() + 5000u;
        mp_custom.lock_time_until_ms = until ? until : 1u;
        if (s_woke_timer) {
            s_woke_timer = 0;
            if (mp_settings.alarm_enabled &&
                mp_app_state.hour == mp_settings.alarm_hour &&
                mp_app_state.min == mp_settings.alarm_min) {
                s_woke_alarm = 1;
            }
        }
    } else if (s_woke_unlock) {
        s_woke_unlock = 0;
        if (s_rtc.magic == MP_RTC_MAGIC && s_rtc.locked_from_read &&
            book_open_slot(s_rtc.book_idx) == 0) {
            if (s_rtc.char_pos < mp_app_state.book_len &&
                s_rtc.char_pos != mp_app_state.char_pos) {
                mp_app_state.char_pos = s_rtc.char_pos;
                if (measure_page(mp_app_state.char_pos) != 0) {
                    mp_app_state.char_pos = 0;
                    (void)measure_page(0);
                }
            }
            mp_app_state.screen = MP_SCREEN_READ;
        }
    }

    uint32_t ready_now = now_ms();
    if (s_woke_charge) {
        s_woke_charge = 0;
        if (s_last_charging && mp_app_state.screen != MP_SCREEN_LOW_BATT) {
            mp_app_state.charge_popup = 1;
            uint32_t until = ready_now + MP_CHARGE_POPUP_MS;
            mp_app_state.charge_popup_until_ms = until ? until : 1u;
        }
    }
    s_booted = 1;
    mp_app_state.last_input_ms = ready_now;
    ble_touch(ready_now);
    s_stats_last_save_ms = ready_now;
    read_time_flush(ready_now);

    /* 第一帧优先投递给 display 任务：紧接着在墨水屏 1.3 s 物理全刷期间并行初始化背光（§10.2）。 */
    mark_dirty();
    scene_commit(1);

    bool rtc_had_bl = (s_rtc.magic == MP_RTC_MAGIC && s_rtc.has_backlight != 0u);
    mp_backlight_hint_present(rtc_had_bl);
    (void)mp_backlight_init(mp_settings.backlight_level);
    mp_app_state.has_backlight = (mp_backlight_supported() || rtc_had_bl) ? 1u : 0u;

    if (s_woke_alarm) {
        s_woke_alarm = 0;                      /* 由主循环 alarm_check 统一响铃 */
    }

    ESP_LOGI(TAG, "boot: books=%u storage=%u backlight=%u",
             (unsigned)s_done_n, (unsigned)ok,
             (unsigned)mp_app_state.has_backlight);
}

static void min_wait_until(uint32_t *best, uint32_t now, uint32_t deadline)
{
    int32_t rem = (int32_t)(deadline - now);
    uint32_t w = (rem <= 0) ? 0u : (uint32_t)rem;
    if (w < *best) {
        *best = w;
    }
}

/* 按下一个最近到期事件精确计算阻塞等待时间，无任何周期轮询。 */
static uint32_t app_next_wait_ms(uint32_t now)
{
    uint32_t wait = 60000u;

    if (mp_app_state.pending_ok) {
        min_wait_until(&wait, now,
                       mp_app_state.pending_ok_ms + MP_DCLICK_MS + 1u);
    }
    if (s_combo_holding && wait > MP_CLOCK_COMBO_POLL_MS) {
        wait = MP_CLOCK_COMBO_POLL_MS; /* ○+× 按住期间 50 ms 轮询：精确计时进入/退出 */
    }
    if (mp_app_state.pos_dirty) {
        min_wait_until(&wait, now,
                       mp_app_state.pos_dirty_ms + MP_POS_FLUSH_MS);
    }
    if (s_toast_text[0] && (int32_t)(now - s_toast_until_ms) >= 0) {
        s_toast_text[0] = '\0';
        if (!mp_app_state.uploading && !mp_app_state.debug_mode) {
            page_commit();
        }
    }

    if (mp_app_state.screen == MP_SCREEN_LOCK && mp_custom.lock_show_time &&
        mp_custom.lock_time_until_ms) {
        min_wait_until(&wait, now, mp_custom.lock_time_until_ms);
    }
    if (mp_app_state.screen == MP_SCREEN_TIME_DONE &&
        mp_app_state.time_done_until_ms) {
        min_wait_until(&wait, now, mp_app_state.time_done_until_ms);
    }
    if (s_status_pending) {
        min_wait_until(&wait, now, s_status_due_ms);
    }
    if (mp_app_state.debug_mode) {
        min_wait_until(&wait, now, mp_app_state.debug_until_ms);
    }
    if (s_toast_text[0] && (int32_t)(now - s_toast_until_ms) >= 0) {
        s_toast_text[0] = '\0';
        if (!mp_app_state.uploading && !mp_app_state.debug_mode) {
            page_commit();
        }
    }

    if (mp_app_state.screen == MP_SCREEN_LOCK && mp_custom.lock_show_time &&
        mp_custom.lock_time_until_ms &&
        (int32_t)(now - mp_custom.lock_time_until_ms) >= 0) {
        mp_custom.lock_show_time = 0;
        mp_custom.lock_time_until_ms = 0;
        page_commit();                /* 锁屏看时间超时，自动切回纯净壁纸 */
    }

    if (mp_app_state.screen == MP_SCREEN_LOCK && mp_app_state.lock_prompt &&
        mp_app_state.lock_prompt_until_ms) {
        min_wait_until(&wait, now, mp_app_state.lock_prompt_until_ms);
    }
    if (mp_app_state.charge_popup && mp_app_state.charge_popup_until_ms) {
        min_wait_until(&wait, now, mp_app_state.charge_popup_until_ms);
    }
    if (mp_app_state.uploading && wait > 500u) {
        wait = 500u;
    }
    if (mp_wifi_running() && wait > 500u) {
        wait = 500u;                 /* 保证 WiFi 空闲超时与 HTTP 桥接及时被 tick 检查 */
    }
    if ((mp_app_state.screen == MP_SCREEN_CLOCK ||
         (s_clock_hidden && mp_app_state.screen == MP_SCREEN_CLOCK_SETTING)) &&
        !mp_app_state.uploading && !mp_app_state.debug_mode) {
        uint32_t ux = 0;
        uint32_t ms = 0;
        uint32_t rem_ms;
        if (wall_time_get(&ux, &ms)) {
            rem_ms = (60u - (ux % 60u)) * 1000u - ms + 25u;
        } else {
            uint32_t elapsed_ms = (uint32_t)(now - mp_app_state.time_base_ms);
            uint32_t sec_mod =
                (mp_app_state.time_base_unix + elapsed_ms / 1000u) % 60u;
            uint32_t sub_ms = elapsed_ms % 1000u;
            rem_ms = (60u - sec_mod) * 1000u - sub_ms + 20u;
        }
        if (rem_ms < wait) {
            wait = rem_ms;
        }
    }
    if (!auto_lock_blocked()) {
        uint8_t idx = mp_settings.sleep_timeout_idx;
        if (idx >= MP_SLEEP_TIMEOUT_COUNT) {
            idx = MP_SLEEP_IDX_DEFAULT;
        }
        uint32_t timeout_ms = (uint32_t)mp_sleep_timeout_s[idx] * 1000u;
        min_wait_until(&wait, now, mp_app_state.last_input_ms + timeout_ms);
    }
    if (mp_settings.ble_enabled && !mp_app_state.uploading) {
        min_wait_until(&wait, now,
                       mp_app_state.ble_active_ms + MP_BLE_IDLE_OFF_MS);
        if (mp_app_state.screen == MP_SCREEN_LOCK) {
            uint32_t d_lock = mp_app_state.lock_enter_ms + MP_BLE_LOCK_OFF_MS;
            uint32_t d_ble = mp_app_state.ble_active_ms + MP_BLE_LOCK_OFF_MS;
            uint32_t d = (int32_t)(d_lock - d_ble) >= 0 ? d_lock : d_ble;
            min_wait_until(&wait, now, d);
        }
    }
    if (mp_app_state.screen == MP_SCREEN_LOCK && s_lock_ok_down) {
        min_wait_until(&wait, now, s_lock_ok_down_ms + MP_LOCK_UNLOCK_MS);
        if (wait > 40u) {
            wait = 40u;
        }
    }
    if (mp_app_state.screen == MP_SCREEN_LOCK && !mp_app_state.lock_prompt &&
        !mp_app_state.charge_popup && !s_lock_ok_down &&
        !mp_app_state.uploading && !mp_app_state.debug_mode &&
        !mp_settings.ble_enabled && !mp_ble_running() && !mp_ble_connected() &&
        !mp_wifi_running()) {
        if (mp_app_state.ble_off_ms != 0) {
            min_wait_until(&wait, now,
                           mp_app_state.ble_off_ms + MP_LOCK_SLEEP_AFTER_BLE_MS);
        } else {
            min_wait_until(&wait, now,
                           mp_app_state.lock_enter_ms + MP_LOCK_SLEEP_GRACE_MS);
        }
    }

    if (wait > 0u && wait < 10u) {
        wait = 10u;
    }
    return wait;
}

void mp_app_run(void)
{
    s_app_task = xTaskGetCurrentTaskHandle();
    mp_app_state.last_input_ms = now_ms();

    bool guard_healthy = false;

    for (;;) {
        mp_ble_req_t r;

        /* 0) 执行 WiFi HTTP 任务投递过来的 SD 写入作业（保持 mp_store 单任务访问）。 */
        mp_wifi_poll();
        mp_net_poll();
        mp_chess_link_poll();

        /* 1) 先抽干 BLE 队列（§7.4 的流控：上传期间不重绘）。 */
        while (mp_ble_req_get(&r, 0)) {
            mp_app_ble_req(&r);
        }

        /* 2) 抽干全部待处理按键事件。 */
        key_event_t ev;
        while (input_get(&ev, 0)) {
            mp_app_key(ev.id, ev.type, now_ms());
        }

        /* 3) 统一点验定时事件（到期 OK 单击 / 走时 / 采样 / 自动锁屏 / 关蓝牙 / 深睡）。 */
        uint32_t now = now_ms();
        mp_app_tick(now);

        /* 4) 有脏标志才补一帧（正常路径都由 commit 立即画）。 */
        if (s_dirty && !mp_app_state.uploading && !mp_app_state.debug_mode) {
            if (render() == 0) {
                display_post(s_fb, DISPLAY_MODE_AUTO);
            }
        }

        /* 朗读：当前页合成完 -> 立刻无缝衔接下一页（环里尾音还在播，锁屏时后台推进）；
         * 合成失败 -> 停止并提示原因，不再“提示开始朗读但没声音”。 */
        if (s_tts_read) {
            char ferr[48];
            if (mp_tts_take_failure(ferr, sizeof(ferr))) {
                s_tts_read = false;
                mp_tts_stop();
                tts_toast(ferr);
            } else if (mp_tts_take_page_synth_done()) {
                tts_page_done();
            }
        }
        (void)mp_tts_take_playback_finished();

        /* 第一轮完整走完（BLE 队列/按键/tick/补帧）即认定启动健康，清零保险计数。 */
        if (!guard_healthy) {
            guard_healthy = true;
            mp_guard_mark_healthy();
        }

        /* 5) 事件驱动休眠直到下一个定时边界，或被按键/BLE 唤醒通知打断。 */
        uint32_t wait_ms = app_next_wait_ms(now_ms());
        if (s_tts_read && wait_ms > 60u) {
            wait_ms = 60u;             /* 朗读中 60 ms 轮询合成完成/失败，翻页紧跟朗读 */
        }
        if (wait_ms > 0u) {
            TickType_t ticks = pdMS_TO_TICKS(wait_ms);
            if (ticks == 0) {
                ticks = 1;
            }
            (void)ulTaskNotifyTake(pdTRUE, ticks);
        }
    }
}

uint8_t mp_app_dirty(void)
{
    return s_dirty;
}
