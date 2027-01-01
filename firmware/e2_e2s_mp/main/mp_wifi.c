/* mp_wifi.c — 按需 WiFi SoftAP + HTTP 上传通道。
 *
 * 设计要点：
 *   - 默认不启动；App 通过 BLE 0x6D 请求开启后才拉起 AP + HTTPD，空闲 3 分钟自动关闭。
 *   - HTTP 处理任务只做网络收包；所有 SD/mp_store 写入都通过 wifi_call() 投递给
 *     app 任务（mp_wifi_poll()），保持 mp_store 单任务访问约束。
 *   - 锁屏时拒绝所有写入（begin 阶段返回 MP_ST_LOCKED，HTTP 423）。
 *   - 不改变屏幕 UI；上传状态复用 mp_app_state.uploading。
 */
#include "mp_wifi.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_err.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "esp_wifi_default.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#ifdef CONFIG_PM_ENABLE
#include "esp_pm.h"
#endif

#include "mp_app.h"
#include "mp_ble.h"
#include "mp_chess_net.h"
#include "mp_store.h"
#include "mp_ltvox.h"
#include "rc_common.h"

static const char *TAG = "mp_wifi";

#define MP_WIFI_JOBS 4

typedef struct {
    volatile bool in_use;
    volatile bool abandoned;
    int (*fn)(void *);
    void *arg;
    volatile int rc;
    SemaphoreHandle_t done;
} wifi_job_t;

static wifi_job_t s_jobs[MP_WIFI_JOBS];
static QueueHandle_t s_job_q;
static volatile bool s_running;
static volatile bool s_stopping;
static volatile uint32_t s_last_activity_ms;
static void (*s_wake_cb)(void);

static bool s_netif_inited;
static esp_netif_t *s_ap_netif;
static httpd_handle_t s_httpd;

#ifdef CONFIG_PM_ENABLE
static esp_pm_lock_handle_t s_pm_cpu;
static esp_pm_lock_handle_t s_pm_ls;
static bool s_pm_held;
#endif

/* ------------------------------------------------------------------ *
 * 电源锁（WiFi 会话期间锁 CPU 240 MHz + 禁止轻睡，关闭后立即释放）
 * ------------------------------------------------------------------ */
static void wifi_pm_acquire(void)
{
#ifdef CONFIG_PM_ENABLE
    if (s_pm_cpu == NULL) {
        (void)esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "mp_wifi_cpu", &s_pm_cpu);
    }
    if (s_pm_ls == NULL) {
        (void)esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "mp_wifi_ls", &s_pm_ls);
    }
    if (!s_pm_held) {
        if (s_pm_cpu != NULL) (void)esp_pm_lock_acquire(s_pm_cpu);
        if (s_pm_ls != NULL) (void)esp_pm_lock_acquire(s_pm_ls);
        s_pm_held = true;
    }
#endif
}

static void wifi_pm_release(void)
{
#ifdef CONFIG_PM_ENABLE
    if (!s_pm_held) return;
    s_pm_held = false;
    if (s_pm_ls != NULL) (void)esp_pm_lock_release(s_pm_ls);
    if (s_pm_cpu != NULL) (void)esp_pm_lock_release(s_pm_cpu);
#endif
}

/* ------------------------------------------------------------------ *
 * app 任务桥接：HTTP 任务投递任务，app 任务执行并回信号
 * ------------------------------------------------------------------ */
void mp_wifi_set_wake_cb(void (*cb)(void))
{
    s_wake_cb = cb;
}

void mp_wifi_poll(void)
{
    if (s_job_q == NULL) {
        return;
    }
    uint8_t qi = 0;
    while (xQueueReceive(s_job_q, &qi, 0) == pdTRUE) {
        if (qi >= MP_WIFI_JOBS) continue;
        wifi_job_t *j = &s_jobs[qi];
        if (!j->in_use) continue;
        if (j->abandoned || !s_running) {
            j->in_use = false;
            continue;
        }
        j->rc = j->fn(j->arg);
        if (j->abandoned) {
            j->in_use = false;
        } else {
            xSemaphoreGive(j->done);
        }
    }
}

