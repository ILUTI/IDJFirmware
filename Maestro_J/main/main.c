// IDJ Maestro v3 — Solo Jaulas (fix descubrimiento bajo ruido / 1k pull-up)
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "cJSON.h"
#include "nvs_component.h"
#include "mqtt_component.h"
#include "wifi_component.h"
#include "idj_restart.h"
#include "driver/i2c.h"
#include "ds2482.h"
#include "ds2431.h"
#include "esp_system.h"
#include "esp_task_wdt.h"
#include "idj.h"
#include "diag_idj.h"

#define TAG "IDJ"
#define I2C_MASTER_SCL_IO    5
#define I2C_MASTER_SDA_IO    4
#define I2C_MASTER_NUM       I2C_NUM_0
#define I2C_MASTER_FREQ_HZ   100000
#define SCAN_INTERVAL_MS     3000
#define BUS_ERRORES_MAX      5
#define CICLOS_EEPROM        10
// Sin DS2482: reintentar y avisar a la pantalla cada 5 s
#define DS2482_REINTENTO_MS  5000
// Configuración del DS2482 que se vigila en cada ciclo
#define DS2482_CONFIG        DS2482_CFG_APU
// DIAG periódico por GIO/DIAG/<IDJ-XXXX>
#define DIAG_PERIODO_US      (60LL * 1000 * 1000)

// Umbral de eviction — 30 ciclos × 3s = 90s antes de evictar
#define AUSENCIAS_PRESENTE              3
#define AUSENCIAS_EVICTAR              30
// Cuando el bus está vacío, incrementar ausencias más lento
#define BUS_VACIO_CICLOS_INCREMENTO     3

static dispositivo_t dispositivos[MAX_DEVICES];
static size_t num_dispositivos = 0;
static bool nvs_dirty = false;
static uint32_t ciclos_bus_vacio = 0;
// Error del último escaneo 1-Wire, se publica en "error" junto con las jaulas
// (que en ese caso son las del ciclo anterior). NULL = escaneo correcto.
static const char *error_bus = NULL;
// Error de la línea en reposo o de corto: pesa más que el del escaneo
static const char *error_linea = NULL;

static uint32_t uptime_s(void) {
    return (uint32_t)(esp_timer_get_time() / 1000000);
}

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
            memset(&dispositivos[idx], 0, sizeof(dispositivo_t));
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
    memset(&dispositivos[idx], 0, sizeof(dispositivo_t));
    dispositivos[idx].rom       = rom;
    dispositivos[idx].ausencias = 0;
    dispositivos[idx].presente  = true;
    dispositivos[idx].asignado  = false;
    dispositivos[idx].conexiones   = 1;
    dispositivos[idx].t_conexion_s = uptime_s();
    rom_to_string(rom, dispositivos[idx].rom_str);
    ESP_LOGI(TAG, "Nuevo esclavo: %s", dispositivos[idx].rom_str);
    diag_evento("NUEVA", dispositivos[idx].rom_str);
    diag_conexion(dispositivos[idx].rom_str);
    num_dispositivos++;
}

// Suma una ausencia; al cruzar el umbral la jaula pasa a desconectada
static void marcar_ausencia(size_t idx) {
    dispositivo_t *d = &dispositivos[idx];
    if (d->ausencias < 250) d->ausencias++;
    if (d->ausencias >= AUSENCIAS_PRESENTE && d->presente) {
        d->presente = false;
        d->desconexiones++;
        d->t_desconexion_s = uptime_s();
        diag_evento("DESCONEXION", d->rom_str);
    }
}

