// IDJ Maestro v3 — Solo Jaulas (fix descubrimiento bajo ruido / 1k pull-up)
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "cJSON.h"
#include "nvs_component.h"
#include "mqtt_component.h"
#include "wifi_component.h"
#include "driver/i2c.h"
#include "ds2482.h"
#include "ds2431.h"
#include "esp_system.h"
#include "esp_task_wdt.h"

#define TAG "IDJ"
#define I2C_MASTER_SCL_IO    5
#define I2C_MASTER_SDA_IO    4
#define I2C_MASTER_NUM       I2C_NUM_0
#define I2C_MASTER_FREQ_HZ   100000
#define MAX_DEVICES          20
#define SCAN_INTERVAL_MS     3000
#define BUS_ERRORES_MAX      5
#define CICLOS_EEPROM        10
// Sin DS2482: reintentar y avisar a la pantalla cada 5 s
#define DS2482_REINTENTO_MS  5000

// Umbral de eviction — 30 ciclos × 3s = 90s antes de evictar
#define AUSENCIAS_PRESENTE              3
#define AUSENCIAS_EVICTAR              30
// Cuando el bus está vacío, incrementar ausencias más lento
#define BUS_VACIO_CICLOS_INCREMENTO     3

typedef struct {
    uint64_t rom;
    char     rom_str[17];
    char     unidad[12];
    bool     asignado;
    uint8_t  ausencias;
    bool     presente;
} dispositivo_t;

static dispositivo_t dispositivos[MAX_DEVICES];
static size_t num_dispositivos = 0;
static bool nvs_dirty = false;
static uint32_t ciclos_bus_vacio = 0;

void rom_to_string(uint64_t rom, char *output) {
    uint8_t *bytes = (uint8_t *)&rom;
    for (int i = 0; i < 8; i++) sprintf(output + (i * 2), "%02X", bytes[i]);
    output[16] = '\0';
}

uint64_t string_to_rom(const char *str) {
    uint64_t rom = 0;
    uint8_t *bytes = (uint8_t *)&rom;
    for (int i = 0; i < 8; i++) sscanf(str + (i * 2), "%2hhx", &bytes[i]);
    return rom;
}

bool rom_es_ds2431(uint64_t rom) {
    return ((uint8_t)(rom & 0xFF) == 0x2D);
}

void guardar_en_nvs() {
    nvs_handle_t handle;
    if (nvs_open("storage", NVS_READWRITE, &handle) != ESP_OK) return;
    cJSON *root  = cJSON_CreateObject();
    cJSON *array = cJSON_AddArrayToObject(root, "devices");
    for (size_t i = 0; i < num_dispositivos; i++) {
        cJSON *obj = cJSON_CreateObject();
        cJSON_AddStringToObject(obj, "rom",     dispositivos[i].rom_str);
        cJSON_AddStringToObject(obj, "unidad",  dispositivos[i].unidad);
        cJSON_AddBoolToObject  (obj, "asignado",dispositivos[i].asignado);
        cJSON_AddItemToArray(array, obj);
    }
    char *json_str = cJSON_PrintUnformatted(root);
    if (json_str) {
        nvs_set_str(handle, "devices", json_str);
        nvs_commit(handle);
        free(json_str);
    }
    cJSON_Delete(root);
    nvs_close(handle);
}

void cargar_desde_nvs() {
    nvs_handle_t handle;
    if (nvs_open("storage", NVS_READWRITE, &handle) != ESP_OK) return;
    size_t required_size = 0;
    if (nvs_get_str(handle, "devices", NULL, &required_size) != ESP_OK
        || required_size == 0) { nvs_close(handle); return; }
    char *json_str = malloc(required_size);
    if (!json_str) { nvs_close(handle); return; }
    nvs_get_str(handle, "devices", json_str, &required_size);
    cJSON *root = cJSON_Parse(json_str);
    if (root) {
        cJSON *array = cJSON_GetObjectItem(root, "devices");
        num_dispositivos = 0;
        cJSON *item = NULL;
        cJSON_ArrayForEach(item, array) {
            if (num_dispositivos >= MAX_DEVICES) break;
            cJSON *r = cJSON_GetObjectItem(item, "rom");
            cJSON *u = cJSON_GetObjectItem(item, "unidad");
            cJSON *a = cJSON_GetObjectItem(item, "asignado");
            if (!r || !u || !a) continue;
            size_t idx = num_dispositivos;
            dispositivos[idx].rom = string_to_rom(r->valuestring);
            rom_to_string(dispositivos[idx].rom, dispositivos[idx].rom_str);
            strncpy(dispositivos[idx].unidad, u->valuestring, 11);
            dispositivos[idx].unidad[11] = '\0';
            dispositivos[idx].asignado   = (bool)a->valueint;
            dispositivos[idx].presente   = false;
            dispositivos[idx].ausencias  = 0;
            num_dispositivos++;
        }
        cJSON_Delete(root);
    }
    free(json_str);
    nvs_close(handle);
}