static int wifi_call(int (*fn)(void *), void *arg, uint32_t timeout_ms)
{
    if (!s_running || s_stopping || s_job_q == NULL) {
        return MP_ST_FAIL;
    }
    int idx = -1;
    for (int i = 0; i < MP_WIFI_JOBS; i++) {
        if (!s_jobs[i].in_use) {
            idx = i;
            break;
        }
    }
    if (idx < 0) {
        return MP_ST_BUSY;
    }
    wifi_job_t *j = &s_jobs[idx];
    j->in_use = true;
    j->abandoned = false;
    j->fn = fn;
    j->arg = arg;
    j->rc = MP_ST_FAIL;
    (void)xSemaphoreTake(j->done, 0);

    uint8_t qi = (uint8_t)idx;
    if (xQueueSend(s_job_q, &qi, pdMS_TO_TICKS(100)) != pdPASS) {
        j->in_use = false;
        return MP_ST_BUSY;
    }
    if (s_wake_cb != NULL) {
        s_wake_cb();
    }
    if (xSemaphoreTake(j->done, pdMS_TO_TICKS(timeout_ms)) == pdTRUE) {
        int rc = j->rc;
        j->in_use = false;
        return rc;
    }
    j->abandoned = true;
    if (xSemaphoreTake(j->done, 0) == pdTRUE) {
        int rc = j->rc;
        j->in_use = false;
        return rc;
    }
    return MP_ST_BUSY;
}

/* ------------------------------------------------------------------ *
 * HTTP 小工具
 * ------------------------------------------------------------------ */
static void wifi_touch(void)
{
    s_last_activity_ms = rc_now_ms();
}

static int64_t req_content_length(httpd_req_t *req)
{
    char buf[20];
    size_t len = httpd_req_get_hdr_value_len(req, "Content-Length");
    if (len == 0 || len >= sizeof(buf)) {
        return -1;
    }
    if (httpd_req_get_hdr_value_str(req, "Content-Length", buf, sizeof(buf)) != ESP_OK) {
        return -1;
    }
    return strtoll(buf, NULL, 10);
}

static bool query_param(httpd_req_t *req, const char *key, char *out, size_t cap)
{
    size_t qlen = httpd_req_get_url_query_len(req);
    if (qlen == 0 || qlen >= 512 || cap == 0) {
        return false;
    }
    char q[512];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK) {
        return false;
    }
    char raw[256];
    if (httpd_query_key_value(q, key, raw, sizeof(raw)) != ESP_OK) {
        return false;
    }
    size_t o = 0;
    for (size_t i = 0; raw[i] != '\0' && o + 1 < cap; i++) {
        if (raw[i] == '%' && raw[i + 1] != '\0' && raw[i + 2] != '\0') {
            char hex[3] = {raw[i + 1], raw[i + 2], '\0'};
            out[o++] = (char)strtol(hex, NULL, 16);
            i += 2;
        } else if (raw[i] == '+') {
            out[o++] = ' ';
        } else {
            out[o++] = raw[i];
        }
    }
    out[o] = '\0';
    return true;
}

static const char *http_for_st(int st)
{
    switch (st) {
    case MP_ST_OK: return "200 OK";
    case MP_ST_LOCKED: return "423 Locked";
    case MP_ST_BUSY: return "409 Conflict";
    case MP_ST_NO_SPACE: return "507 Insufficient Storage";
    case MP_ST_SLOTS_FULL: return "507 Insufficient Storage";
    case MP_ST_BAD_PARAM: return "400 Bad Request";
    default: return "500 Internal Server Error";
    }
}

static esp_err_t send_result(httpd_req_t *req, int st, uint32_t bytes, bool ok)
{
    char body[128];
    snprintf(body, sizeof(body), "{\"ok\":%s,\"st\":%d,\"bytes\":%u}",
             ok ? "true" : "false", st, (unsigned)bytes);
    httpd_resp_set_status(req, ok ? "200 OK" : http_for_st(st));
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
}

/* ------------------------------------------------------------------ *
 * app 任务侧作业包装
 * ------------------------------------------------------------------ */
typedef struct {
    const uint8_t *data;
    size_t len;
} write_arg_t;

typedef struct {
    char *out;
    size_t cap;
} buf_arg_t;

typedef struct {
    uint32_t unix_s;
    uint16_t year;
    uint8_t month;
    uint8_t day;
    uint8_t week;
} time_arg_t;

