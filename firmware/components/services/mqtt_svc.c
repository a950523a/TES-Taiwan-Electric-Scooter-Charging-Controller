#include "services/mqtt_svc.h"
#include "services/event_bus.h"
#include "services/config_svc.h"
#include "drivers/psu_driver.h"
#include "tes_protocol/tes_sm.h"
#include "tes_protocol/tes_types.h"
#include "mqtt_client.h"
#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <string.h>
#include <stdio.h>
#include <stdbool.h>
#include <stdatomic.h>

// IPC objects owned by main.c
extern tes_snapshot_t    g_snapshot;
extern SemaphoreHandle_t g_snapshot_mutex;
extern QueueHandle_t     g_btn_event_queue;

// 由 main.c 提供：自行結束的任務要在 vTaskDelete 前註銷 handle，
// 否則 task_monitor 會讀到懸空指標
extern void g_task_unregister_self(void);

static const char *TAG = "mqtt_svc";

static esp_mqtt_client_handle_t s_client         = NULL;
// 註：不要用 ATOMIC_VAR_INIT()，該巨集在 C17 已棄用、C23 移除。
// atomic_bool 用一般初始式即可（靜態變數本來就會零初始化）。
static atomic_bool              s_mqtt_connected  = false;

// Topic buffers — written once at task start, read by event handler (both static)
static char s_topic_status[176];
static char s_topic_cmd[176];

bool mqtt_svc_is_connected(void)
{
    return atomic_load(&s_mqtt_connected);
}

static const char *state_str(tes_state_t s)
{
    switch (s) {
    case TES_STATE_IDLE:           return "idle";
    case TES_STATE_PARAM_EXCHANGE: return "connecting";
    case TES_STATE_PRE_CHARGE:     return "pre_charge";
    case TES_STATE_CHARGING:       return "charging";
    case TES_STATE_ENDING:         return "ending";
    case TES_STATE_FAULT:          return "fault";
    case TES_STATE_EMERGENCY:      return "emergency";
    case TES_STATE_FINALIZE:       return "finalizing";
    default:                       return "unknown";
    }
}

extern volatile float g_session_ah;   // task_tes_sm.c

