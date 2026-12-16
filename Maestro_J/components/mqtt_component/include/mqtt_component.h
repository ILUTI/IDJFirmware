#ifndef MQTT_COMPONENT_H
#define MQTT_COMPONENT_H


#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"

#include "cJSON.h"

#include "lwip/sockets.h"
#include "lwip/dns.h"
#include "lwip/netdb.h"

#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "mqtt_client.h"

#include "sdkconfig.h"
#include "idj_restart.h"

#define MQTT_TAG "MQTT_COMPONENT"
#define BROKER  "10.1.24.1"
extern esp_mqtt_client_handle_t mqtt_client;
extern bool mqtt_status;

void mqtt_app_start(void);

// Identificador del equipo, "IDJ-XXXX" (últimos bytes de la MAC)
const char *mqtt_device_id(void);
// Veces que conectó con el broker desde el arranque
uint32_t mqtt_conexiones(void);

// Pedidos recibidos en GIO/<IDJ-XXXX>/diag; los atiende el lazo principal
#define MQTT_PEDIDO_DIAG          (1u << 0)   // "DIAG": publicar el DIAG ya
#define MQTT_PEDIDO_TEST          (1u << 1)   // "TEST": prueba de margen del bus
#define MQTT_PEDIDO_BASE          (1u << 2)   // "BASELINE": guardar la línea base
#define MQTT_PEDIDO_BASE_BORRAR   (1u << 3)   // "BASELINE_BORRAR"
#define MQTT_PEDIDO_HIST_BORRAR   (1u << 4)   // "HISTORIAL_BORRAR"
#define MQTT_PEDIDO_TEST_ESCLAVOS (1u << 5)   // "TEST_ESCLAVOS": prueba de cada jaula
// Devuelve los pedidos pendientes y los limpia
uint32_t mqtt_tomar_pedidos(void);

// Log del ESP por MQTT (mqtt_log.c)
void mqtt_log_init(void);   // primero en app_main, para capturar el arranque
void mqtt_log_comando(const char *data, int len);
uint32_t mqtt_log_descartadas(void);
bool mqtt_log_en_vivo(void);
bool mqtt_log_hay_previo(void);

void pgn_configure_handler(cJSON *payload);
void dnv_configure_handler(cJSON *payload);
#endif // MQTT_COMPONENT_H  // End of the include guard