static int job_begin(void *arg) { return mp_app_wifi_up_begin((const mp_wifi_up_desc_t *)arg); }
static int job_write(void *arg)
{
    write_arg_t *w = (write_arg_t *)arg;
    return mp_app_wifi_up_write(w->data, w->len);
}
static int job_end(void *arg) { (void)arg; return mp_app_wifi_up_end(); }
static int job_abort(void *arg) { (void)arg; mp_app_wifi_up_abort(); return MP_ST_OK; }
static int job_status(void *arg)
{
    buf_arg_t *b = (buf_arg_t *)arg;
    return mp_app_wifi_status(b->out, b->cap);
}
static int job_books(void *arg)
{
    buf_arg_t *b = (buf_arg_t *)arg;
    return mp_app_wifi_books(b->out, b->cap);
}
static int job_time(void *arg)
{
    time_arg_t *t = (time_arg_t *)arg;
    return mp_app_wifi_set_time(t->unix_s, t->year, t->month, t->day, t->week);
}

/* ------------------------------------------------------------------ *
 * HTTP 处理函数
 * ------------------------------------------------------------------ */
static esp_err_t h_root(httpd_req_t *req)
{
    wifi_touch();
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_send(req, "MPP_E2S WiFi upload ready\n", HTTPD_RESP_USE_STRLEN);
}