// Lectura de EEPROM con hasta 3 reintentos y pausa entre ellos.
// Con comparar=true, tras una lectura buena se lee dos veces más y se
// cuentan los bits distintos (errores de comunicación del bus).
bool leer_eeprom_dispositivo(ds2482_t *ds2482, size_t idx, bool comparar) {
    dispositivo_t *d = &dispositivos[idx];
    bool virgen = false;
    for (int intento = 0; intento < 3; intento++) {
        if (intento > 0) {
            ESP_LOGW(TAG, "Reintento EEPROM %d/3 — %s",
                     intento + 1, d->rom_str);
            vTaskDelay(pdMS_TO_TICKS(500));
        }
        ds2431_t esclavo = { .rom_code = d->rom };
        ds2431_data_t datos;
        esp_err_t err = ds2431_leer_datos(ds2482, &esclavo, &datos);
        if (err == ESP_OK) d->crc_error = false;
        virgen = (err == ESP_OK && !datos.valido);
        if (err == ESP_OK && datos.valido) {
            strncpy(d->unidad, datos.unidad, 11);
            d->unidad[11] = '\0';
            d->asignado   = true;
            d->eeprom_ok++;
            nvs_dirty = true;
            ESP_LOGI(TAG, "EEPROM OK (intento %d): %s → %s",
                     intento + 1, d->rom_str, d->unidad);
            if (comparar) {
                uint32_t bits = 0;
                if (ds2431_comparar_lecturas(ds2482, &esclavo, &bits) == ESP_OK) {
                    d->lecturas_comparadas++;
                    d->bits_distintos += bits;
                    if (bits)
                        ESP_LOGW(TAG, "Doble lectura con %lu bits distintos: %s",
                                 (unsigned long)bits, d->rom_str);
                }
            }
            return true;
        }
        if (err == ESP_ERR_INVALID_CRC) {
            ESP_LOGW(TAG, "EEPROM corrupta: %s", d->rom_str);
            d->crc_error = true;
            d->eeprom_crc++;
            diag_falla(FALLA_EEPROM_CRC, d->rom, 0);
            return false;  // corrupción real, no reintentar
        }
    }
    // Una EEPROM sin programar responde bien: no es una falla de lectura
    if (!virgen) d->eeprom_fallos++;
    ESP_LOGW(TAG, "EEPROM sin datos tras 3 intentos: %s", d->rom_str);
    return false;
}

// Durante una falla del bus: cada jaula conocida se busca por su ROM.
// Las que responden siguen en el bus; la que no, o la recién conectada, es
// la sospechosa. Funciona aunque la búsqueda completa no termine.
static void verificar_jaulas(void) {
    size_t responden = 0, no_responden = 0;
    for (size_t j = 0; j < num_dispositivos; j++) {
        esp_task_wdt_reset();
        int bit = 0;
        esp_err_t err = ds2482_verificar_rom(dispositivos[j].rom, &bit);
        if (err == ESP_OK) {
            dispositivos[j].verificacion = VERIF_RESPONDE;
            dispositivos[j].verif_bit = 0;
            responden++;
        } else {
            dispositivos[j].verificacion = VERIF_NO_RESPONDE;
            dispositivos[j].verif_bit = (uint8_t)bit;
            no_responden++;
            ESP_LOGW(TAG, "Verificación: %s no responde (bit %d)",
                     dispositivos[j].rom_str, bit);
        }
    }
    ESP_LOGW(TAG, "Verificación por ROM: %d responden, %d no",
             (int)responden, (int)no_responden);
    diag_verificacion(responden, no_responden);
}

static size_t jaulas_presentes(void) {
    size_t n = 0;
    for (size_t i = 0; i < num_dispositivos; i++)
        if (dispositivos[i].presente) n++;
    return n;
}

