/* mp_chess_net.c — 两台喵喵机 WiFi 直连象棋通道（SoftAP 主机 / STA 加入）。 */
#include "mp_chess_net.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>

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

#include "mp_extra.h"
#include "mp_ltvox.h"
#include "mp_net.h"
#include "mp_wifi.h"

static const char *TAG = "mp_chess_net";

#define CHESS_SSID "MPP-E2-CHESS"
#define CHESS_PASS "12345678"
#define CHESS_PORT 33333
#define CHESS_HOST_IP "192.168.4.1"

static volatile uint8_t s_role;      /* 0=主机(红) 1=加入(黑) */
static volatile uint8_t s_state;     /* 见头文件 */
static volatile uint8_t s_stop;
static volatile uint8_t s_ev_move;
static volatile uint8_t s_ev_reset;
static volatile uint8_t s_mv_from;
static volatile uint8_t s_mv_to;
static volatile int s_fd = -1;
static volatile TaskHandle_t s_task;
static EventGroupHandle_t s_ev;
static volatile int s_disconn;
static uint8_t s_last_state;

static void net_ev(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)data;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        (void)esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        s_disconn++;
        if (s_disconn <= 6) {
            (void)esp_wifi_connect();
        } else if (s_ev) {
            xEventGroupSetBits(s_ev, 2u);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        if (s_ev) xEventGroupSetBits(s_ev, 1u);
    }
}

static int tcp_connect_host(void)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int fl = fcntl(fd, F_GETFL, 0);
    (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(CHESS_PORT);
    a.sin_addr.s_addr = inet_addr(CHESS_HOST_IP);
    int rc = connect(fd, (struct sockaddr *)&a, sizeof(a));
    bool ok = (rc == 0);
    if (!ok && errno == EINPROGRESS) {
        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(fd, &wfds);
        struct timeval tv;
        tv.tv_sec = 2;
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
    if (!ok) {
        close(fd);
        return -1;
    }
    return fd;
}

static int tcp_listen_host(void)
{
    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) return -1;
    int yes = 1;
    (void)setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(CHESS_PORT);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(srv, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(srv, 1) != 0) {
        close(srv);
        return -1;
    }
    return srv;
}

static void chess_task(void *arg)
{
    (void)arg;
    bool wifi_inited = false;
    bool wifi_started = false;
    esp_netif_t *netif = NULL;
    int fd = -1;
    int srv = -1;
    uint8_t role = s_role;

    s_state = 1;
    esp_err_t e = esp_netif_init();
    if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) goto done;
    e = esp_event_loop_create_default();
    if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) goto done;

    wifi_init_config_t icfg = WIFI_INIT_CONFIG_DEFAULT();
    e = esp_wifi_init(&icfg);
    if (e != ESP_OK) {
        mp_ltvox_drop_arena();
        e = esp_wifi_init(&icfg);
        if (e != ESP_OK) goto done;
    }
    wifi_inited = true;

    if (role == 0u) {
        /* 主机：开热点 + TCP 监听 */
        netif = esp_netif_create_default_wifi_ap();
        if (!netif) goto cleanup;
        wifi_config_t wc;
        memset(&wc, 0, sizeof(wc));
        memcpy(wc.ap.ssid, CHESS_SSID, strlen(CHESS_SSID));
        wc.ap.ssid_len = (uint8_t)strlen(CHESS_SSID);
        wc.ap.channel = 1;
        wc.ap.max_connection = 2;
        wc.ap.authmode = WIFI_AUTH_WPA2_PSK;
        memcpy(wc.ap.password, CHESS_PASS, strlen(CHESS_PASS));
        wc.ap.pmf_cfg.required = false;
        if (esp_wifi_set_mode(WIFI_MODE_AP) != ESP_OK ||
            esp_wifi_set_config(WIFI_IF_AP, &wc) != ESP_OK ||
            esp_wifi_set_ps(WIFI_PS_NONE) != ESP_OK ||
            esp_wifi_start() != ESP_OK) {
            goto cleanup;
        }
        wifi_started = true;
        srv = tcp_listen_host();
        if (srv < 0) goto cleanup;
        s_state = 2;
        while (!s_stop) {
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(srv, &rfds);
            struct timeval tv;
            tv.tv_sec = 0;
            tv.tv_usec = 250000;
            if (select(srv + 1, &rfds, NULL, NULL, &tv) > 0) {
                fd = accept(srv, NULL, NULL);
                if (fd >= 0) break;
            }
        }
        close(srv);
        srv = -1;
        if (s_stop || fd < 0) goto cleanup;
        /* 通知加入方重置为初始局面 */
        uint8_t rst = 0x02;
        (void)send(fd, &rst, 1, 0);
    } else {
        /* 加入方：连接主机热点 + TCP 连接 */
        netif = esp_netif_create_default_wifi_sta();
        if (!netif) goto cleanup;
        wifi_config_t wc;
        memset(&wc, 0, sizeof(wc));
        memcpy(wc.sta.ssid, CHESS_SSID, strlen(CHESS_SSID));
        memcpy(wc.sta.password, CHESS_PASS, strlen(CHESS_PASS));
        wc.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
        wc.sta.pmf_cfg.capable = true;
        wc.sta.pmf_cfg.required = false;
        if (esp_wifi_set_mode(WIFI_MODE_STA) != ESP_OK ||
            esp_wifi_set_config(WIFI_IF_STA, &wc) != ESP_OK ||
            esp_wifi_set_ps(WIFI_PS_NONE) != ESP_OK) {
            goto cleanup;
        }
        s_ev = xEventGroupCreate();
        if (!s_ev) goto cleanup;
        s_disconn = 0;
        (void)esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, net_ev, NULL);
        (void)esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, net_ev, NULL);
        if (esp_wifi_start() != ESP_OK) goto cleanup;
        wifi_started = true;
        s_state = 2;
        EventBits_t bits = 0;
        for (int i = 0; i < 60 && !s_stop; i++) {
            bits = xEventGroupWaitBits(s_ev, 3u, pdFALSE, pdFALSE, pdMS_TO_TICKS(250));
            if (bits & 1u) break;
            if (bits & 2u) break;
        }
        (void)esp_event_handler_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, net_ev);
        (void)esp_event_handler_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, net_ev);
        if ((bits & 1u) == 0u) goto cleanup;
        for (int i = 0; i < 15 && !s_stop; i++) {
            fd = tcp_connect_host();
            if (fd >= 0) break;
            vTaskDelay(pdMS_TO_TICKS(700));
        }
        if (s_stop || fd < 0) goto cleanup;
    }

    s_fd = fd;
    s_state = 3;
    ESP_LOGI(TAG, "connected role=%u", (unsigned)role);
    {
        uint8_t rxbuf[64];
        int rxlen = 0;
        while (!s_stop) {
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(fd, &rfds);
            struct timeval tv;
            tv.tv_sec = 0;
            tv.tv_usec = 200000;
            int sr = select(fd + 1, &rfds, NULL, NULL, &tv);
            if (sr <= 0) continue;
            int n = (int)recv(fd, rxbuf + rxlen, sizeof(rxbuf) - (size_t)rxlen, 0);
            if (n <= 0) break;
            rxlen += n;
            int pos = 0;
            while (pos < rxlen) {
                uint8_t type = rxbuf[pos];
                int need = (type == 0x01u) ? 3 : 1;
                if (rxlen - pos < need) break;
                if (type == 0x01u) {
                    s_mv_from = rxbuf[pos + 1];
                    s_mv_to = rxbuf[pos + 2];
                    s_ev_move = 1;
                } else if (type == 0x02u) {
                    s_ev_reset = 1;
                }
                pos += need;
            }
            if (pos > 0) {
                memmove(rxbuf, rxbuf + pos, (size_t)(rxlen - pos));
                rxlen -= pos;
            }
        }
    }