static esp_err_t h_status(httpd_req_t *req)
{
    wifi_touch();
    char *out = (char *)malloc(512);
    if (out == NULL) {
        return send_result(req, MP_ST_FAIL, 0, false);
    }
    buf_arg_t b = {out, 512};
    int rc = wifi_call(job_status, &b, 5000);
    if (rc != 0) {
        free(out);
        return send_result(req, rc, 0, false);
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_send(req, out, HTTPD_RESP_USE_STRLEN);
    free(out);
    return err;
}

static esp_err_t h_books(httpd_req_t *req)
{
    wifi_touch();
    char *out = (char *)malloc(4096);
    if (out == NULL) {
        return send_result(req, MP_ST_FAIL, 0, false);
    }
    buf_arg_t b = {out, 4096};
    int rc = wifi_call(job_books, &b, 5000);
    if (rc != 0) {
        free(out);
        return send_result(req, rc, 0, false);
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_send(req, out, HTTPD_RESP_USE_STRLEN);
    free(out);
    return err;
}

static esp_err_t h_time(httpd_req_t *req)
{
    wifi_touch();
    char v[24];
    time_arg_t t;
    memset(&t, 0, sizeof(t));
    if (!query_param(req, "unix", v, sizeof(v))) {
        return send_result(req, MP_ST_BAD_PARAM, 0, false);
    }
    t.unix_s = (uint32_t)strtoul(v, NULL, 10);
    if (query_param(req, "year", v, sizeof(v))) t.year = (uint16_t)strtoul(v, NULL, 10);
    if (query_param(req, "month", v, sizeof(v))) t.month = (uint8_t)strtoul(v, NULL, 10);
    if (query_param(req, "day", v, sizeof(v))) t.day = (uint8_t)strtoul(v, NULL, 10);
    if (query_param(req, "week", v, sizeof(v))) t.week = (uint8_t)strtoul(v, NULL, 10);
    int rc = wifi_call(job_time, &t, 5000);
    return send_result(req, rc, 0, rc == MP_ST_OK);
}

static esp_err_t handle_upload(httpd_req_t *req, uint8_t type)
{
    wifi_touch();
    mp_wifi_up_desc_t desc;
    memset(&desc, 0, sizeof(desc));
    desc.type = type;

    int64_t clen = req_content_length(req);
    if (clen <= 0) {
        return send_result(req, MP_ST_BAD_PARAM, 0, false);
    }
    if (clen > 16 * 1024 * 1024) {
        return send_result(req, MP_ST_BAD_PARAM, 0, false);
    }
    desc.total = (uint32_t)clen;

    if (type == 0) {
        char title[96];
        if (!query_param(req, "title", title, sizeof(title))) {
            return send_result(req, MP_ST_BAD_PARAM, 0, false);
        }
        size_t tl = strlen(title);
        if (tl < 2) {
            return send_result(req, MP_ST_BAD_PARAM, 0, false);
        }
        if (tl > MP_TITLE_MAX) tl = MP_TITLE_MAX;
        memcpy(desc.name, title, tl);
        desc.name[tl] = '\0';
        char encs[16];
        desc.enc = (query_param(req, "enc", encs, sizeof(encs)) &&
                    strcmp(encs, "gb2312") == 0) ? 1 : 0;
    } else if (type == 1) {
        if (clen != (int64_t)MP_BLE_FONT_BYTES) {
            return send_result(req, MP_ST_BAD_PARAM, 0, false);
        }
    } else if (type == 2) {
        if (clen != (int64_t)MP_BLE_LOCK_BYTES) {
            return send_result(req, MP_ST_BAD_PARAM, 0, false);
        }
        char slots[8];
        if (query_param(req, "slot", slots, sizeof(slots))) {
            desc.dir_id = (uint8_t)(strtoul(slots, NULL, 10) % MP_WP_SLOT_COUNT);
        }
    } else if (type == 3) {
        char dirs[24];
        char name[96];
        if (!query_param(req, "dir", dirs, sizeof(dirs)) ||
            !query_param(req, "name", name, sizeof(name)) || name[0] == '\0') {
            return send_result(req, MP_ST_BAD_PARAM, 0, false);
        }
        int dir_id = -1;
        if (strcmp(dirs, "music") == 0 || strcmp(dirs, "0") == 0) dir_id = 0;
        else if (strcmp(dirs, "vocab") == 0 || strcmp(dirs, "1") == 0) dir_id = 1;
        else if (strcmp(dirs, "vocab_audio") == 0 || strcmp(dirs, "2") == 0) dir_id = 2;
        else if (strcmp(dirs, "tts") == 0 || strcmp(dirs, "3") == 0) dir_id = 3;
        if (dir_id < 0) {
            return send_result(req, MP_ST_BAD_PARAM, 0, false);
        }
        size_t nl = strlen(name);
        if (nl > 48) nl = 48;
        memcpy(desc.name, name, nl);
        desc.name[nl] = '\0';
        desc.dir_id = (uint8_t)dir_id;
    } else {
        return send_result(req, MP_ST_BAD_PARAM, 0, false);
    }

    int rc = wifi_call(job_begin, &desc, 15000);
    if (rc != MP_ST_OK) {
        return send_result(req, rc, 0, false);
    }

    uint8_t *buf = (uint8_t *)malloc(4096);
    if (buf == NULL) {
        (void)wifi_call(job_abort, NULL, 15000);
        return send_result(req, MP_ST_FAIL, 0, false);
    }

    uint32_t remaining = desc.total;
    bool ok = true;
    int recv_timeouts = 0;
    while (remaining > 0u) {
        size_t want = remaining < 4096u ? remaining : 4096u;
        int n = httpd_req_recv(req, (char *)buf, want);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++recv_timeouts > 15) {
                ok = false;
                break;
            }
            continue;
        }
        if (n <= 0) {
            ok = false;
            break;
        }
        recv_timeouts = 0;
        wifi_touch();
        write_arg_t wa = {buf, (size_t)n};
        int wrc = wifi_call(job_write, &wa, 30000);
        if (wrc != MP_ST_OK) {
            rc = wrc;
            ok = false;
            break;
        }
        remaining -= (uint32_t)n;
    }
    free(buf);

    if (!ok) {
        (void)wifi_call(job_abort, NULL, 15000);
        return send_result(req, rc != MP_ST_OK ? rc : MP_ST_FAIL,
                           desc.total - remaining, false);
    }
    int end_rc = wifi_call(job_end, NULL, 60000);
    return send_result(req, end_rc, desc.total, end_rc == MP_ST_OK);
}

static esp_err_t h_book(httpd_req_t *req) { return handle_upload(req, 0); }
static esp_err_t h_font(httpd_req_t *req) { return handle_upload(req, 1); }
static esp_err_t h_lock(httpd_req_t *req) { return handle_upload(req, 2); }
static esp_err_t h_media(httpd_req_t *req) { return handle_upload(req, 3); }

