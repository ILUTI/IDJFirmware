#include <stdio.h>
#include <string.h>
#include "mqtt_component.h"


esp_mqtt_client_handle_t mqtt_client;
bool mqtt_status = false;
bool first_time = false;

// Reinicio remoto: GIO/<DEVICE>-XXXX/reset con payload "RESET"
static char reset_topic[32];
// Log y diagnóstico: GIO/<DEVICE>-XXXX/log y GIO/<DEVICE>-XXXX/diag
static char log_topic[40];
static char diag_topic[40];

static volatile uint32_t s_conexiones = 0;
static volatile uint32_t s_pedidos = 0;

const char *mqtt_device_id(void)
{
    static char id[24] = "";
    if (id[0] == '\0') {
        uint8_t mac[6] = {0};
        esp_read_mac(mac, ESP_MAC_WIFI_STA);
        snprintf(id, sizeof(id), "%s-%02X%02X", CONFIG_DEVICE_NAME, mac[4], mac[5]);
    }
    return id;
}

uint32_t mqtt_conexiones(void)
{
    return s_conexiones;
}

uint32_t mqtt_tomar_pedidos(void)
{
    return __atomic_exchange_n(&s_pedidos, 0, __ATOMIC_SEQ_CST);
}

static bool es_topic(esp_mqtt_event_handle_t event, const char *topic)
{
    return event->topic_len == (int)strlen(topic) &&
           strncmp(event->topic, topic, event->topic_len) == 0;
}

static bool es_payload(esp_mqtt_event_handle_t event, const char *texto)
{
    return event->data_len == (int)strlen(texto) &&
           strncmp(event->data, texto, event->data_len) == 0;
}

static void diag_comando(esp_mqtt_event_handle_t event)
{
    uint32_t pedido = 0;
    if (es_payload(event, "DIAG"))                  pedido = MQTT_PEDIDO_DIAG;
    else if (es_payload(event, "TEST"))             pedido = MQTT_PEDIDO_TEST;
    else if (es_payload(event, "TEST_ESCLAVOS"))    pedido = MQTT_PEDIDO_TEST_ESCLAVOS;
    else if (es_payload(event, "BASELINE"))         pedido = MQTT_PEDIDO_BASE;
    else if (es_payload(event, "BASELINE_BORRAR"))  pedido = MQTT_PEDIDO_BASE_BORRAR;
    else if (es_payload(event, "HISTORIAL_BORRAR")) pedido = MQTT_PEDIDO_HIST_BORRAR;
    if (pedido == 0) {
        ESP_LOGW(MQTT_TAG, "Comando de diag inválido: %.*s", event->data_len, event->data);
        return;
    }
    __atomic_fetch_or(&s_pedidos, pedido, __ATOMIC_SEQ_CST);
}

static void restart_cb(void *arg)
{
    idj_restart(IDJ_RESTART_MQTT_RESET);
}

/// @brief Restart after a delay so the PUBACK and logs go out first
static void schedule_restart(void)
{
    static esp_timer_handle_t restart_timer = NULL;
    if (restart_timer == NULL) {
        const esp_timer_create_args_t args = {
            .callback = restart_cb,
            .name = "mqtt_restart",
        };
        if (esp_timer_create(&args, &restart_timer) != ESP_OK) {
            idj_restart(IDJ_RESTART_MQTT_RESET);
        }
    }
    esp_timer_start_once(restart_timer, 500 * 1000);
}
static void log_error_if_nonzero(const char *message, int error_code)
{
    if (error_code != 0) {
        ESP_LOGE(MQTT_TAG, "Last error %s: 0x%x", message, error_code);
    }
}


/*
 * @brief Event handler registered to receive MQTT events
 *
 *  This function is called by the MQTT client event loop.
 *
 * @param handler_args user data registered to the event.
 * @param base Event base for the handler(always MQTT Base in this example).
 * @param event_id The id for the received event.
 * @param event_data The data for the event, esp_mqtt_event_handle_t.
 */
