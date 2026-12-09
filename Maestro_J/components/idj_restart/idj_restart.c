#include "idj_restart.h"
#include <stdint.h>
#include "esp_attr.h"
#include "esp_system.h"

#define RESTART_MAGIC 0x49444A52u   /* "IDJR" */

RTC_NOINIT_ATTR static uint32_t s_magic;
RTC_NOINIT_ATTR static uint32_t s_causa;
static idj_restart_t s_anterior = IDJ_RESTART_NINGUNO;

void idj_restart_init(void)
{
    // RTC_NOINIT conserva el valor tras esp_restart(), pero trae basura
    // después de un encendido: solo vale con la marca y un reinicio por SW
    if (s_magic == RESTART_MAGIC && esp_reset_reason() == ESP_RST_SW &&
        s_causa > IDJ_RESTART_NINGUNO && s_causa < IDJ_RESTART_MAX)
        s_anterior = (idj_restart_t)s_causa;
    s_magic = 0;
    s_causa = IDJ_RESTART_NINGUNO;
}

void idj_restart(idj_restart_t causa)
{
    s_causa = causa;
    s_magic = RESTART_MAGIC;
    esp_restart();
}

idj_restart_t idj_restart_anterior_causa(void)
{
    return s_anterior;
}

const char *idj_restart_anterior(void)
{
    return idj_restart_nombre(s_anterior);
}

const char *idj_restart_nombre(idj_restart_t causa)
{
    switch (causa) {
    case IDJ_RESTART_MQTT_RESET:    return "mqtt_reset";
    case IDJ_RESTART_MQTT_PERDIDO:  return "mqtt_perdido";
    case IDJ_RESTART_FIN_PROVISION: return "fin_provisionamiento";
    case IDJ_RESTART_BLE_CONFIG:    return "ble_config";
    case IDJ_RESTART_BUS_I2C:       return "bus_i2c";
    default:                        return NULL;
    }
}
