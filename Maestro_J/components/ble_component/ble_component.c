#include <stdio.h>
#include "ble_component.h"

// Adv configuration signal
static uint8_t adv_config_done=0;

// Hay un teléfono conectado (provisionando)
static volatile bool client_connected = false;

bool ble_client_connected(void){
    return client_connected;
}

// DEVICE UUID TABLE ARRAY
static uint16_t device_handle_table[DEVICE_IDX_NB];

// Service UUID
static uint8_t service_uuid[16] = {
    /* LSB <--------------------------------------------------------------------------------> MSB */
    //first uuid, 16bit, [12],[13] is the value
    0xfb, 0x34, 0x9b, 0x5f, 0x80, 0x00, 0x00, 0x80, 0x00, 0x10, 0x00, 0x00, 0xFF, 0x00, 0x00, 0x00,
};

// Adv data: solo flags + nombre único (13 bytes). El límite es 31 bytes; con
// UUID de 128 bits, TX power e intervalo de conexión se pasaba (35) y el stack
// descartaba campos
static esp_ble_adv_data_t adv_data = {
    .set_scan_rsp        = false,
    .include_name        = true,
    .include_txpower     = false,
    .min_interval        = 0,
    .max_interval        = 0,
    .appearance          = 0x00,
    .manufacturer_len    = 0,    //TEST_MANUFACTURER_DATA_LEN,
    .p_manufacturer_data = NULL, //test_manufacturer,
    .service_data_len    = 0,
    .p_service_data      = NULL,
    .service_uuid_len    = 0,
    .p_service_uuid      = NULL,
    .flag = (ESP_BLE_ADV_FLAG_GEN_DISC | ESP_BLE_ADV_FLAG_BREDR_NOT_SPT),
};

// Scan response data: UUID del servicio (18 bytes)
static esp_ble_adv_data_t scan_rsp_data = {
    .set_scan_rsp        = true,
    .include_name        = false,
    .include_txpower     = false,
    .min_interval        = 0,
    .max_interval        = 0,
    .appearance          = 0x00,
    .manufacturer_len    = 0, //TEST_MANUFACTURER_DATA_LEN,
    .p_manufacturer_data = NULL, //&test_manufacturer[0],
    .service_data_len    = 0,
    .p_service_data      = NULL,
    .service_uuid_len    = sizeof(service_uuid),
    .p_service_uuid      = service_uuid,
    .flag = 0,
};

// Adv parameters
static esp_ble_adv_params_t adv_params = {
    .adv_int_min         = 0x20,
    .adv_int_max         = 0x40,
    .adv_type            = ADV_TYPE_IND,
    .own_addr_type       = BLE_ADDR_TYPE_PUBLIC,
    .channel_map         = ADV_CHNL_ALL,
    .adv_filter_policy   = ADV_FILTER_ALLOW_SCAN_ANY_CON_ANY,
};

// GATT Profile Instance
struct gatts_profile_inst {
    esp_gatts_cb_t gatts_cb;
    uint16_t gatts_if;
    uint16_t app_id;
    uint16_t conn_id;
    uint16_t service_handle;
    esp_gatt_srvc_id_t service_id;
    uint16_t char_handle;
    esp_bt_uuid_t char_uuid;
    esp_gatt_perm_t perm;
    esp_gatt_char_prop_t property;
    uint16_t descr_handle;
    esp_bt_uuid_t descr_uuid;
};

static void gatts_profile_event_handler(esp_gatts_cb_event_t event,
					esp_gatt_if_t gatts_if, esp_ble_gatts_cb_param_t *param);

/* One gatt-based profile one app_id and one gatts_if, this array will store the gatts_if returned by ESP_GATTS_REG_EVT */
static struct gatts_profile_inst device_profile_tab[PROFILE_NUM] = {
    [PROFILE_APP_IDX] = {
        .gatts_cb = gatts_profile_event_handler,
        .gatts_if = ESP_GATT_IF_NONE,       /* Not get the gatt_if, so initial is ESP_GATT_IF_NONE */
    },
};


