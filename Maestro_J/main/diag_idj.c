#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_app_desc.h"
#include "esp_wifi.h"
#include "esp_task_wdt.h"
#include "nvs.h"
#include "cJSON.h"
#include "mqtt_component.h"
#include "wifi_component.h"
#include "idj_restart.h"
#include "diag_idj.h"
#include "prueba_esclavos.h"

#define TAG "DIAG"

#define NVS_NS             "diag"
#define VENTANA            100     // escaneos para los porcentajes
#define EVENTOS_MAX        24
#define HISTORIAL_MAX      16
#define FALLA_EVENTO_S     30      // mínimo entre eventos del mismo código
#define FALLA_NVS_S        600     // mínimo entre escrituras a NVS del mismo código
#define SOSPECHA_S         120     // conexión reciente al empezar una falla
#define VERIFICAR_CADA     10      // ciclos con falla entre verificaciones
#define BASE_MIN_ESCANEOS  20
#define PRUEBA_CON_APU     50
#define PRUEBA_SIN_APU     20

static uint32_t ahora_s(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000000);
}

static double redondear1(double v)
{
    return round(v * 10.0) / 10.0;
}

// ── Nombres ────────────────────────────────────────────────────────────────
const char *falla_nombre(falla_t f)
{
    switch (f) {
    case FALLA_BUS_CONFLICTO:       return "BUS_CONFLICTO";
    case FALLA_ROM_CRC:             return "ROM_CRC";
    case FALLA_LINEA_BAJA:          return "LINEA_BAJA";
    case FALLA_CORTO:               return "CORTO";
    case FALLA_DS2482_REINICIADO:   return "DS2482_REINICIADO";
    case FALLA_DS2482_NO_DETECTADO: return "DS2482_NO_DETECTADO";
    case FALLA_EEPROM_CRC:          return "EEPROM_CRC";
    case FALLA_BUS_IRRECUPERABLE:   return "BUS_IRRECUPERABLE";
    case FALLA_I2C:                 return "I2C";
    case FALLA_ARRANQUE:            return "ARRANQUE";
    default:                        return "NINGUNA";
    }
}

static void rom_a_texto(uint64_t rom, char *out)
{
    const uint8_t *b = (const uint8_t *)&rom;
    for (int i = 0; i < 8; i++) sprintf(out + i * 2, "%02X", b[i]);
    out[16] = '\0';
}

// ── Estado ─────────────────────────────────────────────────────────────────
typedef enum {
    ESC_OK = 0,
    ESC_OK_REINTENTOS,
    ESC_VACIO,
    ESC_TRUNCADO,
    ESC_OTRO,
} resultado_escaneo_t;

typedef struct {
    uint32_t escaneos, ok, ok_con_reintentos, vacios;
    uint32_t truncados_conflicto, truncados_crc, otros_errores;
    uint32_t reintentos_conflicto, reintentos_crc;
    uint32_t ciclos_bus_vacio;
    uint32_t fallos_seguidos, max_fallos_seguidos;
    uint32_t dur_ultimo_ms, dur_max_ms;
    uint32_t jaulas_ultimo, jaulas_max;
    uint32_t roms_ajenas, roms_duplicadas, fantasmas;
    uint64_t ultima_ajena;

    // Ventana de los últimos VENTANA escaneos
    uint8_t  v_res[VENTANA];
    uint16_t v_dur[VENTANA];
    uint32_t v_n, v_pos;

    // Último error
    bool     hubo_error;
    falla_t  err_codigo;
    uint32_t err_t_s;
    int      err_bit;
    uint32_t err_encontradas;
    uint64_t err_rom_mala;

    // Falla en curso
    uint32_t falla_desde_s;
    char     sospechosa[17];

    // Última verificación por ROM
    bool     hubo_verif;
    uint32_t verif_t_s, verif_responden, verif_no_responden;

    // Línea en reposo
    bool     reposo_mal;
} onewire_t;

static onewire_t s_ow;

typedef struct {
    uint32_t t_s;
    const char *tipo;
    char rom[17];
} evento_t;

static evento_t s_eventos[EVENTOS_MAX];
static uint32_t s_eventos_n = 0;   // total registrados (el anillo guarda los últimos)

static char     s_ultima_conexion[17] = "";
static uint32_t s_ultima_conexion_s = 0;

static uint32_t s_ultimo_evento_falla[FALLA_MAX];
static uint32_t s_ultimo_nvs_falla[FALLA_MAX];

static ds2482_stats_t s_stats_previo;

// NVS: historial y línea base
typedef struct {
    uint32_t arranque;
    uint32_t t_s;
    uint64_t rom;
    uint32_t dato;
    uint8_t  codigo;
    uint8_t  reservado[3];
} historial_entrada_t;

typedef struct {
    uint8_t n;
    uint8_t pos;
    uint8_t reservado[2];
    historial_entrada_t e[HISTORIAL_MAX];
} historial_t;

