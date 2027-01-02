/* mp_net.c — WiFi STA 联网自动对时（SNTP）与天气获取（Open-Meteo HTTP）。 */
#include "mp_net.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "esp_err.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "esp_wifi_default.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"

#include "mp_app.h"
#include "mp_ble.h"
#include "mp_chess_net.h"
#include "mp_extra.h"
#include "mp_ltvox.h"
#include "mp_wifi.h"
#include "rc_common.h"

static const char *TAG = "mp_net";

#define NET_CFG_PATH "/sdcard/mp/wifi.txt"
#define NET_HTTP_BUF 1536
#define NET_NTP_PORT 123

typedef struct {
    char ssid[33];
    char pass[65];
    char city[24];
    float lat;
    float lon;
    int8_t tz;
} net_cfg_t;

typedef struct {
    uint8_t time_ok;
    uint8_t weather_ok;
    uint32_t local_unix;
    int16_t temp;
    int16_t tmax;
    int16_t tmin;
    int16_t code;
} net_result_t;

static net_cfg_t s_cfg;
static net_result_t s_res;
static volatile uint8_t s_busy;
static volatile uint8_t s_pending;
static volatile uint8_t s_result_ready;
static volatile uint8_t s_state;       /* 见 net_status_text() */
static uint32_t s_last_req_ms;
static uint8_t s_boot_done;
static uint8_t s_boot_sync_done;
static uint32_t s_boot_ms;

static EventGroupHandle_t s_ev;
static volatile int s_disconn;
static volatile int s_disc_reason;
static volatile uint8_t s_launch;
static uint32_t s_launch_ms;

static const char *net_status_text(void)
{
    switch (s_state) {
    case 1: return "正在连接 WiFi...";
    case 2: return "正在获取时间与天气...";
    case 3: return "已通过 WiFi 更新";
    case 4: return "联网失败，请检查 WiFi 配置";
    case 5: return "时间已同步 · 天气获取失败";
    case 6: return "天气已更新 · 时间同步失败";
    case 7: return "WiFi 密码错误，请重新填写";
    case 8: return "未找到 WiFi（仅支持 2.4GHz）";
    case 9: return "内存不足，联网初始化失败";
    case 0: return "未配置 WiFi（网页客户端设置）";
    default: return "";
    }
}

const char *mp_net_status_text(void)
{
    return net_status_text();
}

bool mp_net_busy(void)
{
    return s_busy || s_pending || s_launch;
}

/* ------------------------------------------------------------------ *
 * 配置解析与落盘（app 任务上下文）
 * ------------------------------------------------------------------ */
static void utf8_trim(char *s)
{
    size_t n = strlen(s);
    while (n > 0u && (s[n - 1] == ' ' || s[n - 1] == '\t' ||
                      s[n - 1] == '\r' || s[n - 1] == '\n')) {
        s[--n] = '\0';
    }
}