static const httpd_uri_t s_uris[] = {
    { .uri = "/",            .method = HTTP_GET,  .handler = h_root },
    { .uri = "/api/status*", .method = HTTP_GET,  .handler = h_status },
    { .uri = "/api/books*",  .method = HTTP_GET,  .handler = h_books },
    { .uri = "/api/time*",   .method = HTTP_POST, .handler = h_time },
    { .uri = "/api/book*",   .method = HTTP_POST, .handler = h_book },
    { .uri = "/api/font*",   .method = HTTP_POST, .handler = h_font },
    { .uri = "/api/lock*",   .method = HTTP_POST, .handler = h_lock },
    { .uri = "/api/media*",  .method = HTTP_POST, .handler = h_media },
};

/* ------------------------------------------------------------------ *
 * 启停
 * ------------------------------------------------------------------ */
bool mp_wifi_running(void)
{
    return s_running;
}

int mp_wifi_start(void)
{
    if (s_running) {
        return 0;
    }
    if (mp_chess_link_busy()) {
        return -1;
    }
    if (s_job_q == NULL) {
        s_job_q = xQueueCreate(8, sizeof(uint8_t));
        if (s_job_q == NULL) {
            ESP_LOGE(TAG, "job queue alloc failed");
            return -1;
        }
    }
    for (int i = 0; i < MP_WIFI_JOBS; i++) {
        if (s_jobs[i].done == NULL) {
            s_jobs[i].done = xSemaphoreCreateBinary();
            if (s_jobs[i].done == NULL) {
                ESP_LOGE(TAG, "job sem alloc failed");
                return -1;
            }
        }
    }

    if (!s_netif_inited) {
        esp_err_t e = esp_netif_init();
        if (e != ESP_OK) {
            ESP_LOGE(TAG, "esp_netif_init: %s", esp_err_to_name(e));
            return -1;
        }
        e = esp_event_loop_create_default();
        if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) {
            ESP_LOGE(TAG, "event loop: %s", esp_err_to_name(e));
            return -1;
        }
        s_netif_inited = true;
    }
    if (s_ap_netif == NULL) {
        s_ap_netif = esp_netif_create_default_wifi_ap();
        if (s_ap_netif == NULL) {
            ESP_LOGE(TAG, "create AP netif failed");
            return -1;
        }
    }

    wifi_init_config_t icfg = WIFI_INIT_CONFIG_DEFAULT();
    esp_err_t e = esp_wifi_init(&icfg);
    if (e != ESP_OK) {
        /* 堆可能被 TTS 引擎工作区（约 91 KB）占住：先还回去再重试一次。 */
        ESP_LOGW(TAG, "esp_wifi_init failed (%s), dropping ltvox arena and retrying",
                 esp_err_to_name(e));
        mp_ltvox_drop_arena();
        e = esp_wifi_init(&icfg);
        if (e != ESP_OK) {
            ESP_LOGE(TAG, "esp_wifi_init retry: %s", esp_err_to_name(e));
            return -1;
        }
    }

    wifi_config_t wc;
    memset(&wc, 0, sizeof(wc));
    memcpy(wc.ap.ssid, MP_WIFI_SSID, strlen(MP_WIFI_SSID));
    wc.ap.ssid_len = (uint8_t)strlen(MP_WIFI_SSID);
    wc.ap.channel = 1;
    wc.ap.max_connection = 2;
    wc.ap.authmode = WIFI_AUTH_WPA2_PSK;
    memcpy(wc.ap.password, MP_WIFI_PASS, strlen(MP_WIFI_PASS));
    wc.ap.pmf_cfg.required = false;

    e = esp_wifi_set_mode(WIFI_MODE_AP);
    if (e == ESP_OK) e = esp_wifi_set_config(WIFI_IF_AP, &wc);
    if (e == ESP_OK) e = esp_wifi_set_ps(WIFI_PS_NONE);
    if (e == ESP_OK) e = esp_wifi_start();
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "wifi AP start: %s", esp_err_to_name(e));
        (void)esp_wifi_stop();
        (void)esp_wifi_deinit();
        return -1;
    }

    httpd_config_t hcfg = HTTPD_DEFAULT_CONFIG();
    hcfg.server_port = MP_WIFI_PORT;
    hcfg.max_uri_handlers = (uint16_t)(sizeof(s_uris) / sizeof(s_uris[0]) + 2);
    hcfg.max_open_sockets = 2;
    hcfg.stack_size = 8192;
    hcfg.lru_purge_enable = true;
    hcfg.recv_wait_timeout = 2;
    hcfg.send_wait_timeout = 5;
    hcfg.uri_match_fn = httpd_uri_match_wildcard;
    e = httpd_start(&s_httpd, &hcfg);
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start: %s", esp_err_to_name(e));
        s_httpd = NULL;
        (void)esp_wifi_stop();
        (void)esp_wifi_deinit();
        return -1;
    }
    for (size_t i = 0; i < sizeof(s_uris) / sizeof(s_uris[0]); i++) {
        esp_err_t r = httpd_register_uri_handler(s_httpd, &s_uris[i]);
        if (r != ESP_OK) {
            ESP_LOGW(TAG, "register %s failed: %s", s_uris[i].uri, esp_err_to_name(r));
        }
    }

    wifi_pm_acquire();
    s_stopping = false;
    s_running = true;
    s_last_activity_ms = rc_now_ms();
    ESP_LOGI(TAG, "SoftAP started ssid=%s port=%d", MP_WIFI_SSID, MP_WIFI_PORT);
    return 0;
}