#define BASE_VERSION 1
typedef struct {
    uint32_t version;
    uint32_t arranque;
    uint32_t t_s;
    uint32_t jaulas;
    uint32_t duracion_ms;
    float    error_pct;
    float    reintentos_pct;
} linea_base_t;

static uint32_t s_arranque = 0;
static historial_t s_hist;
static linea_base_t s_base;
static bool s_hay_base = false;

// Prueba de margen
typedef struct {
    uint32_t escaneos, ok, ok_con_reintentos, vacios, truncados, otros;
    uint32_t dur_total_ms, jaulas_max;
} prueba_t;
static bool s_hay_prueba = false;
static uint32_t s_prueba_t_s = 0;
static prueba_t s_prueba_con_apu, s_prueba_sin_apu;

// Prueba de esclavos
static bool s_hay_prueba_esc = false;
static uint32_t s_prueba_esc_t_s = 0;
static uint32_t s_prueba_esc_dur_ms = 0;
static size_t s_prueba_esc_n = 0;
static prueba_esclavo_t s_prueba_esc[MAX_DEVICES];

// Respuesta al último comando
static char s_respuesta[64] = "";
static uint32_t s_respuesta_t_s = 0;

static void responder(const char *texto)
{
    snprintf(s_respuesta, sizeof(s_respuesta), "%s", texto);
    s_respuesta_t_s = ahora_s();
    ESP_LOGI(TAG, "%s", texto);
}

// ── NVS ────────────────────────────────────────────────────────────────────
static void nvs_guardar_blob(const char *clave, const void *datos, size_t len)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    if (datos) nvs_set_blob(h, clave, datos, len);
    else       nvs_erase_key(h, clave);
    nvs_commit(h);
    nvs_close(h);
}

void diag_init(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_get_u32(h, "arranques", &s_arranque);
        s_arranque++;
        nvs_set_u32(h, "arranques", s_arranque);

        size_t len = sizeof(s_hist);
        if (nvs_get_blob(h, "hist", &s_hist, &len) != ESP_OK || len != sizeof(s_hist) ||
            s_hist.n > HISTORIAL_MAX || s_hist.pos >= HISTORIAL_MAX)
            memset(&s_hist, 0, sizeof(s_hist));

        len = sizeof(s_base);
        s_hay_base = nvs_get_blob(h, "base", &s_base, &len) == ESP_OK &&
                     len == sizeof(s_base) && s_base.version == BASE_VERSION;
        nvs_commit(h);
        nvs_close(h);
    }

    // Un reinicio que no fue un encendido (pánico, watchdog, brownout, SW)
    // queda en el historial con su causa
    esp_reset_reason_t motivo = esp_reset_reason();
    if (motivo != ESP_RST_POWERON) {
        uint32_t dato = (uint32_t)motivo | ((uint32_t)idj_restart_anterior_causa() << 8);
        diag_falla(FALLA_ARRANQUE, 0, dato);
    }
}

static void historial_agregar(falla_t f, uint64_t rom, uint32_t dato)
{
    historial_entrada_t *e = &s_hist.e[s_hist.pos];
    memset(e, 0, sizeof(*e));
    e->arranque = s_arranque;
    e->t_s = ahora_s();
    e->rom = rom;
    e->dato = dato;
    e->codigo = (uint8_t)f;
    s_hist.pos = (s_hist.pos + 1) % HISTORIAL_MAX;
    if (s_hist.n < HISTORIAL_MAX) s_hist.n++;
    nvs_guardar_blob("hist", &s_hist, sizeof(s_hist));
}

// ── Eventos y fallas ───────────────────────────────────────────────────────
static void evento_agregar(const char *tipo, const char *rom_str)
{
    evento_t *e = &s_eventos[s_eventos_n % EVENTOS_MAX];
    e->t_s = ahora_s();
    e->tipo = tipo;
    snprintf(e->rom, sizeof(e->rom), "%s", rom_str ? rom_str : "");
    s_eventos_n++;
}

void diag_evento(const char *tipo, const char *rom_str)
{
    evento_agregar(tipo, rom_str);
}

void diag_conexion(const char *rom_str)
{
    snprintf(s_ultima_conexion, sizeof(s_ultima_conexion), "%s", rom_str);
    s_ultima_conexion_s = ahora_s();
}

void diag_falla(falla_t f, uint64_t rom, uint32_t dato)
{
    if (f <= FALLA_NINGUNA || f >= FALLA_MAX) return;
    // +1 para que 0 signifique "nunca"
    uint32_t t = ahora_s() + 1;
    char rom_str[17] = "";
    if (rom) rom_a_texto(rom, rom_str);

    if (s_ultimo_evento_falla[f] == 0 || t - s_ultimo_evento_falla[f] >= FALLA_EVENTO_S) {
        s_ultimo_evento_falla[f] = t;
        evento_agregar(falla_nombre(f), rom_str);
    }
    if (s_ultimo_nvs_falla[f] == 0 || t - s_ultimo_nvs_falla[f] >= FALLA_NVS_S) {
        s_ultimo_nvs_falla[f] = t;
        historial_agregar(f, rom, dato);
    }
}