/* Service */
static const uint16_t GATTS_SERVICE_UUID            = 0xFF00;   //Lookup for UUID generators
static const uint16_t GATTS_CHAR_UUID_ID        = 0xFF0A;   //Lookup for UUID generators
static const uint16_t GATTS_CHAR_UUID_WIFI_SSID     = 0xA0B2;   //Lookup for UUID generators
static const uint16_t GATTS_CHAR_UUID_WIFI_PSWD     = 0xA0B3;   //Lookup for UUID generators

static const uint16_t primary_service_uuid         = ESP_GATT_UUID_PRI_SERVICE;
static const uint16_t character_declaration_uuid   = ESP_GATT_UUID_CHAR_DECLARE;
//static const uint8_t char_prop_write               = ESP_GATT_CHAR_PROP_BIT_WRITE;
//static const uint8_t char_prop_read                = ESP_GATT_CHAR_PROP_BIT_READ;
static const uint8_t char_prop_read_write          = ESP_GATT_CHAR_PROP_BIT_WRITE | ESP_GATT_CHAR_PROP_BIT_READ;
static const uint8_t char_value[4]                 = {0x11, 0x22, 0x33, 0x44};


/* Full Database Description - Used to add attributes into the database */
static const esp_gatts_attr_db_t gatt_db[DEVICE_IDX_NB] =
{
    // Service Declaration
    [DEVICE_SVC]        =
    {{ESP_GATT_RSP_BY_APP}, {ESP_UUID_LEN_16, (uint8_t *)&primary_service_uuid, ESP_GATT_PERM_READ,
      sizeof(uint16_t), sizeof(GATTS_SERVICE_UUID), (uint8_t *)&GATTS_SERVICE_UUID}},

    /* Characteristic Declaration  ID*/
    [DEVICE_CHAR_ID]      =
    {{ESP_GATT_RSP_BY_APP}, {ESP_UUID_LEN_16, (uint8_t *)&character_declaration_uuid, ESP_GATT_PERM_READ,
      CHAR_DECLARATION_SIZE, CHAR_DECLARATION_SIZE, (uint8_t *)&char_prop_read_write}},

    /* Characteristic Value  ID*/
    [DEVICE_CHAR_VAL_ID]  =
    {{ESP_GATT_RSP_BY_APP}, {ESP_UUID_LEN_16, (uint8_t *)&GATTS_CHAR_UUID_ID, ESP_GATT_PERM_READ | ESP_GATT_PERM_WRITE,
      GATTS_DEMO_CHAR_VAL_LEN_MAX, sizeof(char_value), (uint8_t *)char_value}},

    /* Characteristic Declaration SSID*/
    [DEVICE_CHAR_WIFI_SSID]      =
    {{ESP_GATT_RSP_BY_APP}, {ESP_UUID_LEN_16, (uint8_t *)&character_declaration_uuid, ESP_GATT_PERM_READ,
      CHAR_DECLARATION_SIZE, CHAR_DECLARATION_SIZE, (uint8_t *)&char_prop_read_write}},

    /* Characteristic Value  SSID*/
    [DEVICE_CHAR_VAL_WIFI_SSID]  =
    {{ESP_GATT_RSP_BY_APP}, {ESP_UUID_LEN_16, (uint8_t *)&GATTS_CHAR_UUID_WIFI_SSID, ESP_GATT_PERM_READ | ESP_GATT_PERM_WRITE,
      GATTS_DEMO_CHAR_VAL_LEN_MAX, sizeof(char_value), (uint8_t *)char_value}},

    /* Characteristic Declaration  PSWD*/
    [DEVICE_CHAR_WIFI_PSWD]      =
    {{ESP_GATT_RSP_BY_APP}, {ESP_UUID_LEN_16, (uint8_t *)&character_declaration_uuid, ESP_GATT_PERM_READ,
      CHAR_DECLARATION_SIZE, CHAR_DECLARATION_SIZE, (uint8_t *)&char_prop_read_write}},

    /* Characteristic Value  PSWD*/
    [DEVICE_CHAR_VAL_WIFI_PSWD]  =
    {{ESP_GATT_RSP_BY_APP}, {ESP_UUID_LEN_16, (uint8_t *)&GATTS_CHAR_UUID_WIFI_PSWD, ESP_GATT_PERM_READ | ESP_GATT_PERM_WRITE,
      GATTS_DEMO_CHAR_VAL_LEN_MAX, sizeof(char_value), (uint8_t *)char_value}},


      
};