static void copy_field(char *dst, size_t cap, const char *src)
{
    if (cap == 0u) return;
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1u;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static int parse_config(const char *buf, net_cfg_t *c)
{
    memset(c, 0, sizeof(*c));
    c->lat = 39.9042f;
    c->lon = 116.4074f;
    c->tz = 8;
    copy_field(c->city, sizeof(c->city), "北京");

    const char *p = buf;
    while (*p) {
        const char *e = strchr(p, '\n');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        while (len > 0u && (p[len - 1] == '\r' || p[len - 1] == ' ')) {
            len--;
        }
        const char *eq = (const char *)memchr(p, '=', len);
        if (eq) {
            size_t klen = (size_t)(eq - p);
            const char *v = eq + 1;
            size_t vlen = len - klen - 1u;
            char tmp[80];
            size_t n = vlen < sizeof(tmp) - 1u ? vlen : sizeof(tmp) - 1u;
            memcpy(tmp, v, n);
            tmp[n] = '\0';
            if (klen == 4u && memcmp(p, "ssid", 4) == 0) {
                copy_field(c->ssid, sizeof(c->ssid), tmp);
            } else if (klen == 4u && memcmp(p, "pass", 4) == 0) {
                copy_field(c->pass, sizeof(c->pass), tmp);
            } else if (klen == 4u && memcmp(p, "city", 4) == 0) {
                if (tmp[0]) {
                    copy_field(c->city, sizeof(c->city), tmp);
                    utf8_trim(c->city);
                }
            } else if (klen == 3u && memcmp(p, "lat", 3) == 0) {
                double d = strtod(tmp, NULL);
                if (d >= -90.0 && d <= 90.0) c->lat = (float)d;
            } else if (klen == 3u && memcmp(p, "lon", 3) == 0) {
                double d = strtod(tmp, NULL);
                if (d >= -180.0 && d <= 180.0) c->lon = (float)d;
            } else if (klen == 2u && memcmp(p, "tz", 2) == 0) {
                int tz = atoi(tmp);
                if (tz >= -12 && tz <= 14) c->tz = (int8_t)tz;
            }
        }
        if (!e) break;
        p = e + 1;
    }
    return c->ssid[0] ? 0 : -1;
}

static int cfg_load(void)
{
    char *buf = (char *)malloc(257);
    if (!buf) return -1;
    FILE *f = fopen(NET_CFG_PATH, "rb");
    if (!f) {
        free(buf);
        return -1;
    }
    size_t n = fread(buf, 1, 256u, f);
    fclose(f);
    buf[n] = '\0';
    int rc = parse_config(buf, &s_cfg);
    free(buf);
    return rc;
}

int mp_net_save_config(const uint8_t *data, uint16_t len)
{
    if (!data || len == 0u) return -1;
    char *buf = (char *)malloc(257);
    net_cfg_t *tmp = (net_cfg_t *)malloc(sizeof(net_cfg_t));
    if (!buf || !tmp) {
        free(buf);
        free(tmp);
        return -1;
    }
    size_t n = len < 256u ? len : 256u;
    memcpy(buf, data, n);
    buf[n] = '\0';
    if (parse_config(buf, tmp) != 0) {
        free(buf);
        free(tmp);
        return -1;
    }

    (void)mkdir("/sdcard/mp", 0775);
    FILE *f = fopen(NET_CFG_PATH, "wb");
    if (!f) {
        free(buf);
        free(tmp);
        return -1;
    }
    (void)fwrite(buf, 1, n, f);
    fclose(f);
    s_cfg = *tmp;
    free(buf);
    free(tmp);
    mp_net_request_sync(true);
    return 0;
}

/* ------------------------------------------------------------------ *
 * 网络任务
 * ------------------------------------------------------------------ */
static void net_ev(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)data;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        (void)esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *d =
            (const wifi_event_sta_disconnected_t *)data;
        if (d) s_disc_reason = d->reason;
        s_disconn++;
        if (s_disconn <= 3) {
            (void)esp_wifi_connect();
        } else if (s_ev) {
            xEventGroupSetBits(s_ev, 2u);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        if (s_ev) xEventGroupSetBits(s_ev, 1u);
    }
}

static int ntp_query(const char *host, uint32_t *utc_out)
{
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    struct addrinfo *res = NULL;
    char port[8];
    snprintf(port, sizeof(port), "%d", NET_NTP_PORT);
    if (getaddrinfo(host, port, &hints, &res) != 0 || !res) return -1;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        freeaddrinfo(res);
        return -1;
    }
    uint8_t pkt[48];
    memset(pkt, 0, sizeof(pkt));
    pkt[0] = 0x1Bu;                       /* LI=0 VN=3 Mode=3 */
    (void)sendto(fd, pkt, sizeof(pkt), 0, res->ai_addr, res->ai_addrlen);
    uint8_t rbuf[48];
    int n = -1;
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(fd, &rfds);
    struct timeval tv;
    tv.tv_sec = 3;
    tv.tv_usec = 0;
    if (select(fd + 1, &rfds, NULL, NULL, &tv) > 0) {
        n = (int)recv(fd, rbuf, sizeof(rbuf), 0);
    }
    close(fd);
    freeaddrinfo(res);
    if (n < 48) return -1;
    uint32_t secs = ((uint32_t)rbuf[40] << 24) | ((uint32_t)rbuf[41] << 16) |
                    ((uint32_t)rbuf[42] << 8) | (uint32_t)rbuf[43];
    if (secs < 2208988800u) return -1;
    *utc_out = secs - 2208988800u;
    return 0;
}