// ── Bus ────────────────────────────────────────────────────────────────────
void diag_ciclo(void)
{
    const ds2482_stats_t *st = ds2482_stats();
    if (st->cortos > s_stats_previo.cortos)
        diag_falla(FALLA_CORTO, 0, st->cortos);
    if (st->i2c_errores > s_stats_previo.i2c_errores)
        diag_falla(FALLA_I2C, 0, st->i2c_errores);
    s_stats_previo = *st;
}

static void ventana_agregar(resultado_escaneo_t r, uint32_t dur_ms)
{
    s_ow.v_res[s_ow.v_pos] = (uint8_t)r;
    s_ow.v_dur[s_ow.v_pos] = dur_ms > 0xFFFF ? 0xFFFF : (uint16_t)dur_ms;
    s_ow.v_pos = (s_ow.v_pos + 1) % VENTANA;
    if (s_ow.v_n < VENTANA) s_ow.v_n++;
}

typedef struct {
    uint32_t n;
    double error_pct, reintentos_pct, dur_prom_ms;
} ventana_resumen_t;

static ventana_resumen_t ventana_resumen(void)
{
    ventana_resumen_t r = {0};
    uint32_t errores = 0, reintentos = 0, dur = 0, con_dur = 0;
    for (uint32_t i = 0; i < s_ow.v_n; i++) {
        switch (s_ow.v_res[i]) {
        case ESC_TRUNCADO:
        case ESC_OTRO:          errores++; break;
        case ESC_OK_REINTENTOS: reintentos++; break;
        default: break;
        }
        if (s_ow.v_res[i] != ESC_VACIO) { dur += s_ow.v_dur[i]; con_dur++; }
    }
    r.n = s_ow.v_n;
    if (r.n) {
        r.error_pct = 100.0 * errores / r.n;
        r.reintentos_pct = 100.0 * reintentos / r.n;
    }
    if (con_dur) r.dur_prom_ms = (double)dur / con_dur;
    return r;
}

static void falla_termina(void)
{
    if (s_ow.fallos_seguidos == 0) return;
    char texto[17];
    snprintf(texto, sizeof(texto), "%lu", (unsigned long)s_ow.fallos_seguidos);
    evento_agregar("BUS_RECUPERADO", texto);
    s_ow.fallos_seguidos = 0;
    s_ow.falla_desde_s = 0;
    s_ow.sospechosa[0] = '\0';
}

void diag_escaneo(esp_err_t resultado, size_t jaulas_presentes)
{
    const ds2482_busqueda_info_t *info = ds2482_ultima_busqueda();
    s_ow.escaneos++;
    s_ow.reintentos_conflicto += info->reintentos_conflicto;
    s_ow.reintentos_crc += info->reintentos_crc;
    s_ow.dur_ultimo_ms = info->duracion_ms;
    if (info->duracion_ms > s_ow.dur_max_ms) s_ow.dur_max_ms = info->duracion_ms;

    resultado_escaneo_t r;
    if (resultado == ESP_OK) {
        bool reintentos = info->reintentos_conflicto || info->reintentos_crc;
        r = reintentos ? ESC_OK_REINTENTOS : ESC_OK;
        s_ow.ok++;
        if (reintentos) s_ow.ok_con_reintentos++;
        s_ow.jaulas_ultimo = jaulas_presentes;
        if (jaulas_presentes > s_ow.jaulas_max) s_ow.jaulas_max = jaulas_presentes;
    } else if (resultado == ESP_ERR_NOT_FOUND) {
        r = ESC_VACIO;
        s_ow.vacios++;
    } else if (resultado == ESP_ERR_INVALID_STATE) {
        r = ESC_TRUNCADO;
        if (info->fallo == DS2482_FALLO_ROM_CRC) s_ow.truncados_crc++;
        else                                     s_ow.truncados_conflicto++;
    } else {
        r = ESC_OTRO;
        s_ow.otros_errores++;
    }
    ventana_agregar(r, info->duracion_ms);

    if (r != ESC_TRUNCADO && r != ESC_OTRO) {
        falla_termina();
        return;
    }

    falla_t f = (r == ESC_OTRO) ? FALLA_I2C
              : (info->fallo == DS2482_FALLO_ROM_CRC) ? FALLA_ROM_CRC
              : FALLA_BUS_CONFLICTO;
    s_ow.hubo_error = true;
    s_ow.err_codigo = f;
    s_ow.err_t_s = ahora_s();
    s_ow.err_bit = info->bit_conflicto;
    s_ow.err_encontradas = info->encontradas;
    s_ow.err_rom_mala = info->rom_mala;

    if (s_ow.fallos_seguidos == 0) {
        // Empieza una falla: si una jaula se conectó hace poco, es sospechosa
        s_ow.falla_desde_s = ahora_s();
        s_ow.sospechosa[0] = '\0';
        if (s_ultima_conexion[0] && ahora_s() - s_ultima_conexion_s <= SOSPECHA_S)
            snprintf(s_ow.sospechosa, sizeof(s_ow.sospechosa), "%s", s_ultima_conexion);
    }
    s_ow.fallos_seguidos++;
    if (s_ow.fallos_seguidos > s_ow.max_fallos_seguidos)
        s_ow.max_fallos_seguidos = s_ow.fallos_seguidos;

    uint32_t dato = (uint32_t)info->bit_conflicto | ((uint32_t)info->encontradas << 8);
    diag_falla(f, info->rom_mala, dato);
}