// Escritura larga (prepare write): se acumula hasta el execute write
static uint8_t  prep_buf[GATTS_DEMO_CHAR_VAL_LEN_MAX];
static uint16_t prep_len = 0;
static uint16_t prep_handle = 0;

/// @brief Find the attribute index of a handle (handles depend on the stack, not fixed)
static int handle_to_idx(uint16_t handle) {
    for (int i = 0; i < DEVICE_IDX_NB; i++) {
        if (device_handle_table[i] == handle) return i;
    }
    return -1;
}

static void restart_cb(void *arg) {
    idj_restart(IDJ_RESTART_BLE_CONFIG);
}

/// @brief Restart after a delay so the GATT response reaches the phone first
static void schedule_restart(void) {
    static esp_timer_handle_t restart_timer = NULL;
    if (restart_timer == NULL) {
        const esp_timer_create_args_t args = {
            .callback = restart_cb,
            .name = "ble_restart",
        };
        if (esp_timer_create(&args, &restart_timer) != ESP_OK) {
            idj_restart(IDJ_RESTART_BLE_CONFIG);
        }
    }
    esp_timer_start_once(restart_timer, 500 * 1000);
}

/// @brief Read event handler for specifi UUID
/// @param gatts_if  GATT interface type
/// @param param GATT server callback parameters
static void handle_read_event(esp_gatt_if_t gatts_if, esp_ble_gatts_cb_param_t *param) {
        esp_gatt_rsp_t rsp = {0};
        esp_gatt_status_t status = ESP_GATT_OK;
        char value[GATTS_DEMO_CHAR_VAL_LEN_MAX + 1] = {0};
        switch (handle_to_idx(param->read.handle))
        {
        case DEVICE_CHAR_VAL_ID:
            ESP_LOGI(BLE_TAG,"READING ID VALUE");
           //Create DEVICE Unique ID, base of the MAC ADDR
            uint8_t mac[6];
            esp_read_mac(mac, ESP_MAC_WIFI_STA);
            snprintf(value, sizeof(value), "%s-%02X%02X", CONFIG_DEVICE_NAME, mac[4], mac[5]);
            break;
        case DEVICE_CHAR_VAL_WIFI_SSID:
            ESP_LOGI(BLE_TAG,"READING WIFI SSID");
            // Sin valor en NVS se responde vacío, nunca se deja al teléfono esperando
            if (read_str_nvs("wifi_ssid", value, sizeof(value)) != ESP_OK){
                ESP_LOGE(BLE_TAG, "SOMETHING GO WRONG READING SSID FROM NVS");
                value[0] = '\0';
            }
            break;
        case DEVICE_CHAR_VAL_WIFI_PSWD:
            ESP_LOGI(BLE_TAG,"READING WIFI PASSWORD");
            if (read_str_nvs("wifi_pswd", value, sizeof(value)) != ESP_OK){
                ESP_LOGE(BLE_TAG, "SOMETHING GO WRONG READING PASSWORD FROM NVS");
                value[0] = '\0';
            }
            break;
        default:
            status = ESP_GATT_INVALID_HANDLE;
            break;
        }

        // Lecturas largas: el teléfono pide el resto con offset (Read Blob)
        size_t len = strlen(value);
        if (status == ESP_GATT_OK && param->read.offset > len) {
            status = ESP_GATT_INVALID_OFFSET;
        }
        if (status == ESP_GATT_OK) {
            rsp.attr_value.handle = param->read.handle;
            rsp.attr_value.offset = param->read.offset;
            rsp.attr_value.len = len - param->read.offset;
            memcpy(rsp.attr_value.value, value + param->read.offset, rsp.attr_value.len);
        }
        esp_ble_gatts_send_response(gatts_if, param->read.conn_id, param->read.trans_id, status, &rsp);
}