static const char *weather_code_text(int code)
{
    if (code == 0) return "晴";
    if (code == 1 || code == 2) return "多云";
    if (code == 3) return "阴";
    if (code == 45 || code == 48) return "雾";
    if (code >= 51 && code <= 57) return "毛毛雨";
    if (code >= 61 && code <= 67) return "雨";
    if (code >= 71 && code <= 77) return "雪";
    if (code >= 80 && code <= 82) return "阵雨";
    if (code >= 85 && code <= 86) return "阵雪";
    if (code >= 95) return "雷雨";
    return "未知";
}

static int parse_weather(const char *body, int16_t *temp, int16_t *tmax,
                         int16_t *tmin, int16_t *code)
{
    const char *cur = strstr(body, "\"current\":");
    if (!cur) return -1;
    const char *pt = strstr(cur, "\"temperature_2m\":");
    const char *pc = strstr(cur, "\"weather_code\":");
    const char *day = strstr(body, "\"daily\":");
    if (!pt || !pc || !day) return -1;
    const char *pmx = strstr(day, "\"temperature_2m_max\":");
    const char *pmn = strstr(day, "\"temperature_2m_min\":");
    if (!pmx || !pmn) return -1;
    const char *bmx = strchr(pmx, '[');
    const char *bmn = strchr(pmn, '[');
    if (!bmx || !bmn) return -1;
    double t = strtod(pt + strlen("\"temperature_2m\":"), NULL);
    double c = strtod(pc + strlen("\"weather_code\":"), NULL);
    double mx = strtod(bmx + 1, NULL);
    double mn = strtod(bmn + 1, NULL);
    *temp = (int16_t)(t >= 0 ? t + 0.5 : t - 0.5);
    *tmax = (int16_t)(mx >= 0 ? mx + 0.5 : mx - 0.5);
    *tmin = (int16_t)(mn >= 0 ? mn + 0.5 : mn - 0.5);
    *code = (int16_t)c;
    return 0;
}