void diag_bus_vacio(void)
{
    s_ow.ciclos_bus_vacio++;
    falla_termina();
}

void diag_roms(size_t ajenas, size_t duplicadas, uint64_t ultima_ajena)
{
    s_ow.roms_ajenas += ajenas;
    s_ow.roms_duplicadas += duplicadas;
    if (ajenas) s_ow.ultima_ajena = ultima_ajena;
}

void diag_fantasma(void)
{
    s_ow.fantasmas++;
}

void diag_reposo(bool ll_alto, bool slot_alto)
{
    bool mal = !ll_alto && !slot_alto;
    if (mal) diag_falla(FALLA_LINEA_BAJA, 0, 0);
    else if (s_ow.reposo_mal) evento_agregar("LINEA_NORMAL", "");
    s_ow.reposo_mal = mal;
}

bool diag_toca_verificar(void)
{
    return s_ow.fallos_seguidos == 1 || s_ow.fallos_seguidos % VERIFICAR_CADA == 0;
}

void diag_verificacion(size_t responden, size_t no_responden)
{
    s_ow.hubo_verif = true;
    s_ow.verif_t_s = ahora_s();
    s_ow.verif_responden = responden;
    s_ow.verif_no_responden = no_responden;
}

// ── Línea base e historial ─────────────────────────────────────────────────
void diag_guardar_base(size_t jaulas_presentes)
{
    ventana_resumen_t v = ventana_resumen();
    if (v.n < BASE_MIN_ESCANEOS) {
        char texto[64];
        snprintf(texto, sizeof(texto), "BASELINE rechazada: %lu de %d escaneos",
                 (unsigned long)v.n, BASE_MIN_ESCANEOS);
        responder(texto);
        return;
    }
    s_base = (linea_base_t){
        .version = BASE_VERSION,
        .arranque = s_arranque,
        .t_s = ahora_s(),
        .jaulas = jaulas_presentes,
        .duracion_ms = (uint32_t)lround(v.dur_prom_ms),
        .error_pct = (float)v.error_pct,
        .reintentos_pct = (float)v.reintentos_pct,
    };
    s_hay_base = true;
    nvs_guardar_blob("base", &s_base, sizeof(s_base));
    responder("BASELINE guardada");
}

void diag_borrar_base(void)
{
    s_hay_base = false;
    nvs_guardar_blob("base", NULL, 0);
    responder("BASELINE borrada");
}

void diag_borrar_historial(void)
{
    memset(&s_hist, 0, sizeof(s_hist));
    nvs_guardar_blob("hist", NULL, 0);
    responder("HISTORIAL borrado");
}