static void mqtt_event_handler(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data)
{
    ESP_LOGD(MQTT_TAG, "Event dispatched from event loop base=%s, event_id=%" PRIi32 "", base, event_id);
    esp_mqtt_event_handle_t event = event_data;
    esp_mqtt_client_handle_t client = event->client;
    switch ((esp_mqtt_event_id_t)event_id) {
    case MQTT_EVENT_CONNECTED:
        ESP_LOGI(MQTT_TAG, "MQTT_EVENT_CONNECTED");
        mqtt_status = true;
        s_conexiones++;
        char topic[16];
        uint8_t mac[6];
        esp_read_mac(mac, ESP_MAC_WIFI_STA);
        sprintf(topic, "GIO/%s-%02X%02X/+/", CONFIG_DEVICE_NAME, mac[4], mac[5]);
        //Subscribe to device topic
        esp_mqtt_client_subscribe(client,topic,0);
        esp_mqtt_client_subscribe(client, reset_topic, 1);
        esp_mqtt_client_subscribe(client, log_topic, 1);
        esp_mqtt_client_subscribe(client, diag_topic, 1);
        if (! first_time){
            //This is the first time
            //Publish some message to received configurations
            sprintf(topic, "GIO/%s-%02X%02X", CONFIG_DEVICE_NAME, mac[4], mac[5]);
            cJSON *msg = cJSON_CreateObject();
            cJSON_AddBoolToObject(msg, "active", false);
            char *json_string = cJSON_Print(msg);
            esp_mqtt_client_publish(client, topic, json_string, 0, 1, 1);
            first_time = true;
            free(json_string);
        }
        break;

    case MQTT_EVENT_DISCONNECTED:
        if (mqtt_status == true){
            ESP_LOGI(MQTT_TAG, "MQTT_EVENT_DISCONNECTED, BUT DEVICE WAS CONNECTED. (Maybe Wifi error restart ESP)");
            idj_restart(IDJ_RESTART_MQTT_PERDIDO);
        }
        ESP_LOGI(MQTT_TAG, "MQTT_EVENT_DISCONNECTED");
        mqtt_status = false;
        break;

    case MQTT_EVENT_SUBSCRIBED:
        ESP_LOGI(MQTT_TAG, "MQTT_EVENT_SUBSCRIBED, msg_id=%d", event->msg_id);
        break;
    case MQTT_EVENT_UNSUBSCRIBED:
        ESP_LOGI(MQTT_TAG, "MQTT_EVENT_UNSUBSCRIBED, msg_id=%d", event->msg_id);
        break;
    case MQTT_EVENT_PUBLISHED:
        ESP_LOGI(MQTT_TAG, "MQTT_EVENT_PUBLISHED, msg_id=%d", event->msg_id);
        break;
    case MQTT_EVENT_DATA:
        ESP_LOGI(MQTT_TAG, "MQTT_EVENT_DATA");
        // Un comando retenido se repetiría en cada reconexión
        if ((es_topic(event, log_topic) || es_topic(event, diag_topic)) && event->retain) {
            ESP_LOGW(MQTT_TAG, "Ignoring retained command on %.*s", event->topic_len, event->topic);
            break;
        }
        if (es_topic(event, log_topic)) {
            mqtt_log_comando(event->data, event->data_len);
            break;
        }
        if (es_topic(event, diag_topic)) {
            diag_comando(event);
            break;
        }
        if (es_topic(event, reset_topic)) {
            // Un mensaje retenido llegaría en cada reconexión: reinicio en bucle
            if (event->retain) {
                ESP_LOGW(MQTT_TAG, "Ignoring retained reset message");
                break;
            }
            if (event->data_len == 5 && strncmp(event->data, "RESET", 5) == 0) {
                ESP_LOGW(MQTT_TAG, "RESET REQUESTED BY MQTT, RESTARTING...");
                schedule_restart();
            } else {
                ESP_LOGW(MQTT_TAG, "Invalid reset payload: %.*s", event->data_len, event->data);
            }
        }
        break;
    case MQTT_EVENT_ERROR:
        ESP_LOGE(MQTT_TAG, "MQTT_EVENT_ERROR");
        if (event->error_handle->error_type == MQTT_ERROR_TYPE_TCP_TRANSPORT) {
            log_error_if_nonzero("reported from esp-tls", event->error_handle->esp_tls_last_esp_err);
            log_error_if_nonzero("reported from tls stack", event->error_handle->esp_tls_stack_err);
            log_error_if_nonzero("captured as transport's socket errno",  event->error_handle->esp_transport_sock_errno);
            ESP_LOGI(MQTT_TAG, "Last errno string (%s)", strerror(event->error_handle->esp_transport_sock_errno));
            esp_mqtt_client_disconnect(client);
        }
        break;
    default:
        ESP_LOGI(MQTT_TAG, "Other event id:%d", event->event_id);
        break;
    }
}

/// @brief MQTT Start App 
void mqtt_app_start(void)
{
    //Create Unique ID, base of the MAC ADDR
    uint8_t mac[6];
    char id_string[9];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    sprintf(id_string, "IDJ-%02x%02X", mac[4], mac[5]);
    snprintf(reset_topic, sizeof(reset_topic), "GIO/%s/reset", mqtt_device_id());
    snprintf(log_topic, sizeof(log_topic), "GIO/%s/log", mqtt_device_id());
    snprintf(diag_topic, sizeof(diag_topic), "GIO/%s/diag", mqtt_device_id());
    esp_mqtt_client_config_t mqtt_cfg = {
        .broker = {
            .address = {
                .hostname = BROKER,
                .port = 1883,
                .transport = MQTT_TRANSPORT_OVER_TCP,
            },
            .verification = {
                .skip_cert_common_name_check = true,
                .use_global_ca_store = false,
            },
        },
        .credentials = {
            .username = "gio-ecosystem",
            .client_id = id_string,
            .authentication = {
                .password = "gio-device"
            },
        },
        .session = {
            .last_will = {
                .topic = "last/will/topic",
                .msg = id_string,
                .msg_len = sizeof(id_string),
                .qos = 1,
                .retain = 0,
            },
            .disable_clean_session = false,
            .keepalive = 30,
            .protocol_ver = MQTT_PROTOCOL_V_3_1_1,
        },
        .network = {
            .reconnect_timeout_ms = 5000,
            .timeout_ms = 5000,
            .disable_auto_reconnect = false,
        },
        .task = {
            .priority = 10,
            .stack_size = 4096*4,
        },
        .buffer = {
            .size = 1024*4,
            .out_size = 4096*4,
        },
        .outbox = {
            .limit = 8192,
        },
    };

    mqtt_client = esp_mqtt_client_init(&mqtt_cfg);
    esp_mqtt_client_register_event(mqtt_client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
    esp_mqtt_client_start(mqtt_client);
}