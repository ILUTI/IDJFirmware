// Log del ESP por MQTT
//
// Cada línea de ESP_LOGx sigue saliendo por el puerto serie y además se copia
// a un buffer circular en RTC RAM (sobrevive a esp_restart(), pánico y
// watchdog, no a un corte de energía). Una tarea de baja prioridad lo publica
// en GIO/LOG/<IDJ-XXXX> cuando se pide por GIO/<IDJ-XXXX>/log:
//   DUMP  envía lo que hay en el buffer (incluye el arranque si es reciente)
//   PREV  envía lo que quedó del arranque anterior (lo previo a un reinicio)
//   ON    envía cada línea nueva, en vivo; se apaga sola a los 15 min
//   OFF   apaga el envío en vivo
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mqtt_component.h"
#include "esp_attr.h"
#include "esp_system.h"

#define LOG_TAG          "MQTT_LOG"
#define LOG_BUF_LEN      4096
#define LOG_LINEA_MAX    512
#define LOG_CHUNK        1024
#define LOG_MAGIC        0x4C4F4721u   /* "LOG!" */
#define LOG_VIVO_MAX_US  (15LL * 60 * 1000 * 1000)
#define LOG_PERIODO_MS   1000

typedef struct {
    uint32_t magic;
    uint32_t total;      // bytes escritos desde el arranque (posición = total % LEN)
    uint32_t control;    // magic ^ total, para descartar basura tras un encendido
    char     buf[LOG_BUF_LEN];
} log_rtc_t;

RTC_NOINIT_ATTR static log_rtc_t s_rtc;

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static vprintf_like_t s_vprintf_original = NULL;
static TaskHandle_t s_tarea = NULL;
static char s_linea[LOG_LINEA_MAX];
static bool s_linea_ocupada = false;
static volatile uint32_t s_descartadas = 0;

// Copia del arranque anterior (heap), NULL si no había nada válido
static char *s_previo = NULL;
static size_t s_previo_len = 0;
static int s_previo_reset = -1;

// Pedidos: los fija el handler MQTT, los atiende la tarea
static volatile bool s_pedir_dump = false;
static volatile bool s_pedir_previo = false;
static volatile bool s_vivo = false;
static int64_t s_vivo_desde_us = 0;
static uint32_t s_vivo_leido = 0;

static char s_topic[48];
static char s_chunk[LOG_CHUNK + 1];

static void ring_escribir(const char *datos, size_t n)
{
    portENTER_CRITICAL(&s_mux);
    for (size_t i = 0; i < n; i++)
        s_rtc.buf[(s_rtc.total + i) % LOG_BUF_LEN] = datos[i];
    s_rtc.total += n;
    s_rtc.control = s_rtc.magic ^ s_rtc.total;
    portEXIT_CRITICAL(&s_mux);
}

// Copia hasta max bytes desde la posición absoluta desde; devuelve cuántos.
// Si desde quedó sobrescrito avanza al dato más viejo que sigue en el buffer.
static size_t ring_leer(uint32_t *desde, char *dst, size_t max, uint32_t *perdidos)
{
    size_t n;
    portENTER_CRITICAL(&s_mux);
    uint32_t total = s_rtc.total;
    uint32_t viejo = total > LOG_BUF_LEN ? total - LOG_BUF_LEN : 0;
    *perdidos = 0;
    if (*desde < viejo) {
        *perdidos = viejo - *desde;
        *desde = viejo;
    }
    n = total - *desde;
    if (n > max) n = max;
    for (size_t i = 0; i < n; i++)
        dst[i] = s_rtc.buf[(*desde + i) % LOG_BUF_LEN];
    *desde += n;
    portEXIT_CRITICAL(&s_mux);
    return n;
}

static int log_vprintf(const char *fmt, va_list args)
{
    va_list copia;
    va_copy(copia, args);
    int r = s_vprintf_original(fmt, args);

    // Las líneas que genera la propia publicación no se capturan: si no,
    // cada envío produciría líneas nuevas para enviar, sin fin
    if (s_tarea != NULL && xTaskGetCurrentTaskHandle() == s_tarea) {
        va_end(copia);
        return r;
    }

    // Un solo buffer de formato: si otra tarea lo está usando, la línea se
    // pierde (solo en MQTT, el puerto serie la tiene) en vez de bloquear
    bool libre;
    portENTER_CRITICAL(&s_mux);
    libre = !s_linea_ocupada;
    if (libre) s_linea_ocupada = true;
    portEXIT_CRITICAL(&s_mux);

    if (libre) {
        int n = vsnprintf(s_linea, sizeof(s_linea), fmt, copia);
        if (n > 0) {
            if (n >= (int)sizeof(s_linea)) {
                n = sizeof(s_linea) - 1;
                s_linea[n - 1] = '\n';
            }
            ring_escribir(s_linea, n);
        }
        portENTER_CRITICAL(&s_mux);
        s_linea_ocupada = false;
        portEXIT_CRITICAL(&s_mux);
    } else {
        s_descartadas++;
    }
    va_end(copia);
    return r;
}

static bool publicar(const char *datos, size_t n)
{
    if (!mqtt_status) return false;
    return esp_mqtt_client_publish(mqtt_client, s_topic, datos, n, 0, 0) >= 0;
}