bool existe_dispositivo(const char *rom_str) {
    for (size_t i = 0; i < num_dispositivos; i++)
        if (strcmp(dispositivos[i].rom_str, rom_str) == 0) return true;
    return false;
}

void agregar_dispositivo(uint64_t rom) {
    if (num_dispositivos >= MAX_DEVICES) return;
    size_t idx = num_dispositivos;
    dispositivos[idx].rom       = rom;
    dispositivos[idx].ausencias = 0;
    dispositivos[idx].presente  = true;
    dispositivos[idx].asignado  = false;
    memset(dispositivos[idx].unidad, 0, 12);
    rom_to_string(rom, dispositivos[idx].rom_str);
    ESP_LOGI(TAG, "Nuevo esclavo: %s", dispositivos[idx].rom_str);
    num_dispositivos++;
}

// Lectura de EEPROM con hasta 3 reintentos y pausa entre ellos
bool leer_eeprom_dispositivo(ds2482_t *ds2482, size_t idx) {
    for (int intento = 0; intento < 3; intento++) {
        if (intento > 0) {
            ESP_LOGW(TAG, "Reintento EEPROM %d/3 — %s",
                     intento + 1, dispositivos[idx].rom_str);
            vTaskDelay(pdMS_TO_TICKS(500));
        }
        ds2431_t esclavo = { .rom_code = dispositivos[idx].rom };
        ds2431_data_t datos;
        esp_err_t err = ds2431_leer_datos(ds2482, &esclavo, &datos);
        if (err == ESP_OK && datos.valido) {
            strncpy(dispositivos[idx].unidad, datos.unidad, 11);
            dispositivos[idx].unidad[11] = '\0';
            dispositivos[idx].asignado   = true;
            nvs_dirty = true;
            ESP_LOGI(TAG, "EEPROM OK (intento %d): %s → %s",
                     intento + 1, dispositivos[idx].rom_str,
                     dispositivos[idx].unidad);
            return true;
        }
        if (err == ESP_ERR_INVALID_CRC) {
            ESP_LOGW(TAG, "EEPROM corrupta: %s", dispositivos[idx].rom_str);
            return false;  // corrupción real, no reintentar
        }
    }
    ESP_LOGW(TAG, "EEPROM sin datos tras 3 intentos: %s",
             dispositivos[idx].rom_str);
    return false;
}