// ── Prueba de margen ───────────────────────────────────────────────────────
static void correr_prueba(int veces, prueba_t *p)
{
    memset(p, 0, sizeof(*p));
    uint64_t roms[MAX_DEVICES];
    for (int i = 0; i < veces; i++) {
        esp_task_wdt_reset();
        size_t encontradas = 0;
        esp_err_t err = ds2482_search_rom_all(roms, MAX_DEVICES, &encontradas);
        const ds2482_busqueda_info_t *info = ds2482_ultima_busqueda();
        p->escaneos++;
        p->dur_total_ms += info->duracion_ms;
        if (err == ESP_OK) {
            p->ok++;
            if (info->reintentos_conflicto || info->reintentos_crc) p->ok_con_reintentos++;
            if (encontradas > p->jaulas_max) p->jaulas_max = encontradas;
        } else if (err == ESP_ERR_NOT_FOUND) {
            p->vacios++;
        } else if (err == ESP_ERR_INVALID_STATE) {
            p->truncados++;
        } else {
            p->otros++;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

void diag_prueba_margen(ds2482_t *ds2482)
{
    ESP_LOGW(TAG, "Prueba de margen: %d escaneos con APU y %d sin APU",
             PRUEBA_CON_APU, PRUEBA_SIN_APU);
    correr_prueba(PRUEBA_CON_APU, &s_prueba_con_apu);

    // Sin el pull-up activo el bus queda solo con la resistencia: si aun así
    // responde, hay margen; si solo funciona con APU, está al límite
    if (ds2482_configure(ds2482, 0) == ESP_OK) {
        correr_prueba(PRUEBA_SIN_APU, &s_prueba_sin_apu);
    } else {
        memset(&s_prueba_sin_apu, 0, sizeof(s_prueba_sin_apu));
    }
    esp_err_t err = ESP_FAIL;
    for (int i = 0; i < 3 && err != ESP_OK; i++)
        err = ds2482_configure(ds2482, DS2482_CFG_APU);
    if (err != ESP_OK) ESP_LOGE(TAG, "No se pudo restaurar APU tras la prueba");

    s_hay_prueba = true;
    s_prueba_t_s = ahora_s();
    responder(err == ESP_OK ? "TEST terminado" : "TEST terminado, APU sin restaurar");
}

// ── Prueba de esclavos ─────────────────────────────────────────────────────
void diag_prueba_esclavos(ds2482_t *ds2482, const dispositivo_t *d, size_t n)
{
    int64_t inicio = esp_timer_get_time();
    s_prueba_esc_n = 0;
    for (size_t i = 0; i < n && s_prueba_esc_n < MAX_DEVICES; i++) {
        if (!d[i].presente) continue;
        prueba_esclavo_t *r = &s_prueba_esc[s_prueba_esc_n++];
        prueba_esclavo_correr(ds2482, d[i].rom, r);
        ESP_LOGI(TAG, "Prueba %s: responde %d/%d, lecturas %d/%d, %s",
                 d[i].rom_str, r->responde, PRUEBA_ESCLAVO_VECES,
                 r->lecturas_ok, PRUEBA_ESCLAVO_VECES, esclavo_datos_nombre(r->datos));
    }
    s_prueba_esc_dur_ms = (uint32_t)((esp_timer_get_time() - inicio) / 1000);
    s_hay_prueba_esc = true;
    s_prueba_esc_t_s = ahora_s();
    responder(s_prueba_esc_n ? "TEST_ESCLAVOS terminado" : "TEST_ESCLAVOS: sin jaulas conectadas");
}

// ── JSON ───────────────────────────────────────────────────────────────────
static cJSON *json_ventana(void)
{
    ventana_resumen_t v = ventana_resumen();
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "escaneos", v.n);
    cJSON_AddNumberToObject(o, "error_pct", redondear1(v.error_pct));
    cJSON_AddNumberToObject(o, "reintentos_pct", redondear1(v.reintentos_pct));
    cJSON_AddNumberToObject(o, "duracion_ms", redondear1(v.dur_prom_ms));
    return o;
}

static cJSON *json_esp32(void)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "uptime_ms", (double)(esp_timer_get_time() / 1000));
    cJSON_AddNumberToObject(o, "reset_reason", esp_reset_reason());
    const char *causa = idj_restart_anterior();
    if (causa) cJSON_AddStringToObject(o, "restart_cause", causa);
    else       cJSON_AddNullToObject(o, "restart_cause");
    cJSON_AddNumberToObject(o, "free_heap_bytes", esp_get_free_heap_size());
    cJSON_AddNumberToObject(o, "min_free_heap_bytes", esp_get_minimum_free_heap_size());
    const esp_app_desc_t *app = esp_app_get_description();
    cJSON_AddStringToObject(o, "firmware_version", app->version);
    cJSON_AddStringToObject(o, "idf_version", app->idf_ver);
    cJSON_AddBoolToObject(o, "mqtt_connected", mqtt_status);
    wifi_ap_record_t ap;
    bool wifi_ok = esp_wifi_sta_get_ap_info(&ap) == ESP_OK;
    cJSON_AddBoolToObject(o, "wifi_connected", wifi_ok);
    if (wifi_ok) cJSON_AddNumberToObject(o, "rssi_dbm", ap.rssi);
    else         cJSON_AddNullToObject(o, "rssi_dbm");
    cJSON_AddNumberToObject(o, "arranques", s_arranque);
    cJSON_AddNumberToObject(o, "wifi_desconexiones", wifi_desconexiones());
    cJSON_AddNumberToObject(o, "mqtt_conexiones", mqtt_conexiones());
    cJSON_AddBoolToObject(o, "log_en_vivo", mqtt_log_en_vivo());
    cJSON_AddBoolToObject(o, "log_previo", mqtt_log_hay_previo());
    cJSON_AddNumberToObject(o, "log_lineas_descartadas", mqtt_log_descartadas());
    return o;
}

static cJSON *json_ds2482(uint32_t intentos)
{
    const ds2482_stats_t *st = ds2482_stats();
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "detectado", true);
    cJSON_AddNumberToObject(o, "intentos_arranque", intentos);
    cJSON_AddNumberToObject(o, "i2c_errores", st->i2c_errores);
    cJSON_AddNumberToObject(o, "busy_timeouts", st->busy_timeouts);
    cJSON_AddNumberToObject(o, "resets_chip", st->resets_chip);
    cJSON_AddNumberToObject(o, "chip_reiniciado", st->chip_reiniciado);
    cJSON_AddNumberToObject(o, "config_reaplicada", st->config_reaplicada);
    cJSON *s = cJSON_AddObjectToObject(o, "ultimo_status");
    cJSON_AddBoolToObject(s, "ppd", (st->ultimo_status & 0x02) != 0);
    cJSON_AddBoolToObject(s, "sd", (st->ultimo_status & 0x04) != 0);
    cJSON_AddBoolToObject(s, "ll", (st->ultimo_status & 0x08) != 0);
    cJSON_AddBoolToObject(s, "rst", (st->ultimo_status & 0x10) != 0);
    return o;
}