static int build_status_json(char *buf, size_t len)
{
    tes_snapshot_t snap = {0};
    if (xSemaphoreTake(g_snapshot_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        snap = g_snapshot;
        xSemaphoreGive(g_snapshot_mutex);
    }
    return snprintf(buf, len,
        "{\"state\":\"%s\",\"voltage\":%.1f,\"current\":%.1f,"
        "\"power_w\":%.1f,\"energy_wh\":%.2f,\"psu_connected\":%s,\"psu_approx\":%s,"
        "\"soc\":%d,\"target_soc\":%d,"
        "\"elapsed_seconds\":%lu,\"remaining_seconds\":%lu,"
        "\"fault\":%s,\"charge_complete\":%s,\"timer_running\":%s,"
        "\"remote_cmd\":%s,\"stop_mode\":%d,\"stop_energy\":%.1f,\"ah\":%.2f}",
        state_str(snap.state),
        snap.output_voltage, snap.output_current,
        snap.output_voltage * snap.output_current, snap.energy_wh,
        snap.psu_connected   ? "true" : "false",
        psu_driver_get_status().approx ? "true" : "false",   // 藍牙控制板的讀值：App 標「約略」
        (int)snap.soc, (int)snap.target_soc,
        (unsigned long)snap.elapsed_seconds,
        (unsigned long)snap.remaining_seconds,
        snap.fault_latched   ? "true" : "false",
        snap.charge_complete ? "true" : "false",
        snap.timer_running   ? "true" : "false",
        // 有沒有訂閱 cmd：App 在外面讀不到 /config，靠這個決定要不要顯示遠端啟停。
        // 以連線時的設定為準（訂閱只在 MQTT_EVENT_CONNECTED 做）——改了開關要重新啟動才生效，
        // 這裡報的是 config 值，所以重開前可能和實際訂閱不一致
        config_svc_get()->mqtt_cmd_enabled ? "true" : "false",
        // 停止條件：App 在外面也要能畫「已充入 / 目標 kWh」（2026-10-17）
        (int)config_svc_get()->stop_mode, config_svc_get()->stop_energy_wh / 1000.0,
        // 本次充入 Ah（2026-10-22）
        (double)g_session_ah);
}

static void mqtt_event_handler(void *arg, esp_event_base_t base,
                               int32_t event_id, void *event_data)
{
    (void)arg; (void)base;
    esp_mqtt_event_handle_t evt = (esp_mqtt_event_handle_t)event_data;

    switch ((esp_mqtt_event_id_t)event_id) {
    case MQTT_EVENT_CONNECTED:
        ESP_LOGI(TAG, "connected to broker");
        atomic_store(&s_mqtt_connected, true);
        // 只有啟用遠端指令才訂閱。沒訂閱就沒有任何路徑能從 broker 操作充電器，
        // 狀態發佈不受影響。
        if (config_svc_get()->mqtt_cmd_enabled) {
            esp_mqtt_client_subscribe(evt->client, s_topic_cmd, 1);
        } else {
            ESP_LOGI(TAG, "remote command disabled — status publish only");
        }
        {
            char buf[480];
            build_status_json(buf, sizeof(buf));
            esp_mqtt_client_publish(evt->client, s_topic_status, buf, 0, 0, 1);
        }
        break;

    case MQTT_EVENT_DISCONNECTED:
        ESP_LOGI(TAG, "disconnected from broker");
        atomic_store(&s_mqtt_connected, false);
        break;

    case MQTT_EVENT_DATA:
        if (evt->data_len > 0 && evt->topic_len > 0) {
            if ((int)strlen(s_topic_cmd) == evt->topic_len &&
                memcmp(s_topic_cmd, evt->topic, evt->topic_len) == 0)
            {
                char data[64] = {0};
                int n = evt->data_len < (int)(sizeof(data) - 1)
                        ? evt->data_len : (int)(sizeof(data) - 1);
                memcpy(data, evt->data, n);

                uint8_t btn = 0xFF;
                if      (strstr(data, "\"start\"")) btn = EVT_BUTTON_START;
                else if (strstr(data, "\"stop\""))  btn = EVT_BUTTON_STOP;

                if (btn != 0xFF) {
                    xQueueSend(g_btn_event_queue, &btn, 0);
                    ESP_LOGI(TAG, "remote cmd: %s",
                             btn == EVT_BUTTON_START ? "start" : "stop");
                }
            }
        }
        break;

    case MQTT_EVENT_ERROR:
        ESP_LOGW(TAG, "mqtt error event");
        break;

    default:
        break;
    }
}

esp_err_t mqtt_svc_init(void)
{
    return ESP_OK;
}

void task_mqtt(void *arg)
{
    (void)arg;

    const charger_config_t *cfg = config_svc_get();
    if (cfg->mqtt_broker_url[0] == '\0') {
        ESP_LOGI(TAG, "not configured, task exiting");
        g_task_unregister_self();
        vTaskDelete(NULL);
        return;
    }

    snprintf(s_topic_status, sizeof(s_topic_status),
             "%s/status", cfg->mqtt_topic_prefix);
    snprintf(s_topic_cmd, sizeof(s_topic_cmd),
             "%s/cmd", cfg->mqtt_topic_prefix);

    static const char lwt_msg[] = "{\"state\":\"offline\"}";

    esp_mqtt_client_config_t mqtt_cfg = {
        .broker.address.uri          = cfg->mqtt_broker_url,
        // 讓 mqtts:// 可用。沒有 CA 來源的話 TLS 連線會直接失敗，使用者就只能
        // 退回明文的 mqtt://。帳號密碼可直接寫進 URI：mqtts://user:pass@host:8883
        .broker.verification.crt_bundle_attach = esp_crt_bundle_attach,
        .session.last_will.topic     = s_topic_status,
        .session.last_will.msg       = lwt_msg,
        .session.last_will.msg_len   = sizeof(lwt_msg) - 1,
        .session.last_will.qos       = 0,
        .session.last_will.retain    = 1,
    };

    s_client = esp_mqtt_client_init(&mqtt_cfg);
    if (!s_client) {
        ESP_LOGE(TAG, "client_init failed");
        g_task_unregister_self();
        vTaskDelete(NULL);
        return;
    }

    esp_mqtt_client_register_event(s_client, ESP_EVENT_ANY_ID,
                                   mqtt_event_handler, NULL);
    esp_mqtt_client_start(s_client);

    QueueHandle_t eq = event_bus_subscribe();
    if (!eq) {
        // 仍可定期發佈狀態，只是不再對狀態變化做即時推送
        ESP_LOGE(TAG, "event_bus_subscribe failed — periodic publish only");
    }
    charger_event_t evt;
    tes_state_t last_state = TES_STATE_IDLE;

    for (;;) {
        // Publish more frequently during charging
        TickType_t timeout = (last_state == TES_STATE_CHARGING)
                             ? pdMS_TO_TICKS(10000)
                             : pdMS_TO_TICKS(30000);

        bool got_evt = false;
        if (eq) {
            got_evt = xQueueReceive(eq, &evt, timeout) == pdTRUE;
        } else {
            vTaskDelay(timeout);
        }

        if (got_evt && evt.type == EVT_TES_STATE_CHANGED) {
            last_state = (tes_state_t)evt.payload[0];
        }

        if (!atomic_load(&s_mqtt_connected)) continue;

        char buf[480];
        build_status_json(buf, sizeof(buf));
        esp_mqtt_client_publish(s_client, s_topic_status, buf, 0, 0, 1);
    }
}