static int http_weather_once(const net_cfg_t *c, int16_t *temp, int16_t *tmax,
                             int16_t *tmin, int16_t *code)
{
    char *s_http = (char *)malloc(NET_HTTP_BUF);
    if (!s_http) return -1;
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo *res = NULL;
    if (getaddrinfo("api.open-meteo.com", "80", &hints, &res) != 0 || !res) {
        free(s_http);
        return -1;
    }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        freeaddrinfo(res);
        free(s_http);
        return -1;
    }
    int fl = fcntl(fd, F_GETFL, 0);
    (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    int rc = connect(fd, res->ai_addr, res->ai_addrlen);
    bool ok = (rc == 0);
    if (!ok && errno == EINPROGRESS) {
        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(fd, &wfds);
        struct timeval tv;
        tv.tv_sec = 10;
        tv.tv_usec = 0;
        if (select(fd + 1, NULL, &wfds, NULL, &tv) > 0) {
            int soerr = 0;
            socklen_t sl = sizeof(soerr);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl) == 0 && soerr == 0) {
                ok = true;
            }
        }
    }
    (void)fcntl(fd, F_SETFL, fl);
    freeaddrinfo(res);
    if (!ok) {
        close(fd);
        free(s_http);
        return -1;
    }

    char req[320];
    snprintf(req, sizeof(req),
             "GET /v1/forecast?latitude=%.4f&longitude=%.4f"
             "&current=temperature_2m,weather_code"
             "&daily=temperature_2m_max,temperature_2m_min"
             "&timezone=auto&forecast_days=1 HTTP/1.0\r\n"
             "Host: api.open-meteo.com\r\n"
             "User-Agent: MiaopaperE2\r\n"
             "Connection: close\r\n\r\n",
             (double)c->lat, (double)c->lon);
    size_t rl = strlen(req);
    size_t sent = 0;
    while (sent < rl) {
        ssize_t w = send(fd, req + sent, rl - sent, 0);
        if (w <= 0) {
            close(fd);
            free(s_http);
            return -1;
        }
        sent += (size_t)w;
    }

    size_t got = 0;
    while (got < NET_HTTP_BUF - 1u) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(fd, &rfds);
        struct timeval tv;
        tv.tv_sec = 10;
        tv.tv_usec = 0;
        int sr = select(fd + 1, &rfds, NULL, NULL, &tv);
        if (sr <= 0) break;
        ssize_t n = recv(fd, s_http + got, NET_HTTP_BUF - 1u - got, 0);
        if (n <= 0) break;
        got += (size_t)n;
    }
    close(fd);
    s_http[got] = '\0';
    int wrc = -1;
    const char *body = (got > 0u) ? strstr(s_http, "\r\n\r\n") : NULL;
    if (body && strstr(s_http, " 200 ") != NULL) {
        wrc = parse_weather(body + 4, temp, tmax, tmin, code);
    }
    free(s_http);
    return wrc;
}

/* 天气失败自动重试一次：路由器 DNS 偶发慢时第一次会超时。 */
static int http_weather(const net_cfg_t *c, int16_t *temp, int16_t *tmax,
                        int16_t *tmin, int16_t *code)
{
    int rc = http_weather_once(c, temp, tmax, tmin, code);
    if (rc != 0) {
        vTaskDelay(pdMS_TO_TICKS(500));
        rc = http_weather_once(c, temp, tmax, tmin, code);
    }
    return rc;
}

/* 上次成功连接的信道：存下来给快速扫描做起点，避免每次从信道 1 全扫一遍。 */
static int saved_channel_load(void)
{
    FILE *f = fopen("/sdcard/mp/wifi_ch.txt", "rb");
    if (!f) return 0;
    int ch = 0;
    if (fscanf(f, "%d", &ch) != 1) ch = 0;
    fclose(f);
    return (ch >= 1 && ch <= 13) ? ch : 0;
}

static void saved_channel_store(int ch)
{
    if (ch < 1 || ch > 13) return;
    FILE *f = fopen("/sdcard/mp/wifi_ch.txt", "wb");
    if (!f) return;
    fprintf(f, "%d", ch);
    fclose(f);
}