static cJSON *json_onewire(void)
{
    const ds2482_stats_t *st = ds2482_stats();
    cJSON *o = cJSON_CreateObject();
    const char *estado = s_ow.reposo_mal ? "LINEA_BAJA"
                       : s_ow.fallos_seguidos ? falla_nombre(s_ow.err_codigo)
                       : "OK";
    cJSON_AddStringToObject(o, "estado", estado);
    cJSON_AddNumberToObject(o, "escaneos", s_ow.escaneos);
    cJSON_AddNumberToObject(o, "ok", s_ow.ok);
    cJSON_AddNumberToObject(o, "ok_con_reintentos", s_ow.ok_con_reintentos);
    cJSON_AddNumberToObject(o, "vacios", s_ow.vacios);
    cJSON_AddNumberToObject(o, "ciclos_bus_vacio", s_ow.ciclos_bus_vacio);
    cJSON_AddNumberToObject(o, "truncados_conflicto", s_ow.truncados_conflicto);
    cJSON_AddNumberToObject(o, "truncados_rom_crc", s_ow.truncados_crc);
    cJSON_AddNumberToObject(o, "otros_errores", s_ow.otros_errores);
    cJSON_AddNumberToObject(o, "reintentos_conflicto", s_ow.reintentos_conflicto);
    cJSON_AddNumberToObject(o, "reintentos_crc", s_ow.reintentos_crc);
    cJSON_AddItemToObject(o, "ventana", json_ventana());
    cJSON_AddNumberToObject(o, "fallos_seguidos", s_ow.fallos_seguidos);
    cJSON_AddNumberToObject(o, "max_fallos_seguidos", s_ow.max_fallos_seguidos);

    cJSON *d = cJSON_AddObjectToObject(o, "duracion_ms");
    cJSON_AddNumberToObject(d, "ultimo", s_ow.dur_ultimo_ms);
    cJSON_AddNumberToObject(d, "max", s_ow.dur_max_ms);

    cJSON *j = cJSON_AddObjectToObject(o, "jaulas");
    cJSON_AddNumberToObject(j, "ultimo", s_ow.jaulas_ultimo);
    cJSON_AddNumberToObject(j, "max", s_ow.jaulas_max);

    cJSON *r = cJSON_AddObjectToObject(o, "resets");
    cJSON_AddNumberToObject(r, "total", st->resets_1wire);
    cJSON_AddNumberToObject(r, "sin_presencia", st->sin_presencia);
    cJSON_AddNumberToObject(r, "cortos", st->cortos);
    cJSON_AddNumberToObject(r, "linea_baja", st->linea_baja_reset);

    cJSON *rp = cJSON_AddObjectToObject(o, "reposo");
    cJSON_AddNumberToObject(rp, "pruebas", st->pruebas_reposo);
    cJSON_AddNumberToObject(rp, "ll_bajo", st->reposo_ll_bajo);
    cJSON_AddNumberToObject(rp, "slot_bajo", st->reposo_slot_bajo);
    cJSON_AddBoolToObject(rp, "linea_baja_ahora", s_ow.reposo_mal);

    cJSON *rm = cJSON_AddObjectToObject(o, "roms");
    cJSON_AddNumberToObject(rm, "ajenas", s_ow.roms_ajenas);
    if (s_ow.roms_ajenas) {
        char t[17];
        rom_a_texto(s_ow.ultima_ajena, t);
        cJSON_AddStringToObject(rm, "ultima_ajena", t);
    }
    cJSON_AddNumberToObject(rm, "duplicadas", s_ow.roms_duplicadas);
    cJSON_AddNumberToObject(rm, "fantasmas", s_ow.fantasmas);

    if (s_ow.hubo_error) {
        cJSON *e = cJSON_AddObjectToObject(o, "ultimo_error");
        cJSON_AddStringToObject(e, "codigo", falla_nombre(s_ow.err_codigo));
        cJSON_AddNumberToObject(e, "t_s", s_ow.err_t_s);
        cJSON_AddNumberToObject(e, "bit", s_ow.err_bit);
        cJSON_AddNumberToObject(e, "encontradas", s_ow.err_encontradas);
        if (s_ow.err_rom_mala) {
            char t[17];
            rom_a_texto(s_ow.err_rom_mala, t);
            cJSON_AddStringToObject(e, "rom_mala", t);
        } else {
            cJSON_AddNullToObject(e, "rom_mala");
        }
    } else {
        cJSON_AddNullToObject(o, "ultimo_error");
    }

    if (s_ow.fallos_seguidos) {
        cJSON *f = cJSON_AddObjectToObject(o, "falla_actual");
        cJSON_AddNumberToObject(f, "desde_s", s_ow.falla_desde_s);
        if (s_ow.sospechosa[0]) cJSON_AddStringToObject(f, "sospechosa", s_ow.sospechosa);
        else                    cJSON_AddNullToObject(f, "sospechosa");
    } else {
        cJSON_AddNullToObject(o, "falla_actual");
    }

    if (s_ow.hubo_verif) {
        cJSON *v = cJSON_AddObjectToObject(o, "verificacion");
        cJSON_AddNumberToObject(v, "t_s", s_ow.verif_t_s);
        cJSON_AddNumberToObject(v, "responden", s_ow.verif_responden);
        cJSON_AddNumberToObject(v, "no_responden", s_ow.verif_no_responden);
    } else {
        cJSON_AddNullToObject(o, "verificacion");
    }
    return o;
}