void escanear_dispositivos(ds2482_t *ds2482, bool leer_eeprom) {
    uint64_t roms[MAX_DEVICES];
    size_t found = 0;

    esp_err_t e = ds2482_search_rom_all(roms, MAX_DEVICES, &found);
    if (e == ESP_ERR_INVALID_STATE) {
        // Escaneo truncado por ruido: censo NO confiable. Conservamos el estado
        // previo y NO penalizamos ausencias este ciclo (evita evictar jaulas
        // físicamente presentes que quedaron sin descubrir).
        error_bus = (ds2482_ultima_busqueda()->fallo == DS2482_FALLO_ROM_CRC)
                        ? "ROM_CRC" : "BUS_CONFLICTO";
        ESP_LOGW(TAG, "Escaneo truncado (%s) — se conserva estado previo",
                 error_bus);
        diag_escaneo(e, jaulas_presentes());
        if (diag_toca_verificar()) verificar_jaulas();
        return;
    }
    if (e == ESP_ERR_NOT_FOUND) error_bus = NULL;
    if (e != ESP_OK) {
        diag_escaneo(e, jaulas_presentes());
        return;
    }
    error_bus = NULL;

    ESP_LOGI(TAG, "ROMs en bus: %d | Leer EEPROM: %s",
             found, leer_eeprom ? "SI" : "no");

    // Precomputar strings de ROM una sola vez (antes era O(n·m) dentro de Fase 2)
    char roms_str[MAX_DEVICES][17];
    for (size_t i = 0; i < found; i++) rom_to_string(roms[i], roms_str[i]);

    // ROMs que no son DS2431 (otro dispositivo en el bus) y repetidas en el
    // mismo escaneo (no debería pasar: indica un recorrido corrupto)
    size_t ajenas = 0, duplicadas = 0;
    uint64_t ultima_ajena = 0;
    for (size_t i = 0; i < found; i++) {
        if (!rom_es_ds2431(roms[i])) { ajenas++; ultima_ajena = roms[i]; }
        for (size_t k = i + 1; k < found; k++)
            if (roms[i] == roms[k]) duplicadas++;
    }
    if (ajenas || duplicadas) {
        ESP_LOGW(TAG, "ROMs ajenas: %d | duplicadas: %d", (int)ajenas, (int)duplicadas);
        diag_roms(ajenas, duplicadas, ultima_ajena);
    }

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
            dispositivo_t *d = &dispositivos[j];
            d->veces_visto++;
            // Log de reconexión y reset de ausencias ANTES de leer
            if (!d->presente) {
                ESP_LOGI(TAG, "Reconectado: %s (%s)",
                         d->rom_str, d->asignado ? d->unidad : "SIN_ASIGNAR");
                d->conexiones++;
                d->t_conexion_s = uptime_s();
                diag_evento("CONEXION", d->rom_str);
                diag_conexion(d->rom_str);
            }
            d->presente  = true;
            d->ausencias = 0;
            if (leer_eeprom || !d->asignado) {
                leer_eeprom_dispositivo(ds2482, j, leer_eeprom);
                vTaskDelay(pdMS_TO_TICKS(300));
            }
        } else {
            marcar_ausencia(j);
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
            // Vista en un solo escaneo y nunca más: ROM fantasma por ruido
            if (dispositivos[j].veces_visto == 1) {
                ESP_LOGW(TAG, "ROM fantasma: %s", dispositivos[j].rom_str);
                diag_fantasma();
                diag_evento("FANTASMA", dispositivos[j].rom_str);
            } else {
                diag_evento("EVICTADA", dispositivos[j].rom_str);
            }
            memmove(&dispositivos[j], &dispositivos[j + 1],
                    (num_dispositivos - j - 1) * sizeof(dispositivo_t));
            num_dispositivos--;
            nvs_dirty = true;
        } else { j++; }
    }

    diag_escaneo(ESP_OK, jaulas_presentes());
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
        // La jaula se lee pero su EEPROM no pasa el CRC: la pantalla lo
        // muestra en vez de confundirla con una jaula sin asignar
        if (dispositivos[i].crc_error)
            cJSON_AddStringToObject(obj, "error", "EEPROM_CRC");
        cJSON_AddItemToArray(array, obj);
    }
    const char *error = error_linea ? error_linea : error_bus;
    if (error) cJSON_AddStringToObject(json, "error", error);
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

// Atiende los pedidos llegados por GIO/<IDJ-XXXX>/diag. Devuelve true si
// hay que publicar el DIAG ya.
static bool atender_pedidos(ds2482_t *ds2482) {
    uint32_t p = mqtt_tomar_pedidos();
    if (p == 0) return false;
    if (p & MQTT_PEDIDO_TEST)        diag_prueba_margen(ds2482);
    if (p & MQTT_PEDIDO_TEST_ESCLAVOS) diag_prueba_esclavos(ds2482, dispositivos, num_dispositivos);
    if (p & MQTT_PEDIDO_BASE)        diag_guardar_base(jaulas_presentes());
    if (p & MQTT_PEDIDO_BASE_BORRAR) diag_borrar_base();
    if (p & MQTT_PEDIDO_HIST_BORRAR) diag_borrar_historial();
    return true;
}

