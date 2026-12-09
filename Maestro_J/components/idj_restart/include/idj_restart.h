#pragma once

// Motivo de cada esp_restart() del firmware. Sobrevive al reinicio en RTC RAM
// y el DIAG lo informa como "restart_cause", igual que el GIO.
typedef enum {
    IDJ_RESTART_NINGUNO = 0,
    IDJ_RESTART_MQTT_RESET,        // comando RESET por MQTT
    IDJ_RESTART_MQTT_PERDIDO,      // se cayó MQTT después de haber conectado
    IDJ_RESTART_FIN_PROVISION,     // terminó la ventana de provisionamiento BLE
    IDJ_RESTART_BLE_CONFIG,        // configuración nueva recibida por BLE
    IDJ_RESTART_BUS_I2C,           // DS2482 sin respuesta por I2C
    IDJ_RESTART_MAX,
} idj_restart_t;

// Llamar una vez al inicio de app_main, antes de cualquier reinicio
void idj_restart_init(void);
void idj_restart(idj_restart_t causa) __attribute__((noreturn));
// Motivo registrado antes de este arranque; NULL si no lo hubo
const char *idj_restart_anterior(void);
idj_restart_t idj_restart_anterior_causa(void);
const char *idj_restart_nombre(idj_restart_t causa);