static cJSON *json_jaulas(const dispositivo_t *d, size_t n)
{
    cJSON *a = cJSON_CreateArray();
    for (size_t i = 0; i < n; i++) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "rom", d[i].rom_str);
        cJSON_AddStringToObject(o, "unidad", d[i].asignado ? d[i].unidad : "SIN_ASIGNAR");
        cJSON_AddBoolToObject(o, "presente", d[i].presente);
        cJSON_AddNumberToObject(o, "ausencias", d[i].ausencias);
        cJSON_AddNumberToObject(o, "conexiones", d[i].conexiones);
        cJSON_AddNumberToObject(o, "desconexiones", d[i].desconexiones);
        cJSON_AddNumberToObject(o, "t_conexion_s", d[i].t_conexion_s);
        cJSON_AddNumberToObject(o, "t_desconexion_s", d[i].t_desconexion_s);
        cJSON *e = cJSON_AddObjectToObject(o, "eeprom");
        cJSON_AddNumberToObject(e, "ok", d[i].eeprom_ok);
        cJSON_AddNumberToObject(e, "fallos", d[i].eeprom_fallos);
        cJSON_AddNumberToObject(e, "crc", d[i].eeprom_crc);
        cJSON_AddBoolToObject(e, "crc_error_ahora", d[i].crc_error);
        cJSON_AddNumberToObject(e, "lecturas_comparadas", d[i].lecturas_comparadas);
        cJSON_AddNumberToObject(e, "bits_distintos", d[i].bits_distintos);
        switch (d[i].verificacion) {
        case VERIF_RESPONDE:
            cJSON_AddStringToObject(o, "verificacion", "responde");
            break;
        case VERIF_NO_RESPONDE:
            cJSON_AddStringToObject(o, "verificacion", "no_responde");
            cJSON_AddNumberToObject(o, "verif_bit", d[i].verif_bit);
            break;
        default:
            cJSON_AddNullToObject(o, "verificacion");
        }
        cJSON_AddItemToArray(a, o);
    }
    return a;
}

static cJSON *json_eventos(void)
{
    cJSON *a = cJSON_CreateArray();
    uint32_t n = s_eventos_n < EVENTOS_MAX ? s_eventos_n : EVENTOS_MAX;
    for (uint32_t i = 0; i < n; i++) {
        const evento_t *e = &s_eventos[(s_eventos_n - n + i) % EVENTOS_MAX];
        cJSON *o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "t_s", e->t_s);
        cJSON_AddStringToObject(o, "tipo", e->tipo);
        if (e->rom[0]) cJSON_AddStringToObject(o, "rom", e->rom);
        cJSON_AddItemToArray(a, o);
    }
    return a;
}

static cJSON *json_historial(void)
{
    cJSON *a = cJSON_CreateArray();
    for (uint32_t i = 0; i < s_hist.n; i++) {
        uint32_t idx = (s_hist.pos + HISTORIAL_MAX - s_hist.n + i) % HISTORIAL_MAX;
        const historial_entrada_t *e = &s_hist.e[idx];
        cJSON *o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "arranque", e->arranque);
        cJSON_AddNumberToObject(o, "t_s", e->t_s);
        cJSON_AddStringToObject(o, "codigo", falla_nombre((falla_t)e->codigo));
        if (e->codigo == FALLA_ARRANQUE) {
            cJSON_AddNumberToObject(o, "reset_reason", e->dato & 0xFF);
            const char *causa = idj_restart_nombre((idj_restart_t)(e->dato >> 8));
            if (causa) cJSON_AddStringToObject(o, "restart_cause", causa);
        } else if (e->codigo == FALLA_BUS_CONFLICTO || e->codigo == FALLA_ROM_CRC) {
            cJSON_AddNumberToObject(o, "bit", e->dato & 0xFF);
            cJSON_AddNumberToObject(o, "encontradas", e->dato >> 8);
        } else {
            cJSON_AddNumberToObject(o, "dato", e->dato);
        }
        if (e->rom) {
            char t[17];
            rom_a_texto(e->rom, t);
            cJSON_AddStringToObject(o, "rom", t);
        }
        cJSON_AddItemToArray(a, o);
    }
    return a;
}