static void net_task(void *arg)
{
    (void)arg;
    net_cfg_t cfg = s_cfg;
    bool wifi_inited = false;
    bool wifi_started = false;
    esp_netif_t *sta = NULL;
    bool time_ok = false;
    bool wx_ok = false;
    int16_t fail_reason = 0;
    bool wifi_fail = false;
    uint32_t utc = 0;
    int16_t temp = 0, tmax = 0, tmin = 0, code = 0;

    s_state = 1;
    esp_err_t e = esp_netif_init();
    if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) goto done;
    e = esp_event_loop_create_default();
    if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) goto done;
    sta = esp_netif_create_default_wifi_sta();
    if (!sta) goto done;

    wifi_init_config_t icfg = WIFI_INIT_CONFIG_DEFAULT();
    e = esp_wifi_init(&icfg);
    if (e != ESP_OK) {
        mp_ltvox_drop_arena();
        e = esp_wifi_init(&icfg);
        if (e != ESP_OK) goto done;
    }
    wifi_inited = true;

    (void)esp_wifi_set_country_code("CN", true);   /* 允许 1..13 信道 */
    wifi_config_t wc;
    memset(&wc, 0, sizeof(wc));
    size_t sl = strlen(cfg.ssid);
    if (sl > 32u) sl = 32u;
    memcpy(wc.sta.ssid, cfg.ssid, sl);
    size_t pl = strlen(cfg.pass);
    if (pl > 64u) pl = 64u;
    memcpy(wc.sta.password, cfg.pass, pl);
    wc.sta.threshold.authmode = pl ? WIFI_AUTH_WPA_PSK : WIFI_AUTH_OPEN;
    wc.sta.pmf_cfg.capable = true;
    wc.sta.pmf_cfg.required = false;
    /* 直接连已保存的 SSID：用上次成功信道作为快速扫描起点，不再从信道 1 全扫 */
    wc.sta.scan_method = WIFI_FAST_SCAN;
    wc.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    int hint_ch = saved_channel_load();
    if (hint_ch > 0) {
        wc.sta.channel = (uint8_t)hint_ch;
    }

    if (esp_wifi_set_mode(WIFI_MODE_STA) != ESP_OK ||
        esp_wifi_set_config(WIFI_IF_STA, &wc) != ESP_OK) {
        goto cleanup;
    }
    (void)esp_wifi_set_ps(WIFI_PS_NONE);
    s_ev = xEventGroupCreate();
    if (!s_ev) goto cleanup;
    s_disconn = 0;
    s_disc_reason = 0;
    (void)esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, net_ev, NULL);
    (void)esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, net_ev, NULL);
    if (esp_wifi_start() != ESP_OK) goto cleanup;
    wifi_started = true;
    EventBits_t bits = xEventGroupWaitBits(s_ev, 3u, pdFALSE, pdFALSE,
                                           pdMS_TO_TICKS(10000));
    if ((bits & 1u) == 0u) {
        fail_reason = (int16_t)s_disc_reason;
        wifi_fail = true;
        goto cleanup;
    }
    /* 记下成功信道，下次连接直接从该信道起扫 */
    {
        uint8_t ch = 0;
        wifi_second_chan_t sec = WIFI_SECOND_CHAN_NONE;
        if (esp_wifi_get_channel(&ch, &sec) == ESP_OK) {
            saved_channel_store((int)ch);
        }
    }

    s_state = 2;
    if (ntp_query("ntp.aliyun.com", &utc) == 0 || ntp_query("pool.ntp.org", &utc) == 0) {
        time_ok = true;
    }
    if (http_weather(&cfg, &temp, &tmax, &tmin, &code) == 0) {
        wx_ok = true;
    }

cleanup:
    (void)esp_event_handler_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, net_ev);
    (void)esp_event_handler_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, net_ev);
    if (s_ev) {
        vEventGroupDelete(s_ev);
        s_ev = NULL;
    }
    if (wifi_started) {
        (void)esp_wifi_disconnect();
        (void)esp_wifi_stop();
    }
    if (wifi_inited) {
        (void)esp_wifi_deinit();
    }
    if (sta) {
        esp_netif_destroy_default_wifi(sta);
    }

done:
    memset(&s_res, 0, sizeof(s_res));
    s_res.time_ok = time_ok ? 1u : 0u;
    s_res.weather_ok = wx_ok ? 1u : 0u;
    if (time_ok) {
        s_res.local_unix = utc + (uint32_t)((int)s_cfg.tz * 3600);
    }
    s_res.temp = temp;
    s_res.tmax = tmax;
    s_res.tmin = tmin;
    s_res.code = code;
    if (time_ok && wx_ok) s_state = 3;
    else if (time_ok) s_state = 5;
    else if (wx_ok) s_state = 6;
    else if (wifi_fail) {
        /* 2/15/204=密码或握手失败；201=找不到 AP（5GHz 或信号弱） */
        if (fail_reason == 201) s_state = 8;
        else if (fail_reason == 2 || fail_reason == 15 || fail_reason == 204) s_state = 7;
        else s_state = 4;
    } else s_state = 4;
    ESP_LOGI(TAG, "sync done: time=%d weather=%d temp=%d code=%d state=%u",
             (int)time_ok, (int)wx_ok, (int)temp, (int)code, (unsigned)s_state);
    s_result_ready = 1;
    s_busy = 0;
    vTaskDelete(NULL);
}

