#include "services/esphome_svc.h"
#include "services/esphome_api.h"
#include "services/config_svc.h"
#include "services/event_bus.h"
#include "services/network_svc.h"
#include "services/ota_svc.h"
#include "tes_protocol/tes_types.h"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "mdns.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>

extern tes_snapshot_t    g_snapshot;
extern SemaphoreHandle_t g_snapshot_mutex;
extern QueueHandle_t     g_btn_event_queue;

static const char *TAG = "esphome";

#define PORT          6053
#define MAX_CLIENTS   3           // HA 加入裝置時會短暫多開一條
#define POLL_MS       250
#define IDLE_LIMIT_MS 90000       // HA 每 20 秒左右 ping 一次；沒聲音這麼久就當斷了

typedef struct {
    int            fd;            // -1 = 空
    int64_t        last_rx_ms;
    esphome_conn_t conn;
} client_t;

static client_t       s_cl[MAX_CLIENTS];
static int            s_listen = -1;
static bool           s_mdns;
static char           s_name[24], s_friendly[40], s_mac[18];
static esphome_info_t s_info;

static tes_state_t cur_state(void)
{
    static tes_state_t last = TES_STATE_IDLE;     // 拿不到鎖就用上一次的
    if (xSemaphoreTake(g_snapshot_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
        last = g_snapshot.state;
        xSemaphoreGive(g_snapshot_mutex);
    }
    return last;
}

static bool is_on(void)
{
    tes_state_t s = cur_state();
    return s == TES_STATE_PARAM_EXCHANGE || s == TES_STATE_PRE_CHARGE || s == TES_STATE_CHARGING;
}

static bool io_send(void *u, const uint8_t *d, size_t n)
{
    // socket 是非阻塞的。訊息都只有幾十到兩百 byte，送出緩衝塞不下 = 對方已經很久沒收
    return send(((client_t *)u)->fd, d, n, 0) == (ssize_t)n;
}
static bool io_state(void *u) { (void)u; return is_on(); }

static void io_command(void *u, bool on)
{
    // 只在有意義的時候送：待機才能開，進行中才能關。故障中按開不會有作用，
    // 清除故障要到機器或網頁上確認原因。OTA 中也不開（同 POST /start）
    tes_state_t s = cur_state();
    uint8_t evt = 0xFF;
    if (on && s == TES_STATE_IDLE && !ota_svc_busy()) evt = EVT_BUTTON_START;
    if (!on && is_on())                               evt = EVT_BUTTON_STOP;
    ESP_LOGI(TAG, "switch %s%s", on ? "on" : "off", evt == 0xFF ? " (ignored)" : "");
    if (evt != 0xFF) xQueueSendToBack(g_btn_event_queue, &evt, 0);
    // 不能做時 HA 要看到開關彈回來；能做的話狀態一變主迴圈就會再送
    client_t *c = u;
    esphome_io_t io = { .user = c, .send = io_send };
    if (evt == 0xFF) esphome_conn_push_state(&c->conn, &io, is_on());
}

static void drop(client_t *c)
{
    if (c->fd < 0) return;
    close(c->fd);
    c->fd = -1;
}

static void stop_all(void)
{
    for (int i = 0; i < MAX_CLIENTS; i++) drop(&s_cl[i]);
    if (s_listen >= 0) { close(s_listen); s_listen = -1; }
    if (s_mdns) { mdns_service_remove("_esphomelib", "_tcp"); s_mdns = false; }
}

static bool start_listen(void)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return false;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(PORT) };
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(fd, (struct sockaddr *)&a, sizeof a) || listen(fd, 2)) { close(fd); return false; }
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    s_listen = fd;
    ESP_LOGI(TAG, "listening on %d", PORT);
    return true;
}