/// @brief Apply a complete write (simple or long) to the characteristic
/// @param handle attribute handle
/// @param data written value
/// @param len value length
/// @return GATT status to answer the phone
static esp_gatt_status_t handle_write_event(uint16_t handle, const uint8_t *data, uint16_t len) {
        if (len > GATTS_DEMO_CHAR_VAL_LEN_MAX) {
            return ESP_GATT_INVALID_ATTR_LEN;
        }
        char value[GATTS_DEMO_CHAR_VAL_LEN_MAX + 1];
        memcpy(value, data, len);
        value[len] = '\0';
        switch (handle_to_idx(handle))
        {
        case DEVICE_CHAR_VAL_ID:
            // Restart the device to apply new settings
            ESP_LOGI(BLE_TAG, "RESTART REQUESTED");
            schedule_restart();
            break;
        case DEVICE_CHAR_VAL_WIFI_SSID:
            ESP_LOGI(BLE_TAG, "WIFI SSID WRITE: %s", value);
            if (len == 0 || len > 32) return ESP_GATT_INVALID_ATTR_LEN;
            if (write_str_nvs("wifi_ssid", value) != ESP_OK) return ESP_GATT_INTERNAL_ERROR;
            break;
        case DEVICE_CHAR_VAL_WIFI_PSWD:
            ESP_LOGI(BLE_TAG, "WIFI PASSWORD WRITE");
            if (len > 64) return ESP_GATT_INVALID_ATTR_LEN;
            if (write_str_nvs("wifi_pswd", value) != ESP_OK) return ESP_GATT_INTERNAL_ERROR;
            break;
        default:
            return ESP_GATT_INVALID_HANDLE;
        }
        return ESP_GATT_OK;
}

/// @brief Accumulate a prepare write fragment and echo it back to the phone
/// @param gatts_if  GATT interface type
/// @param param GATT server callback parameters
static void handle_prep_write_event(esp_gatt_if_t gatts_if, esp_ble_gatts_cb_param_t *param) {
        esp_gatt_status_t status = ESP_GATT_OK;
        if (prep_len == 0) {
            prep_handle = param->write.handle;
        }
        if (param->write.handle != prep_handle) {
            status = ESP_GATT_PREPARE_Q_FULL;   // una sola característica por escritura larga
        } else if (param->write.offset != prep_len) {
            status = ESP_GATT_INVALID_OFFSET;
        } else if (param->write.offset + param->write.len > sizeof(prep_buf)) {
            status = ESP_GATT_INVALID_ATTR_LEN;
        } else {
            memcpy(prep_buf + param->write.offset, param->write.value, param->write.len);
            prep_len += param->write.len;
        }

        if (param->write.need_rsp) {
            esp_gatt_rsp_t rsp = {0};
            rsp.attr_value.handle = param->write.handle;
            rsp.attr_value.offset = param->write.offset;
            rsp.attr_value.len = param->write.len;
            memcpy(rsp.attr_value.value, param->write.value, param->write.len);
            esp_ble_gatts_send_response(gatts_if, param->write.conn_id, param->write.trans_id, status, &rsp);
        }
}