/* ------------------------------------------------------------------ *
 * 调度与结果消费（app 任务上下文）
 * ------------------------------------------------------------------ */
void mp_net_request_sync(bool force)
{
    if (s_busy) {
        s_pending = 1;
        return;
    }
    uint32_t now = rc_now_ms();
    if (!force && s_last_req_ms != 0u && (uint32_t)(now - s_last_req_ms) < 60000u) {
        return;
    }
    if (mp_wifi_running() || mp_chess_link_busy()) {
        s_pending = 1;
        return;
    }
    if (cfg_load() != 0) {
        s_state = 0;
        return;
    }
    s_last_req_ms = now;
    s_result_ready = 0;
    memset(&s_res, 0, sizeof(s_res));
    s_state = 1;
    s_launch = 1;
    s_launch_ms = now;
}

void mp_net_tick(uint32_t now_ms)
{
    if (!s_boot_done) {
        s_boot_done = 1;
        s_boot_ms = now_ms;
    } else if (!s_boot_sync_done && (uint32_t)(now_ms - s_boot_ms) >= 3000u) {
        /* 解锁后再做开机自动联网，避免启动阶段与 BLE/显示初始化抢堆。 */
        if (mp_app_state.screen == MP_SCREEN_LOCK) {
            return;
        }
        s_boot_sync_done = 1;
        mp_net_request_sync(false);       /* 解锁后自动联网更新一次 */
    }
    if (s_pending && !s_busy && !s_launch &&
        !mp_wifi_running() && !mp_chess_link_busy()) {
        s_pending = 0;
        mp_net_request_sync(true);
    }
    if (s_launch && !s_busy && !mp_wifi_running() && !mp_chess_link_busy()) {
        if ((uint32_t)(now_ms - s_launch_ms) < 300u) {
            return;                        /* 等 0x7D 应答发完再动蓝牙 */
        }
        s_launch = 0;
        /* 释放 BLE 协议栈（约 60 KB）给 WiFi 连接使用，同步完成后看门狗会自动重开蓝牙。 */
        if (mp_ble_running()) {
            mp_ble_stop();
        }
        if (xTaskCreate(net_task, "mp_net", 8192, NULL, 4, NULL) != pdPASS) {
            s_busy = 0;
            s_state = 9;
        } else {
            s_busy = 1;
        }
    }
}