cleanup:
    if (s_ev) {
        vEventGroupDelete(s_ev);
        s_ev = NULL;
    }
    if (fd >= 0) close(fd);
    if (srv >= 0) close(srv);
    if (wifi_started) {
        (void)esp_wifi_stop();
    }
    if (wifi_inited) {
        (void)esp_wifi_deinit();
    }
    if (netif) {
        esp_netif_destroy_default_wifi(netif);
    }
done:
    s_fd = -1;
    s_state = s_stop ? 0u : 4u;
    ESP_LOGI(TAG, "link exit state=%u", (unsigned)s_state);
    s_task = NULL;
    vTaskDelete(NULL);
}

int mp_chess_link_start(uint8_t role)
{
    if (role > 1u) return -1;
    if (s_task != NULL) return -1;
    if (mp_net_busy() || mp_wifi_running()) {
        s_state = 4;
        return -1;
    }
    s_role = role;
    s_stop = 0;
    s_ev_move = 0;
    s_ev_reset = 0;
    s_state = 1;
    s_fd = -1;
    s_last_state = 0;
    TaskHandle_t h = NULL;
    if (xTaskCreate(chess_task, "mp_chess", 6144, NULL, 4, &h) != pdPASS) {
        s_state = 4;
        return -1;
    }
    s_task = h;
    return 0;
}

void mp_chess_link_stop(void)
{
    if (s_task == NULL) return;
    s_stop = 1;
    for (int i = 0; i < 30 && s_task != NULL; i++) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    s_stop = 0;
}

bool mp_chess_link_busy(void)
{
    return s_task != NULL;
}

uint8_t mp_chess_link_state(void)
{
    return s_state;
}

const char *mp_chess_link_status_text(void)
{
    switch (s_state) {
    case 1: return "正在启动 WiFi...";
    case 2: return s_role == 0u ? "等待对方加入..." : "正在连接主机...";
    case 3: return "WiFi 已连接";
    case 4: return "连接失败/断开";
    default: return "";
    }
}

int mp_chess_link_send_move(uint8_t from, uint8_t to)
{
    int fd = s_fd;
    if (s_state != 3u || fd < 0) return -1;
    uint8_t p[3] = { 0x01, from, to };
    ssize_t n = send(fd, p, sizeof(p), 0);
    return (n == (ssize_t)sizeof(p)) ? 0 : -1;
}

int mp_chess_link_send_reset(void)
{
    int fd = s_fd;
    if (s_state != 3u || fd < 0) return -1;
    uint8_t p = 0x02;
    return (send(fd, &p, 1, 0) == 1) ? 0 : -1;
}

void mp_chess_link_poll(void)
{
    uint8_t st = s_state;
    if (st != s_last_state) {
        s_last_state = st;
        mp_extra_invalidate();
    }
    if (s_ev_reset) {
        s_ev_reset = 0;
        mp_extra_chess_reset_online();
    }
    if (s_ev_move) {
        uint8_t from = s_mv_from;
        uint8_t to = s_mv_to;
        s_ev_move = 0;
        (void)mp_extra_chess_remote_net(from, to);
    }
}
