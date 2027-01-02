/* mp_chess_cloud.c — 联机象棋服务器通道（WiFi + HTTPS 自动匹配）。 */
#include "mp_chess_cloud.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_err.h"
#include "esp_event.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "esp_wifi_default.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"

#include "mp_extra.h"
#include "mp_ltvox.h"
#include "mp_net.h"
#include "mp_wifi.h"

static const char *TAG = "mp_chess_cloud";
#define CLOUD_BASE "https://37t7qy3yhgzk7wk06dg.traesite.cn"
#define CLOUD_CFG_PATH "/sdcard/mp/wifi.txt"

static volatile uint8_t s_state;   /* 0 空闲 1 WiFi 2 匹配/等待 3 已连接 4 失败 */
static volatile uint8_t s_side;    /* 1 红 2 黑 */
static volatile uint8_t s_stop;
static volatile uint8_t s_ev_move;
static volatile uint8_t s_ev_reset;
static volatile uint8_t s_mv_from;
static volatile uint8_t s_mv_to;
static volatile uint8_t s_pending;
static volatile uint8_t s_pending_from;
static volatile uint8_t s_pending_to;
static volatile uint8_t s_pending_reset;
static volatile TaskHandle_t s_task;
static EventGroupHandle_t s_ev;
static char s_room[8];

static void wifi_ev(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)data;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        (void)esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        if (s_ev) xEventGroupSetBits(s_ev, 2u);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        if (s_ev) xEventGroupSetBits(s_ev, 1u);
    }
}

static int cfg_load(char *ssid, size_t scap, char *pass, size_t pcap)
{
    ssid[0] = '\0';
    pass[0] = '\0';
    FILE *f = fopen(CLOUD_CFG_PATH, "rb");
    if (!f) return -1;
    char buf[257];
    size_t n = fread(buf, 1, 256u, f);
    fclose(f);
    buf[n] = '\0';
    const char *p = buf;
    while (*p) {
        const char *e = strchr(p, '\n');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        while (len > 0u && (p[len - 1] == '\r' || p[len - 1] == ' ')) len--;
        if (len > 5u && memcmp(p, "ssid=", 5) == 0) {
            size_t k = len - 5u;
            if (k >= scap) k = scap - 1u;
            memcpy(ssid, p + 5, k);
            ssid[k] = '\0';
        } else if (len > 5u && memcmp(p, "pass=", 5) == 0) {
            size_t k = len - 5u;
            if (k >= pcap) k = pcap - 1u;
            memcpy(pass, p + 5, k);
            pass[k] = '\0';
        }
        if (!e) break;
        p = e + 1;
    }
    return ssid[0] ? 0 : -1;
}

static int http_req(const char *method, const char *path, const char *body,
                    char *out, int cap)
{
    if (cap > 0) out[0] = '\0';
    esp_http_client_config_t c;
    memset(&c, 0, sizeof(c));
    static char url[160];
    snprintf(url, sizeof(url), "%s%s", CLOUD_BASE, path);
    c.url = url;
    c.timeout_ms = 6000;
    c.buffer_size = 1024;
    c.buffer_size_tx = 1024;
    c.skip_cert_common_name_check = true;
    esp_http_client_handle_t h = esp_http_client_init(&c);
    if (!h) return -1;
    esp_http_client_set_method(h, strcmp(method, "POST") == 0 ? HTTP_METHOD_POST : HTTP_METHOD_GET);
    esp_http_client_set_header(h, "Content-Type", "application/json");
    int blen = body ? (int)strlen(body) : 0;
    if (esp_http_client_open(h, blen) != ESP_OK) {
        esp_http_client_cleanup(h);
        return -1;
    }
    if (blen > 0 && esp_http_client_write(h, body, blen) != blen) {
        esp_http_client_cleanup(h);
        return -1;
    }
    (void)esp_http_client_fetch_headers(h);
    int status = esp_http_client_get_status_code(h);
    int total = 0;
    if (out && cap > 1) {
        while (total < cap - 1) {
            int r = esp_http_client_read_response(h, out + total, cap - 1 - total);
            if (r <= 0) break;
            total += r;
        }
        out[total] = '\0';
    }
    esp_http_client_close(h);
    esp_http_client_cleanup(h);
    return status;
}

static int json_int_after(const char *s, const char *key)
{
    const char *p = strstr(s, key);
    if (!p) return -1;
    p += strlen(key);
    return atoi(p);
}