/// @brief GAP event handler
/// @param event GAP BLE callback event type
/// @param param GAP callback parameters
static void gap_event_handler(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t *param)
{
    switch (event) {
        case ESP_GAP_BLE_ADV_DATA_SET_COMPLETE_EVT:
            adv_config_done &= (~ADV_CONFIG_FLAG);
            if (adv_config_done == 0){
                esp_ble_gap_start_advertising(&adv_params);
            }
            break;
        case ESP_GAP_BLE_SCAN_RSP_DATA_SET_COMPLETE_EVT:
            adv_config_done &= (~SCAN_RSP_CONFIG_FLAG);
            if (adv_config_done == 0){
                esp_ble_gap_start_advertising(&adv_params);
            }
            break;
        case ESP_GAP_BLE_ADV_START_COMPLETE_EVT:
            /* advertising start complete event to indicate advertising start successfully or failed */
            if (param->adv_start_cmpl.status != ESP_BT_STATUS_SUCCESS) {
                ESP_LOGE(BLE_TAG, "advertising start failed");
            }else{
                ESP_LOGI(BLE_TAG, "advertising start successfully");
            }
            break;
        case ESP_GAP_BLE_ADV_STOP_COMPLETE_EVT:
            if (param->adv_stop_cmpl.status != ESP_BT_STATUS_SUCCESS) {
                ESP_LOGE(BLE_TAG, "Advertising stop failed");
            }
            else {
                ESP_LOGI(BLE_TAG, "Stop adv successfully");
            }
            break;
        case ESP_GAP_BLE_UPDATE_CONN_PARAMS_EVT:
            ESP_LOGI(BLE_TAG, "update connection params status = %d, min_int = %d, max_int = %d,conn_int = %d,latency = %d, timeout = %d",
                  param->update_conn_params.status,
                  param->update_conn_params.min_int,
                  param->update_conn_params.max_int,
                  param->update_conn_params.conn_int,
                  param->update_conn_params.latency,
                  param->update_conn_params.timeout);
            break;
        default:
            break;
    }
}