void escanear_dispositivos(ds2482_t *ds2482, bool leer_eeprom) {
    uint64_t roms[MAX_DEVICES];
    size_t found = 0;

    esp_err_t e = ds2482_search_rom_all(roms, MAX_DEVICES, &found);
    if (e == ESP_ERR_INVALID_STATE) {
        // Escaneo truncado por ruido: censo NO confiable. Conservamos el estado
        // previo y NO penalizamos ausencias este ciclo (evita evictar jaulas
        // físicamente presentes que quedaron sin descubrir).
        ESP_LOGW(TAG, "Escaneo truncado por ruido — se conserva estado previo");
        return;
    }
    if (e != ESP_OK) return;

    ESP_LOGI(TAG, "ROMs en bus: %d | Leer EEPROM: %s",
             found, leer_eeprom ? "SI" : "no");

    // Precomputar strings de ROM una sola vez (antes era O(n·m) dentro de Fase 2)
    char roms_str[MAX_DEVICES][17];
    for (size_t i = 0; i < found; i++) rom_to_string(roms[i], roms_str[i]);

    // Fase 1: agregar nuevos
    for (size_t i = 0; i < found; i++) {
        if (!rom_es_ds2431(roms[i])) continue;
        if (!existe_dispositivo(roms_str[i])) {
            agregar_dispositivo(roms[i]);
            nvs_dirty = true;
        }
    }

    // Fase 2: presencia y EEPROM
    for (size_t j = 0; j < num_dispositivos; j++) {
        // Alimentar el watchdog: con muchos esclavos y reintentos de EEPROM
        // (hasta 3×500ms + 300ms c/u) este bucle puede acercarse al timeout.
        esp_task_wdt_reset();

        bool encontrado = false;
        for (size_t i = 0; i < found; i++) {
            if (strcmp(dispositivos[j].rom_str, roms_str[i]) == 0) {
                encontrado = true; break;
            }
        }
        if (encontrado) {
            // Log de reconexión y reset de ausencias ANTES de leer
            if (!dispositivos[j].presente)
                ESP_LOGI(TAG, "Reconectado: %s (%s)",
                         dispositivos[j].rom_str,
                         dispositivos[j].asignado
                             ? dispositivos[j].unidad : "SIN_ASIGNAR");
            dispositivos[j].presente  = true;
            dispositivos[j].ausencias = 0;
            if (leer_eeprom || !dispositivos[j].asignado) {
                leer_eeprom_dispositivo(ds2482, j);
                vTaskDelay(pdMS_TO_TICKS(300));
            }
        } else {
            if (dispositivos[j].ausencias < 250) dispositivos[j].ausencias++;
            if (dispositivos[j].ausencias >= AUSENCIAS_PRESENTE)
                dispositivos[j].presente = false;
        }
    }

    // Fase 3: evictar — umbral de 30 ciclos
    size_t j = 0;
    while (j < num_dispositivos) {
        if (dispositivos[j].ausencias >= AUSENCIAS_EVICTAR) {
            ESP_LOGW(TAG, "Evictando tras %d ciclos: %s (%s)",
                     AUSENCIAS_EVICTAR,
                     dispositivos[j].unidad[0]
                         ? dispositivos[j].unidad : "SIN_ASIGNAR",
                     dispositivos[j].rom_str);
            memmove(&dispositivos[j], &dispositivos[j + 1],
                    (num_dispositivos - j - 1) * sizeof(dispositivo_t));
            num_dispositivos--;
            nvs_dirty = true;
        } else { j++; }
    }
}

void publicar_mqtt() {
    cJSON *json = cJSON_CreateObject();
    if (!json) return;
    cJSON *array = cJSON_AddArrayToObject(json, "jaulas");
    for (size_t i = 0; i < num_dispositivos; i++) {
        if (!dispositivos[i].presente) continue;
        cJSON *obj = cJSON_CreateObject();
        cJSON_AddStringToObject(obj, "rom",    dispositivos[i].rom_str);
        cJSON_AddStringToObject(obj, "unidad",
            dispositivos[i].asignado
                ? dispositivos[i].unidad : "SIN_ASIGNAR");
        cJSON_AddItemToArray(array, obj);
    }
    char *json_str = cJSON_PrintUnformatted(json);
    int msg_id = esp_mqtt_client_publish(mqtt_client, "GIO/IDJ",
                                          json_str, 0, 0, 0);
    if (msg_id != -1) ESP_LOGI(TAG, "MQTT OK: %s", json_str);
    else              ESP_LOGE(TAG, "Error MQTT");
    free(json_str);
    cJSON_Delete(json);
}

// Error de hardware para la pantalla: mismo tópico, "jaulas" vacío y campo
// "error" con el código
void publicar_error_hw(const char *codigo) {
    cJSON *json = cJSON_CreateObject();
    if (!json) return;
    cJSON_AddArrayToObject(json, "jaulas");
    cJSON_AddStringToObject(json, "error", codigo);
    char *json_str = cJSON_PrintUnformatted(json);
    int msg_id = esp_mqtt_client_publish(mqtt_client, "GIO/IDJ",
                                          json_str, 0, 0, 0);
    if (msg_id != -1) ESP_LOGW(TAG, "MQTT error HW: %s", json_str);
    else              ESP_LOGE(TAG, "Error MQTT");
    free(json_str);
    cJSON_Delete(json);
}