static void enviar_dump(void)
{
    uint32_t desde = 0, perdidos = 0;
    int n = snprintf(s_chunk, sizeof(s_chunk), "=== DUMP %s uptime=%llu s ===\n",
                     mqtt_device_id(),
                     (unsigned long long)(esp_timer_get_time() / 1000000));
    publicar(s_chunk, n);
    size_t leidos;
    while ((leidos = ring_leer(&desde, s_chunk, LOG_CHUNK, &perdidos)) > 0) {
        if (!publicar(s_chunk, leidos)) return;
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    publicar("=== FIN DUMP ===\n", 17);
}

static void enviar_previo(void)
{
    if (s_previo == NULL) {
        int n = snprintf(s_chunk, sizeof(s_chunk),
                         "=== SIN LOG DEL ARRANQUE ANTERIOR (reset_reason=%d) ===\n",
                         (int)esp_reset_reason());
        publicar(s_chunk, n);
        return;
    }
    int n = snprintf(s_chunk, sizeof(s_chunk),
                     "=== LOG ARRANQUE ANTERIOR %s (reset_reason=%d) ===\n",
                     mqtt_device_id(), s_previo_reset);
    publicar(s_chunk, n);
    for (size_t pos = 0; pos < s_previo_len; pos += LOG_CHUNK) {
        size_t len = s_previo_len - pos;
        if (len > LOG_CHUNK) len = LOG_CHUNK;
        if (!publicar(s_previo + pos, len)) return;
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    publicar("=== FIN LOG ANTERIOR ===\n", 25);
}

static void enviar_vivo(void)
{
    uint32_t perdidos = 0;
    size_t leidos;
    while ((leidos = ring_leer(&s_vivo_leido, s_chunk, LOG_CHUNK, &perdidos)) > 0) {
        if (perdidos) {
            char aviso[48];
            int n = snprintf(aviso, sizeof(aviso), "[... %lu bytes perdidos ...]\n",
                             (unsigned long)perdidos);
            publicar(aviso, n);
        }
        if (!publicar(s_chunk, leidos)) return;
    }
}

static void tarea_log(void *arg)
{
    for (;;) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(LOG_PERIODO_MS));
        if (!mqtt_status) continue;

        if (s_pedir_previo) {
            s_pedir_previo = false;
            enviar_previo();
        }
        if (s_pedir_dump) {
            s_pedir_dump = false;
            enviar_dump();
        }
        if (s_vivo) {
            if (esp_timer_get_time() - s_vivo_desde_us > LOG_VIVO_MAX_US) {
                s_vivo = false;
                publicar("=== LOG EN VIVO APAGADO (15 min) ===\n", 37);
                continue;
            }
            enviar_vivo();
        }
    }
}

void mqtt_log_init(void)
{
    esp_reset_reason_t motivo = esp_reset_reason();
    bool valido = s_rtc.magic == LOG_MAGIC &&
                  s_rtc.control == (s_rtc.magic ^ s_rtc.total) &&
                  motivo != ESP_RST_POWERON;
    if (valido && s_rtc.total > 0) {
        size_t len = s_rtc.total < LOG_BUF_LEN ? s_rtc.total : LOG_BUF_LEN;
        s_previo = malloc(len);
        if (s_previo) {
            uint32_t inicio = s_rtc.total - len;
            for (size_t i = 0; i < len; i++)
                s_previo[i] = s_rtc.buf[(inicio + i) % LOG_BUF_LEN];
            s_previo_len = len;
            s_previo_reset = (int)motivo;
        }
    }
    s_rtc.magic = LOG_MAGIC;
    s_rtc.total = 0;
    s_rtc.control = s_rtc.magic ^ s_rtc.total;

    snprintf(s_topic, sizeof(s_topic), "GIO/LOG/%s", mqtt_device_id());
    xTaskCreate(tarea_log, "mqtt_log", 4096, NULL, 2, &s_tarea);
    // vprintf es el destino por defecto: así el hook es usable aun si una
    // línea entra justo antes de que se guarde el destino anterior
    s_vprintf_original = &vprintf;
    vprintf_like_t anterior = esp_log_set_vprintf(log_vprintf);
    if (anterior) s_vprintf_original = anterior;
}

void mqtt_log_comando(const char *data, int len)
{
    if (len == 4 && strncmp(data, "DUMP", 4) == 0) {
        s_pedir_dump = true;
    } else if (len == 4 && strncmp(data, "PREV", 4) == 0) {
        s_pedir_previo = true;
    } else if (len == 2 && strncmp(data, "ON", 2) == 0) {
        // Arranca desde lo último escrito: lo anterior se pide con DUMP
        portENTER_CRITICAL(&s_mux);
        s_vivo_leido = s_rtc.total;
        portEXIT_CRITICAL(&s_mux);
        s_vivo_desde_us = esp_timer_get_time();
        s_vivo = true;
    } else if (len == 3 && strncmp(data, "OFF", 3) == 0) {
        s_vivo = false;
    } else {
        ESP_LOGW(LOG_TAG, "Comando de log inválido: %.*s", len, data);
        return;
    }
    if (s_tarea) xTaskNotifyGive(s_tarea);
}

uint32_t mqtt_log_descartadas(void)
{
    return s_descartadas;
}

bool mqtt_log_en_vivo(void)
{
    return s_vivo;
}

bool mqtt_log_hay_previo(void)
{
    return s_previo != NULL;
}