/// @brief GATT profile event handler
/// @param event GATT Server callback function events
/// @param gatts_if GATT interface type
/// @param param GATT server callback parameters
static void gatts_profile_event_handler(esp_gatts_cb_event_t event, esp_gatt_if_t gatts_if, esp_ble_gatts_cb_param_t *param)
{
    switch (event) {
        case ESP_GATTS_REG_EVT:{
            // Nombre único por equipo (igual que el tópico MQTT): IDJ-XXXX
            char dev_name[16];
            uint8_t mac[6];
            esp_read_mac(mac, ESP_MAC_WIFI_STA);
            snprintf(dev_name, sizeof(dev_name), "%s-%02X%02X", CONFIG_DEVICE_NAME, mac[4], mac[5]);
            esp_err_t set_dev_name_ret = esp_ble_gap_set_device_name(dev_name);
            if (set_dev_name_ret){
                ESP_LOGE(BLE_TAG, "set device name failed, error code = %x", set_dev_name_ret);
            }
            //config adv data
            esp_err_t ret = esp_ble_gap_config_adv_data(&adv_data);
            if (ret){
                ESP_LOGE(BLE_TAG, "config adv data failed, error code = %x", ret);
            }
            adv_config_done |= ADV_CONFIG_FLAG;
            //config scan response data
            ret = esp_ble_gap_config_adv_data(&scan_rsp_data);
            if (ret){
                ESP_LOGE(BLE_TAG, "config scan response data failed, error code = %x", ret);
            }
            adv_config_done |= SCAN_RSP_CONFIG_FLAG;
            esp_err_t create_attr_ret = esp_ble_gatts_create_attr_tab(gatt_db, gatts_if, DEVICE_IDX_NB, SVC_INST_ID);
            if (create_attr_ret){
                ESP_LOGE(BLE_TAG, "create attr table failed, error code = %x", create_attr_ret);
            }
        }
       	    break;
        case ESP_GATTS_READ_EVT:
            ESP_LOGI(BLE_TAG, "ESP_GATTS_READ_EVT");
            handle_read_event(gatts_if, param);
       	    break;
        case ESP_GATTS_WRITE_EVT:
            ESP_LOGI(BLE_TAG, "WRITE_EVT, handle = %d, value len = %d, prep = %d", param->write.handle, param->write.len, param->write.is_prep);
            if (!param->write.is_prep){
                esp_gatt_status_t status = handle_write_event(param->write.handle, param->write.value, param->write.len);
                if (param->write.need_rsp){
                        esp_ble_gatts_send_response(gatts_if, param->write.conn_id, param->write.trans_id, status, NULL);
                }
            } else {
                handle_prep_write_event(gatts_if, param);
            }
      	    break;
        case ESP_GATTS_EXEC_WRITE_EVT:{
            // the length of gattc prepare write data must be less than GATTS_DEMO_CHAR_VAL_LEN_MAX.
            ESP_LOGI(BLE_TAG, "ESP_GATTS_EXEC_WRITE_EVT, flag = %d, len = %d", param->exec_write.exec_write_flag, prep_len);
            esp_gatt_status_t status = ESP_GATT_OK;
            if (param->exec_write.exec_write_flag == ESP_GATT_PREP_WRITE_EXEC && prep_len > 0) {
                status = handle_write_event(prep_handle, prep_buf, prep_len);
            }
            prep_len = 0;
            esp_ble_gatts_send_response(gatts_if, param->exec_write.conn_id, param->exec_write.trans_id, status, NULL);
            break;
        }
        case ESP_GATTS_MTU_EVT:
            ESP_LOGI(BLE_TAG, "ESP_GATTS_MTU_EVT, MTU %d", param->mtu.mtu);
            break;
        case ESP_GATTS_CONF_EVT:
            ESP_LOGI(BLE_TAG, "ESP_GATTS_CONF_EVT, status = %d, attr_handle %d", param->conf.status, param->conf.handle);
            break;
        case ESP_GATTS_START_EVT:
            ESP_LOGI(BLE_TAG, "SERVICE_START_EVT, status %d, service_handle %d", param->start.status, param->start.service_handle);
            break;
        case ESP_GATTS_CONNECT_EVT:
            ESP_LOGI(BLE_TAG, "ESP_GATTS_CONNECT_EVT, conn_id = %d", param->connect.conn_id);
            client_connected = true;
            ESP_LOGI(BLE_TAG, "BLE TX power level: conn=%d",
                     esp_ble_tx_power_get(ESP_BLE_PWR_TYPE_CONN_HDL0));
            esp_log_buffer_hex(BLE_TAG, param->connect.remote_bda, 6);
            esp_ble_conn_update_params_t conn_params = {0};
            memcpy(conn_params.bda, param->connect.remote_bda, sizeof(esp_bd_addr_t));
            /* For the iOS system, please refer to Apple official documents about the BLE connection parameters restrictions. */
            conn_params.latency = 0;
            conn_params.max_int = 0x20;    // max_int = 0x20*1.25ms = 40ms
            conn_params.min_int = 0x10;    // min_int = 0x10*1.25ms = 20ms
            conn_params.timeout = 600;    // timeout = 600*10ms = 6000ms, tolera huecos por coexistencia con Wi-Fi
            //start sent the update connection parameters to the peer device.
            esp_ble_gap_update_conn_params(&conn_params);
            break;
        case ESP_GATTS_DISCONNECT_EVT:
            ESP_LOGI(BLE_TAG, "ESP_GATTS_DISCONNECT_EVT, reason = 0x%x", param->disconnect.reason);
            client_connected = false;
            prep_len = 0;
            esp_ble_gap_start_advertising(&adv_params);
            break;
        case ESP_GATTS_CREAT_ATTR_TAB_EVT:{
            if (param->add_attr_tab.status != ESP_GATT_OK){
                ESP_LOGE(BLE_TAG, "create attribute table failed, error code=0x%x", param->add_attr_tab.status);
            }
            else if (param->add_attr_tab.num_handle != DEVICE_IDX_NB){
                ESP_LOGE(BLE_TAG, "create attribute table abnormally, num_handle (%d) \
                        doesn't equal to HRS_IDX_NB(%d)", param->add_attr_tab.num_handle, DEVICE_IDX_NB);
            }
            else {
                ESP_LOGI(BLE_TAG, "create attribute table successfully, the number handle = %d",param->add_attr_tab.num_handle);
                memcpy(device_handle_table, param->add_attr_tab.handles, sizeof(device_handle_table));
                esp_ble_gatts_start_service(device_handle_table[DEVICE_SVC]);
            }
            break;
        }
        case ESP_GATTS_STOP_EVT:
        case ESP_GATTS_OPEN_EVT:
        case ESP_GATTS_CANCEL_OPEN_EVT:
        case ESP_GATTS_CLOSE_EVT:
        case ESP_GATTS_LISTEN_EVT:
        case ESP_GATTS_CONGEST_EVT:
        case ESP_GATTS_UNREG_EVT:
        case ESP_GATTS_DELETE_EVT:
        default:
            break;
    }
}