void app_main(void) {
    init_nvs_component();
    cargar_desde_nvs();
    wifi_init_sta();
    mqtt_app_start();

    i2c_config_t conf = {
        .mode = I2C_MODE_MASTER, .sda_io_num = I2C_MASTER_SDA_IO,
        .scl_io_num = I2C_MASTER_SCL_IO, .sda_pullup_en = GPIO_PULLUP_ENABLE,
        .scl_pullup_en = GPIO_PULLUP_ENABLE, .master.clk_speed = I2C_MASTER_FREQ_HZ,
    };
    i2c_param_config(I2C_MASTER_NUM, &conf);
    i2c_driver_install(I2C_MASTER_NUM, conf.mode, 0, 0, 0);

    ds2482_t ds2482;
    // Se reintenta en vez de salir: así el aviso llega aunque MQTT conecte
    // después, y si el DS2482 aparece el equipo sigue sin reiniciar
    while (ds2482_init(&ds2482, I2C_MASTER_NUM, DS2482_I2C_ADDR) != ESP_OK) {
        ESP_LOGE(TAG, "DS2482 no detectado — reintento en %d ms",
                 DS2482_REINTENTO_MS);
        publicar_error_hw("DS2482_NO_DETECTADO");
        vTaskDelay(pdMS_TO_TICKS(DS2482_REINTENTO_MS));
    }
    ds2482_configure(&ds2482, DS2482_CFG_APU);

    esp_task_wdt_config_t wdt_cfg = {
        .timeout_ms = 30000, .idle_core_mask = 0, .trigger_panic = true,
    };
    if (esp_task_wdt_reconfigure(&wdt_cfg) == ESP_ERR_INVALID_STATE)
        ESP_ERROR_CHECK(esp_task_wdt_init(&wdt_cfg));
    ESP_ERROR_CHECK(esp_task_wdt_add(NULL));

    ESP_LOGI(TAG, "Estabilizando bus...");
    vTaskDelay(pdMS_TO_TICKS(2000));
    bool presence_boot = false;
    ds2482_1wire_reset(&presence_boot);
    if (presence_boot) escanear_dispositivos(&ds2482, true);
    if (nvs_dirty) { guardar_en_nvs(); nvs_dirty = false; }
    publicar_mqtt();

    uint32_t ciclo = 0;
    uint8_t errores_bus = 0;

    while (1) {
        esp_task_wdt_reset();
        ciclo++;

        bool presence = false;
        esp_err_t err = ds2482_1wire_reset(&presence);

        if (err != ESP_OK) {
            if (++errores_bus >= BUS_ERRORES_MAX) {
                ESP_LOGE(TAG, "Bus irrecuperable — reiniciando");
                esp_restart();
            }
            vTaskDelay(pdMS_TO_TICKS(SCAN_INTERVAL_MS)); continue;
        }
        errores_bus = 0;

        if (!presence) {
            // Incrementar ausencias más lento cuando bus vacío
            ciclos_bus_vacio++;
            if (ciclos_bus_vacio % BUS_VACIO_CICLOS_INCREMENTO == 0) {
                for (size_t i = 0; i < num_dispositivos; i++) {
                    if (dispositivos[i].ausencias < 250)
                        dispositivos[i].ausencias++;
                    if (dispositivos[i].ausencias >= AUSENCIAS_PRESENTE)
                        dispositivos[i].presente = false;
                }
                ESP_LOGW(TAG, "Bus vacío — ciclo %lu", ciclo);
            }
        } else {
            ciclos_bus_vacio = 0;
            bool es_ciclo_eeprom = (ciclo % CICLOS_EEPROM == 0);
            if (es_ciclo_eeprom)
                ESP_LOGI(TAG, "=== ESCANEO COMPLETO (ciclo %lu) ===", ciclo);
            escanear_dispositivos(&ds2482, es_ciclo_eeprom);
        }

        if (nvs_dirty) { guardar_en_nvs(); nvs_dirty = false; }

        ESP_LOGI(TAG, "============================================");
        ESP_LOGI(TAG, "   JAULAS ENGANCHADAS | ciclo=%lu", ciclo);
        int enganchadas = 0;
        for (size_t i = 0; i < num_dispositivos; i++) {
            if (!dispositivos[i].presente) continue;
            enganchadas++;
            if (dispositivos[i].asignado)
                ESP_LOGI(TAG, "[OK] %s | ROM: %s",
                         dispositivos[i].unidad, dispositivos[i].rom_str);
            else
                ESP_LOGI(TAG, "[??] SIN ASIGNAR | ROM: %s",
                         dispositivos[i].rom_str);
        }
        if (enganchadas == 0) ESP_LOGI(TAG, "   >>> SIN JAULAS <<<");
        ESP_LOGI(TAG, "============================================\n");

        publicar_mqtt();
        vTaskDelay(pdMS_TO_TICKS(SCAN_INTERVAL_MS));
    }
}