// HA 靠這個自動發現；TXT 一定要有 mac，沒有的話 HA 會拒絕加入
static void advertise(void)
{
    char nice[sizeof s_friendly];
    network_svc_get_friendly_name(nice, sizeof nice);
    if (!s_mdns) {
        char mac[13];
        uint8_t m[6];
        esp_read_mac(m, ESP_MAC_WIFI_STA);
        snprintf(mac, sizeof mac, "%02x%02x%02x%02x%02x%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
        mdns_txt_item_t txt[] = {
            { "mac", mac }, { "friendly_name", nice }, { "version", s_info.version },
            { "platform", "ESP32" }, { "board", "esp32-s3" }, { "network", "wifi" },
        };
        esp_err_t r = mdns_service_add(NULL, "_esphomelib", "_tcp", PORT, txt, sizeof txt / sizeof txt[0]);
        if (r != ESP_OK) { ESP_LOGW(TAG, "mdns: %s", esp_err_to_name(r)); return; }
        s_mdns = true;
    } else if (strcmp(nice, s_friendly) != 0) {
        mdns_service_txt_item_set("_esphomelib", "_tcp", "friendly_name", nice);
    }
    strcpy(s_friendly, nice);
}

static void accept_client(int64_t now)
{
    int fd = accept(s_listen, NULL, NULL);
    if (fd < 0) return;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (s_cl[i].fd >= 0) continue;
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        s_cl[i].fd = fd;
        s_cl[i].last_rx_ms = now;
        esphome_conn_init(&s_cl[i].conn);
        return;
    }
    close(fd);
}

void task_esphome(void *arg)
{
    (void)arg;
    for (int i = 0; i < MAX_CLIENTS; i++) s_cl[i].fd = -1;

    uint8_t m[6];
    esp_read_mac(m, ESP_MAC_WIFI_STA);
    snprintf(s_mac, sizeof s_mac, "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
    s_info = (esphome_info_t){ .name = s_name, .friendly_name = s_friendly, .mac = s_mac,
                               .version = esp_app_get_description()->version };
    bool last_on = false;

    for (;;) {
        if (!config_svc_get()->esphome_enabled) {
            stop_all();
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }
        if (!network_svc_mdns_ready() || (s_listen < 0 && !start_listen())) {
            vTaskDelay(pdMS_TO_TICKS(1000));      // 網路還沒起來
            continue;
        }
        network_svc_get_hostname(s_name, sizeof s_name);
        advertise();

        fd_set rd;
        FD_ZERO(&rd);
        FD_SET(s_listen, &rd);
        int top = s_listen;
        for (int i = 0; i < MAX_CLIENTS; i++)
            if (s_cl[i].fd >= 0) { FD_SET(s_cl[i].fd, &rd); if (s_cl[i].fd > top) top = s_cl[i].fd; }
        struct timeval tv = { .tv_usec = POLL_MS * 1000 };
        int n = select(top + 1, &rd, NULL, NULL, &tv);
        int64_t now = esp_timer_get_time() / 1000;
        if (n < 0) { ESP_LOGW(TAG, "select: %d", errno); stop_all(); vTaskDelay(pdMS_TO_TICKS(1000)); continue; }

        bool on = is_on();
        for (int i = 0; i < MAX_CLIENTS; i++) {
            client_t *c = &s_cl[i];
            if (c->fd < 0) continue;
            esphome_io_t io = { .user = c, .send = io_send, .get_state = io_state, .command = io_command };
            bool ok = true;
            if (n > 0 && FD_ISSET(c->fd, &rd)) {
                uint8_t tmp[128];
                ssize_t r = recv(c->fd, tmp, sizeof tmp, 0);
                if (r > 0) {
                    c->last_rx_ms = now;
                    ok = esphome_conn_feed(&c->conn, &s_info, &io, tmp, (size_t)r);
                } else if (r == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) {
                    ok = false;
                }
            }
            if (ok && on != last_on) ok = esphome_conn_push_state(&c->conn, &io, on);
            if (!ok || now - c->last_rx_ms > IDLE_LIMIT_MS) drop(c);
        }
        last_on = on;
        if (n > 0 && FD_ISSET(s_listen, &rd)) accept_client(now);   // 放最後：新 fd 不在這輪的 rd 裡
    }
}