static cJSON *json_prueba(const prueba_t *p)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "escaneos", p->escaneos);
    cJSON_AddNumberToObject(o, "ok", p->ok);
    cJSON_AddNumberToObject(o, "ok_con_reintentos", p->ok_con_reintentos);
    cJSON_AddNumberToObject(o, "vacios", p->vacios);
    cJSON_AddNumberToObject(o, "truncados", p->truncados);
    cJSON_AddNumberToObject(o, "otros", p->otros);
    cJSON_AddNumberToObject(o, "exito_pct",
                            p->escaneos ? redondear1(100.0 * p->ok / p->escaneos) : 0);
    cJSON_AddNumberToObject(o, "duracion_ms",
                            p->escaneos ? redondear1((double)p->dur_total_ms / p->escaneos) : 0);
    cJSON_AddNumberToObject(o, "jaulas_max", p->jaulas_max);
    return o;
}

static cJSON *json_prueba_esclavos(void)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "t_s", s_prueba_esc_t_s);
    cJSON_AddNumberToObject(o, "duracion_ms", s_prueba_esc_dur_ms);
    cJSON_AddNumberToObject(o, "veces", PRUEBA_ESCLAVO_VECES);
    cJSON *a = cJSON_AddArrayToObject(o, "esclavos");
    for (size_t i = 0; i < s_prueba_esc_n; i++) {
        const prueba_esclavo_t *r = &s_prueba_esc[i];
        char t[17];
        rom_a_texto(r->rom, t);
        cJSON *e = cJSON_CreateObject();
        cJSON_AddStringToObject(e, "rom", t);
        cJSON_AddNumberToObject(e, "responde", r->responde);
        cJSON_AddNumberToObject(e, "lecturas_ok", r->lecturas_ok);
        cJSON_AddNumberToObject(e, "bits_distintos", r->bits_distintos);
        cJSON_AddStringToObject(e, "datos", esclavo_datos_nombre(r->datos));
        cJSON_AddItemToArray(a, e);
    }
    return o;
}

void diag_publicar(const dispositivo_t *d, size_t n, uint32_t intentos_ds2482)
{
    if (!mqtt_status) return;

    cJSON *root = cJSON_CreateObject();
    if (!root) return;
    cJSON_AddNumberToObject(root, "schema", 1);
    cJSON_AddStringToObject(root, "device", mqtt_device_id());
    cJSON_AddStringToObject(root, "tipo", "IDJ");
    cJSON_AddItemToObject(root, "esp32", json_esp32());
    cJSON_AddItemToObject(root, "ds2482", json_ds2482(intentos_ds2482));
    cJSON_AddItemToObject(root, "onewire", json_onewire());
    cJSON_AddItemToObject(root, "jaulas", json_jaulas(d, n));
    cJSON_AddItemToObject(root, "eventos", json_eventos());
    cJSON_AddItemToObject(root, "historial", json_historial());

    if (s_hay_base) {
        cJSON *b = cJSON_AddObjectToObject(root, "linea_base");
        cJSON_AddNumberToObject(b, "arranque", s_base.arranque);
        cJSON_AddNumberToObject(b, "t_s", s_base.t_s);
        cJSON_AddNumberToObject(b, "jaulas", s_base.jaulas);
        cJSON_AddNumberToObject(b, "duracion_ms", s_base.duracion_ms);
        cJSON_AddNumberToObject(b, "error_pct", redondear1(s_base.error_pct));
        cJSON_AddNumberToObject(b, "reintentos_pct", redondear1(s_base.reintentos_pct));
    } else {
        cJSON_AddNullToObject(root, "linea_base");
    }

    if (s_hay_prueba) {
        cJSON *p = cJSON_AddObjectToObject(root, "prueba_margen");
        cJSON_AddNumberToObject(p, "t_s", s_prueba_t_s);
        cJSON_AddItemToObject(p, "con_apu", json_prueba(&s_prueba_con_apu));
        cJSON_AddItemToObject(p, "sin_apu", json_prueba(&s_prueba_sin_apu));
    } else {
        cJSON_AddNullToObject(root, "prueba_margen");
    }
    // Siempre presente: así la pantalla sabe que este firmware la tiene
    if (s_hay_prueba_esc) cJSON_AddItemToObject(root, "prueba_esclavos", json_prueba_esclavos());
    else                  cJSON_AddNullToObject(root, "prueba_esclavos");

    if (s_respuesta[0]) {
        cJSON *r = cJSON_AddObjectToObject(root, "respuesta");
        cJSON_AddStringToObject(r, "texto", s_respuesta);
        cJSON_AddNumberToObject(r, "t_s", s_respuesta_t_s);
    }

    char *payload = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!payload) {
        ESP_LOGW(TAG, "Sin memoria para el DIAG");
        return;
    }
    char topic[48];
    snprintf(topic, sizeof(topic), "GIO/DIAG/%s", mqtt_device_id());
    int id = esp_mqtt_client_publish(mqtt_client, topic, payload, 0, 0, 0);
    if (id < 0) ESP_LOGW(TAG, "DIAG no publicado: %d", id);
    else        ESP_LOGI(TAG, "DIAG publicado (%u bytes)", (unsigned)strlen(payload));
    cJSON_free(payload);
}
