// Diagnóstico del IDJ Maestro: estadísticas del bus 1-Wire, historial de
// fallas en NVS, línea base, prueba de margen y publicación en
// GIO/DIAG/<IDJ-XXXX>. Todo se llama desde la tarea principal, la única que
// usa el bus.
#pragma once
#include <stddef.h>
#include "esp_err.h"
#include "ds2482.h"
#include "idj.h"

typedef enum {
    FALLA_NINGUNA = 0,
    FALLA_BUS_CONFLICTO,
    FALLA_ROM_CRC,
    FALLA_LINEA_BAJA,
    FALLA_CORTO,
    FALLA_DS2482_REINICIADO,
    FALLA_DS2482_NO_DETECTADO,
    FALLA_EEPROM_CRC,
    FALLA_BUS_IRRECUPERABLE,
    FALLA_I2C,
    FALLA_ARRANQUE,            // arranque tras un reinicio que no fue encendido
    FALLA_MAX,
} falla_t;

const char *falla_nombre(falla_t f);

// Después de init_nvs_component()
void diag_init(void);

// Registra una falla: evento en RAM y entrada en el historial de NVS.
// Repetirla seguido no inunda: hay un intervalo mínimo por código.
void diag_falla(falla_t f, uint64_t rom, uint32_t dato);

// Evento de jaula para la lista de eventos (solo RAM)
void diag_evento(const char *tipo, const char *rom_str);
// Una jaula se conectó: candidata a culpable si el bus empieza a fallar
void diag_conexion(const char *rom_str);

// Al principio de cada ciclo, con los contadores del driver al día
void diag_ciclo(void);
// Resultado de ds2482_search_rom_all (lee el detalle del driver)
void diag_escaneo(esp_err_t resultado, size_t jaulas_presentes);
void diag_bus_vacio(void);
void diag_roms(size_t ajenas, size_t duplicadas, uint64_t ultima_ajena);
void diag_fantasma(void);
void diag_reposo(bool ll_alto, bool slot_alto);
// Durante una falla del bus, si toca verificar las jaulas una por una
bool diag_toca_verificar(void);
void diag_verificacion(size_t responden, size_t no_responden);

// Pedidos por MQTT
void diag_guardar_base(size_t jaulas_presentes);
void diag_borrar_base(void);
void diag_borrar_historial(void);
void diag_prueba_margen(ds2482_t *ds2482);
// Prueba una por una las jaulas presentes; el resultado sale en prueba_esclavos
void diag_prueba_esclavos(ds2482_t *ds2482, const dispositivo_t *d, size_t n);

// Publica GIO/DIAG/<IDJ-XXXX>
void diag_publicar(const dispositivo_t *d, size_t n, uint32_t intentos_ds2482);