void mp_wifi_stop(void)
{
    if (!s_running && s_httpd == NULL) {
        return;
    }
    s_running = false;
    s_stopping = true;

    /* 先把 app 任务队列里的作业跑完，让等待中的 HTTP 处理函数尽快退出。 */
    for (int i = 0; i < 300; i++) {
        mp_wifi_poll();
        bool busy = false;
        for (int k = 0; k < MP_WIFI_JOBS; k++) {
            if (s_jobs[k].in_use) {
                busy = true;
                break;
            }
        }
        if (!busy) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    if (s_httpd != NULL) {
        (void)httpd_stop(s_httpd);
        s_httpd = NULL;
    }
    (void)esp_wifi_stop();
    (void)esp_wifi_deinit();
    if (s_ap_netif != NULL) {
        esp_netif_destroy_default_wifi(s_ap_netif);
        s_ap_netif = NULL;
    }
    mp_app_wifi_up_abort();   /* 仅 app 任务调用 mp_wifi_stop */
    wifi_pm_release();
    s_stopping = false;
    s_last_activity_ms = 0;
    ESP_LOGI(TAG, "SoftAP stopped");
}

void mp_wifi_tick(uint32_t now_ms)
{
    if (!s_running) {
        return;
    }
    if ((uint32_t)(now_ms - s_last_activity_ms) >= MP_WIFI_IDLE_TIMEOUT_MS) {
        ESP_LOGI(TAG, "wifi idle timeout, stopping AP");
        mp_wifi_stop();
    }
}

void mp_wifi_ble_ctrl(const mp_ble_req_t *req)
{
    uint8_t cmd = (req != NULL && req->len >= 1) ? req->data[0] : 0u;
    uint8_t st = MP_ST_OK;

    if (cmd == 1u) {
        if (mp_app_state.screen == MP_SCREEN_LOCK) {
            st = MP_ST_LOCKED;
        } else if (mp_wifi_start() == 0) {
            st = MP_ST_OK;
        } else {
            st = MP_ST_FAIL;
        }
    } else if (cmd == 2u) {
        mp_wifi_stop();
    }

    uint8_t resp[96];
    size_t pos = 0;
    resp[pos++] = MP_WIFI_OP_CTRL;
    resp[pos++] = st;
    resp[pos++] = s_running ? 1u : 0u;
    resp[pos++] = MP_WIFI_IP0;
    resp[pos++] = MP_WIFI_IP1;
    resp[pos++] = MP_WIFI_IP2;
    resp[pos++] = MP_WIFI_IP3;
    resp[pos++] = (uint8_t)((MP_WIFI_PORT >> 8) & 0xFF);
    resp[pos++] = (uint8_t)(MP_WIFI_PORT & 0xFF);
    size_t sl = strlen(MP_WIFI_SSID);
    resp[pos++] = (uint8_t)sl;
    memcpy(resp + pos, MP_WIFI_SSID, sl);
    pos += sl;
    size_t pl = strlen(MP_WIFI_PASS);
    resp[pos++] = (uint8_t)pl;
    memcpy(resp + pos, MP_WIFI_PASS, pl);
    pos += pl;
    (void)mp_ble_notify(resp, (uint16_t)pos);
}