/// @brief GATT Event handler
/// @param event GATT Server callback function events
/// @param gatts_if GATT interface type
/// @param param Gatt server callback parameters
static void gatts_event_handler(esp_gatts_cb_event_t event, esp_gatt_if_t gatts_if, esp_ble_gatts_cb_param_t *param)
{

    /* If event is register event, store the gatts_if for each profile */
    if (event == ESP_GATTS_REG_EVT) {
        if (param->reg.status == ESP_GATT_OK) {
            device_profile_tab[PROFILE_APP_IDX].gatts_if = gatts_if;
        } else {
            ESP_LOGE(BLE_TAG, "reg app failed, app_id %04x, status %d",
                    param->reg.app_id,
                    param->reg.status);
            return;
        }
    }
    do {
        int idx;
        for (idx = 0; idx < PROFILE_NUM; idx++) {
            /* ESP_GATT_IF_NONE, not specify a certain gatt_if, need to call every profile cb function */
            if (gatts_if == ESP_GATT_IF_NONE || gatts_if == device_profile_tab[idx].gatts_if) {
                if (device_profile_tab[idx].gatts_cb) {
                    device_profile_tab[idx].gatts_cb(event, gatts_if, param);
                }
            }
        }
    } while (0);
}

/// @brief Enable Bluetooth and advertisement BLE Service
void ble_init(){
    esp_err_t ret;

    esp_bluedroid_status_t ble_status = esp_bluedroid_get_status();
    ESP_LOGI(BLE_TAG, "BLUEDROID STATUS %d", ble_status);
    if (ble_status == ESP_BLUEDROID_STATUS_ENABLED)
    {
        ESP_LOGI(BLE_TAG,"Bluetooth already enable");
        return;
    }

    // Release memory used by Classic Bluetooth if not needed
    ret = esp_bt_controller_mem_release(ESP_BT_MODE_CLASSIC_BT);
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(BLE_TAG, "Memory release failed: %s", esp_err_to_name(ret));
        return;
    }

    esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    ret = esp_bt_controller_init(&bt_cfg);
    if (ret) {
        ESP_LOGE(BLE_TAG, "%s enable controller failed: %s", __func__, esp_err_to_name(ret));
        return;
    }

    ret = esp_bt_controller_enable(ESP_BT_MODE_BLE);
    if (ret) {
        ESP_LOGE(BLE_TAG, "%s enable controller failed: %s", __func__, esp_err_to_name(ret));
        return;
    }

    // ADV explícito y DEFAULT para las conexiones. CONN_HDLx no se puede fijar
    // antes de que exista la conexión (falla y devuelve 255)
    ret = esp_ble_tx_power_set(ESP_BLE_PWR_TYPE_ADV, BLE_TX_POWER_LEVEL);
    if (ret) {
        ESP_LOGW(BLE_TAG, "set adv tx power failed: %s", esp_err_to_name(ret));
    }
    ret = esp_ble_tx_power_set(ESP_BLE_PWR_TYPE_DEFAULT, BLE_TX_POWER_LEVEL);
    if (ret) {
        ESP_LOGW(BLE_TAG, "set default tx power failed: %s", esp_err_to_name(ret));
    }
    ESP_LOGI(BLE_TAG, "BLE TX power level: adv=%d default=%d",
             esp_ble_tx_power_get(ESP_BLE_PWR_TYPE_ADV),
             esp_ble_tx_power_get(ESP_BLE_PWR_TYPE_DEFAULT));
    esp_bluedroid_config_t bldroid_cfg = BT_BLUEDROID_INIT_CONFIG_DEFAULT();
    ret = esp_bluedroid_init_with_cfg(&bldroid_cfg);
    if (ret) {
        ESP_LOGE(BLE_TAG, "%s init bluetooth failed: %s", __func__, esp_err_to_name(ret));
        return;
    }

    ret = esp_bluedroid_enable();
    if (ret) {
        ESP_LOGE(BLE_TAG, "%s enable bluetooth failed: %s", __func__, esp_err_to_name(ret));
        return;
    }

    ret = esp_ble_gatts_register_callback(gatts_event_handler);
    if (ret){
        ESP_LOGE(BLE_TAG, "gatts register error, error code = %x", ret);
        return;
    }

    ret = esp_ble_gap_register_callback(gap_event_handler);
    if (ret){
        ESP_LOGE(BLE_TAG, "gap register error, error code = %x", ret);
        return;
    }

    ret = esp_ble_gatts_app_register(ESP_APP_ID);
    if (ret){
        ESP_LOGE(BLE_TAG, "gatts app register error, error code = %x", ret);
        return;
    }

    esp_err_t local_mtu_ret = esp_ble_gatt_set_local_mtu(500);
    if (local_mtu_ret){
        ESP_LOGE(BLE_TAG, "set local  MTU failed, error code = %x", local_mtu_ret);
    }
}