static int parse_moves(const char *s, int idx, int *from, int *to)
{
    const char *p = strstr(s, "\"moves\":[");
    if (!p) return 0;
    p = strchr(p, '[');
    if (!p) return 0;
    p++;
    int count = 0;
    while (*p) {
        const char *o = strstr(p, "{\"from\":");
        if (!o) break;
        int f = atoi(o + 8);
        const char *t = strstr(o, "\"to\":");
        if (!t) break;
        int to_v = atoi(t + 5);
        if (count == idx) {
            *from = f;
            *to = to_v;
        }
        count++;
        const char *end = strchr(t, '}');
        if (!end) break;
        p = end + 1;
    }
    return count;
}

static void cloud_task(void *arg)
{
    (void)arg;
    char ssid[33], pass[65];
    bool wifi_inited = false, wifi_started = false;
    esp_netif_t *sta = NULL;
    int seen = 0;

    s_state = 1;
    if (cfg_load(ssid, sizeof(ssid), pass, sizeof(pass)) != 0) goto fail;
    esp_err_t e = esp_netif_init();
    if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) goto fail;
    e = esp_event_loop_create_default();
    if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) goto fail;
    sta = esp_netif_create_default_wifi_sta();
    if (!sta) goto fail;
    wifi_init_config_t icfg = WIFI_INIT_CONFIG_DEFAULT();
    e = esp_wifi_init(&icfg);
    if (e != ESP_OK) {
        mp_ltvox_drop_arena();
        e = esp_wifi_init(&icfg);
        if (e != ESP_OK) goto fail;
    }
    wifi_inited = true;
    (void)esp_wifi_set_country_code("CN", true);
    wifi_config_t wc;
    memset(&wc, 0, sizeof(wc));
    size_t sl = strlen(ssid), pl = strlen(pass);
    if (sl > 32u) sl = 32u;
    if (pl > 64u) pl = 64u;
    memcpy(wc.sta.ssid, ssid, sl);
    memcpy(wc.sta.password, pass, pl);
    wc.sta.threshold.authmode = pl ? WIFI_AUTH_WPA_PSK : WIFI_AUTH_OPEN;
    wc.sta.pmf_cfg.capable = true;
    wc.sta.pmf_cfg.required = false;
    if (esp_wifi_set_mode(WIFI_MODE_STA) != ESP_OK ||
        esp_wifi_set_config(WIFI_IF_STA, &wc) != ESP_OK) goto fail;
    (void)esp_wifi_set_ps(WIFI_PS_NONE);
    s_ev = xEventGroupCreate();
    if (!s_ev) goto fail;
    (void)esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_ev, NULL);
    (void)esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_ev, NULL);
    if (esp_wifi_start() != ESP_OK) goto fail;
    wifi_started = true;
    EventBits_t bits = xEventGroupWaitBits(s_ev, 1u, pdFALSE, pdFALSE, pdMS_TO_TICKS(20000));
    if ((bits & 1u) == 0u) goto fail;

    s_state = 2;
    char resp[1024];
    int st = http_req("POST", "/api/quick", "{\"game\":\"xiangqi\"}", resp, sizeof(resp));
    if (st != 200) goto fail;
    const char *rp = strstr(resp, "\"room\":\"");
    if (!rp) goto fail;
    rp += 8;
    for (int i = 0; i < 6 && rp[i] && rp[i] != '"'; i++) s_room[i] = rp[i];
    s_room[6] = '\0';
    if (strstr(resp, "\"role\":\"red\"")) {
        s_side = 1;
        /* 红方创建房间后要等黑方加入，未匹配时保持等待态 */
        s_state = strstr(resp, "\"matched\":true") ? 3 : 2;
    } else if (strstr(resp, "\"role\":\"black\"")) {
        s_side = 2;
        s_state = 3;
    } else {
        goto fail;
    }

    while (!s_stop) {
        if (s_pending_reset) {
            char body[96];
            snprintf(body, sizeof(body), "{\"room\":\"%s\",\"role\":\"%s\"}",
                     s_room, s_side == 1u ? "red" : "black");
            (void)http_req("POST", "/api/restart", body, resp, sizeof(resp));
            s_pending_reset = 0;
            seen = 0;
        }
        if (s_pending) {
            char body[128];
            snprintf(body, sizeof(body),
                     "{\"room\":\"%s\",\"role\":\"%s\",\"from\":%u,\"to\":%u}",
                     s_room, s_side == 1u ? "red" : "black",
                     (unsigned)s_pending_from, (unsigned)s_pending_to);
            int ms = http_req("POST", "/api/move", body, resp, sizeof(resp));
            if (ms == 200) {
                s_pending = 0;
                seen++;
            }
        }
        char path[96];
        snprintf(path, sizeof(path), "/api/state?room=%s&role=%s",
                 s_room, s_side == 1u ? "red" : "black");
        int gs = http_req("GET", path, NULL, resp, sizeof(resp));
        if (gs == 200) {
            int f = 0, t = 0;
            int cnt = parse_moves(resp, seen, &f, &t);
            if (cnt < seen) {
                seen = 0;
                s_ev_reset = 1;
            } else if (cnt > seen) {
                int mover = ((seen % 2) == 0) ? 1 : 2;
                if (mover != (int)s_side) {
                    s_mv_from = (uint8_t)f;
                    s_mv_to = (uint8_t)t;
                    s_ev_move = 1;
                }
                seen++;
            }
            if (s_side == 1u) {
                const char *on = strstr(resp, "\"online\":");
                if (on && strstr(on, "\"black\":true")) s_state = 3;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(1200));
    }
    goto cleanup;

fail:
    s_state = 4;
cleanup:
    (void)esp_event_handler_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_ev);
    (void)esp_event_handler_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_ev);
    if (s_ev) {
        vEventGroupDelete(s_ev);
        s_ev = NULL;
    }
    if (wifi_started) {
        (void)esp_wifi_disconnect();
        (void)esp_wifi_stop();
    }
    if (wifi_inited) (void)esp_wifi_deinit();
    if (sta) esp_netif_destroy_default_wifi(sta);
    if (s_state != 4) s_state = 0;
    s_task = NULL;
    ESP_LOGI(TAG, "cloud exit state=%u", (unsigned)s_state);
    vTaskDelete(NULL);
}