int mp_net_scan_ssids(char *out, size_t cap)
{
    if (!out || cap < 2u) return -1;
    out[0] = '\0';
    if (s_busy || s_pending || mp_wifi_running() || mp_chess_link_busy()) {
        return -1;
    }
    bool wifi_inited = false;
    bool wifi_started = false;
    esp_netif_t *sta = NULL;
    int ret = -1;
    esp_err_t e = esp_netif_init();
    if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) goto done;
    e = esp_event_loop_create_default();
    if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) goto done;
    sta = esp_netif_create_default_wifi_sta();
    if (!sta) goto done;
    wifi_init_config_t icfg = WIFI_INIT_CONFIG_DEFAULT();
    e = esp_wifi_init(&icfg);
    if (e != ESP_OK) {
        mp_ltvox_drop_arena();
        e = esp_wifi_init(&icfg);
        if (e != ESP_OK) goto done;
    }
    wifi_inited = true;
    (void)esp_wifi_set_country_code("CN", true);
    if (esp_wifi_set_mode(WIFI_MODE_STA) != ESP_OK ||
        esp_wifi_set_ps(WIFI_PS_NONE) != ESP_OK ||
        esp_wifi_start() != ESP_OK) {
        goto done;
    }
    wifi_started = true;
    vTaskDelay(pdMS_TO_TICKS(120));
    wifi_scan_config_t sc;
    memset(&sc, 0, sizeof(sc));
    sc.show_hidden = false;
    sc.scan_type = WIFI_SCAN_TYPE_ACTIVE;
    sc.scan_time.active.min = 60;
    sc.scan_time.active.max = 120;
    if (esp_wifi_scan_start(&sc, true) != ESP_OK) goto done;
    uint16_t n = 0;
    if (esp_wifi_scan_get_ap_num(&n) != ESP_OK || n == 0u) goto done;
    if (n > 16u) n = 16u;
    wifi_ap_record_t *recs = (wifi_ap_record_t *)calloc(n, sizeof(wifi_ap_record_t));
    if (!recs) goto done;
    uint16_t got = n;
    if (esp_wifi_scan_get_ap_records(&got, recs) != ESP_OK) {
        free(recs);
        goto done;
    }
    /* 按 RSSI 从强到弱排序（简单插入排序，最多 16 条）。 */
    for (uint16_t i = 1; i < got; i++) {
        wifi_ap_record_t key = recs[i];
        int j = (int)i - 1;
        while (j >= 0 && recs[j].rssi < key.rssi) {
            recs[j + 1] = recs[j];
            j--;
        }
        recs[j + 1] = key;
    }
    size_t pos = 0;
    for (uint16_t i = 0; i < got; i++) {
        const char *ssid = (const char *)recs[i].ssid;
        if (!ssid[0]) continue;
        size_t sl = strnlen(ssid, 32u);
        if (sl == 0u) continue;
        /* 去重 */
        bool dup = false;
        for (size_t k = 0; k < pos; ) {
            const char *line = out + k;
            size_t ll = 0;
            while (line[ll] && line[ll] != '\n') ll++;
            if (ll == sl && memcmp(line, ssid, sl) == 0) { dup = true; break; }
            k += ll + 1u;
        }
        if (dup) continue;
        if (pos + sl + 1u >= cap) break;
        for (size_t k = 0; k < sl; k++) {
            char ch = ssid[k];
            if (ch == '\n' || ch == '\r' || ch == '\t') ch = ' ';
            out[pos++] = ch;
        }
        out[pos++] = '\n';
    }
    free(recs);
    if (pos > 0u) {
        out[pos - 1u] = '\0';
        ret = 0;
    }
done:
    if (wifi_started) {
        (void)esp_wifi_stop();
    }
    if (wifi_inited) {
        (void)esp_wifi_deinit();
    }
    if (sta) {
        esp_netif_destroy_default_wifi(sta);
    }
    return ret;
}

void mp_net_poll(void)
{
    if (!s_result_ready) {
        return;
    }
    net_result_t r = s_res;
    s_result_ready = 0;
    if (r.time_ok) {
        mp_app_net_set_time(r.local_unix);
    }
    if (r.weather_ok) {
        char text[192];
        snprintf(text, sizeof(text),
                 "%s · %s %d°C\n今日 %d~%d°C · %u月%u日 %02u:%02u 更新",
                 s_cfg.city[0] ? s_cfg.city : "当前位置",
                 weather_code_text((int)r.code), (int)r.temp,
                 (int)r.tmin, (int)r.tmax,
                 (unsigned)mp_app_state.month, (unsigned)mp_app_state.day,
                 (unsigned)mp_app_state.hour, (unsigned)mp_app_state.min);
        (void)mp_extra_weather_set((const uint8_t *)text, (uint16_t)strlen(text));
    }
    mp_extra_invalidate();
}