/// @brief Disable Bluetooth and advertisement BLE Service
void ble_deinit(){
    esp_err_t ret;

    esp_bluedroid_status_t ble_status = esp_bluedroid_get_status();
    ESP_LOGI(BLE_TAG, "BLUEDROID STATUS %d", ble_status);
    if (ble_status == ESP_BLUEDROID_STATUS_UNINITIALIZED || ble_status == ESP_BLUEDROID_STATUS_INITIALIZED)
    {
        ESP_LOGI(BLE_TAG,"Bluetooth not initialized");
        return;
    }

    client_connected = false;

    // Disable Bluedroid
    ret = esp_bluedroid_disable();
    if (ret) {
        ESP_LOGE(BLE_TAG, "%s disable bluetooth failed: %s", __func__, esp_err_to_name(ret));
    }

    // Deinitialize Bluedroid
    ret = esp_bluedroid_deinit();
    if (ret) {
        ESP_LOGE(BLE_TAG, "%s deinit bluetooth failed: %s", __func__, esp_err_to_name(ret));
    }

    // Disable BT controller
    ret = esp_bt_controller_disable();
    if (ret) {
        ESP_LOGE(BLE_TAG, "%s disable controller failed: %s", __func__, esp_err_to_name(ret));
    }

    // Deinitialize BT controller
    ret = esp_bt_controller_deinit();
    if (ret) {
        ESP_LOGE(BLE_TAG, "%s deinit controller failed: %s", __func__, esp_err_to_name(ret));
    }

}