int mp_chess_cloud_start(void)
{
    if (s_task != NULL) {
        /* 上一次联机任务还在收尾（可能卡在一次 HTTPS 请求里），先等它退出 */
        s_stop = 1;
        for (int i = 0; i < 160 && s_task != NULL; i++) {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        s_stop = 0;
        if (s_task != NULL) return -1;
    }
    if (mp_net_busy() || mp_wifi_running()) {
        s_state = 4;
        return -1;
    }
    s_stop = 0;
    s_ev_move = 0;
    s_ev_reset = 0;
    s_pending = 0;
    s_pending_reset = 0;
    s_side = 1;
    s_room[0] = '\0';
    s_state = 1;
    TaskHandle_t h = NULL;
    if (xTaskCreate(cloud_task, "mp_cloud", 8192, NULL, 4, &h) != pdPASS) {
        s_state = 4;
        return -1;
    }
    s_task = h;
    return 0;
}

void mp_chess_cloud_stop(void)
{
    if (s_task == NULL) return;
    s_stop = 1;
    for (int i = 0; i < 40 && s_task != NULL; i++) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    s_stop = 0;
}

bool mp_chess_cloud_busy(void)
{
    return s_task != NULL;
}

uint8_t mp_chess_cloud_state(void)
{
    return s_state;
}

uint8_t mp_chess_cloud_side(void)
{
    return s_side;
}

const char *mp_chess_cloud_status_text(void)
{
    switch (s_state) {
    case 1: return "连接WiFi...";
    case 2: return "等待对方加入...";
    case 3: return "服务器已连接";
    case 4: return "服务器失败";
    default: return "";
    }
}

int mp_chess_cloud_send_move(uint8_t from, uint8_t to)
{
    if (s_state != 3u || s_pending) return -1;
    s_pending_from = from;
    s_pending_to = to;
    s_pending = 1;
    return 0;
}

int mp_chess_cloud_send_reset(void)
{
    if (s_state != 3u) return -1;
    s_pending_reset = 1;
    return 0;
}

void mp_chess_cloud_poll(void)
{
    if (s_ev_reset) {
        s_ev_reset = 0;
        mp_extra_chess_reset_online();
    }
    if (s_ev_move) {
        uint8_t from = s_mv_from, to = s_mv_to;
        s_ev_move = 0;
        (void)mp_extra_chess_remote_net(from, to);
    }
}