// Pruebas del bus antes de cada escaneo: vigilancia del DS2482, corto y
// línea en reposo. Fija error_linea para la pantalla.
static void probar_bus(ds2482_t *ds2482) {
    bool reaplicada = false;
    if (ds2482_vigilar(ds2482, DS2482_CONFIG, &reaplicada) == ESP_OK && reaplicada)
        diag_falla(FALLA_DS2482_REINICIADO, 0, ds2482_stats()->chip_reiniciado);

    bool ll_alto = true, slot_alto = true;
    if (ds2482_linea_en_reposo(&ll_alto, &slot_alto) == ESP_OK) {
        diag_reposo(ll_alto, slot_alto);
        if (!ll_alto || !slot_alto)
            ESP_LOGW(TAG, "Línea en reposo: LL=%d slot=%d", ll_alto, slot_alto);
        error_linea = (!ll_alto && !slot_alto) ? "LINEA_BAJA" : NULL;
    }
    // SD del último reset 1-Wire: corto en la línea
    if (ds2482_stats()->ultimo_status & 0x04) error_linea = "CORTO";
    diag_ciclo();
}

void app_main(void) {
    // Primero el log, para que el buffer tenga el arranque completo
    mqtt_log_init();
    idj_restart_init();
    init_nvs_component();
    diag_init();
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
    uint32_t intentos_ds2482 = 1;
    // Se reintenta en vez de salir: así el aviso llega aunque MQTT conecte
    // después, y si el DS2482 aparece el equipo sigue sin reiniciar
    while (ds2482_init(&ds2482, I2C_MASTER_NUM, DS2482_I2C_ADDR) != ESP_OK) {
        ESP_LOGE(TAG, "DS2482 no detectado — reintento en %d ms",
                 DS2482_REINTENTO_MS);
        publicar_error_hw("DS2482_NO_DETECTADO");
        diag_falla(FALLA_DS2482_NO_DETECTADO, 0, intentos_ds2482);
        intentos_ds2482++;
        vTaskDelay(pdMS_TO_TICKS(DS2482_REINTENTO_MS));
    }
    ds2482_configure(&ds2482, DS2482_CONFIG);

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
    // Primer DIAG apenas haya MQTT, después cada DIAG_PERIODO_US
    int64_t ultimo_diag_us = -DIAG_PERIODO_US;

    while (1) {
        esp_task_wdt_reset();
        ciclo++;

        probar_bus(&ds2482);
        esp_task_wdt_reset();

        bool presence = false;
        esp_err_t err = ds2482_1wire_reset(&presence);

        if (err != ESP_OK) {
            diag_falla(FALLA_I2C, 0, err);
            if (++errores_bus >= BUS_ERRORES_MAX) {
                ESP_LOGE(TAG, "Bus irrecuperable — reiniciando");
                diag_falla(FALLA_BUS_IRRECUPERABLE, 0, err);
                idj_restart(IDJ_RESTART_BUS_I2C);
            }
            vTaskDelay(pdMS_TO_TICKS(SCAN_INTERVAL_MS)); continue;
        }
        errores_bus = 0;

        if (!presence) {
            error_bus = NULL;
            diag_bus_vacio();
            // Incrementar ausencias más lento cuando bus vacío
            ciclos_bus_vacio++;
            if (ciclos_bus_vacio % BUS_VACIO_CICLOS_INCREMENTO == 0) {
                for (size_t i = 0; i < num_dispositivos; i++)
                    marcar_ausencia(i);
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
            if (dispositivos[i].crc_error)
                ESP_LOGW(TAG, "     EEPROM CRC inválido | ROM: %s",
                         dispositivos[i].rom_str);
        }
        if (enganchadas == 0) ESP_LOGI(TAG, "   >>> SIN JAULAS <<<");
        ESP_LOGI(TAG, "============================================\n");

        publicar_mqtt();

        esp_task_wdt_reset();
        bool diag_ya = atender_pedidos(&ds2482);
        int64_t ahora = esp_timer_get_time();
        if (mqtt_status && (diag_ya || ahora - ultimo_diag_us >= DIAG_PERIODO_US)) {
            diag_publicar(dispositivos, num_dispositivos, intentos_ds2482);
            ultimo_diag_us = ahora;
        }

        vTaskDelay(pdMS_TO_TICKS(SCAN_INTERVAL_MS));
    }
}
