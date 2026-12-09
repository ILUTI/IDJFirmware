#pragma once

#include <stdint.h> 
#include <stdbool.h> 
#include "esp_err.h"
#include "driver/i2c.h"

// Dirección I2C por defecto del DS2482-100 (AD0 y AD1 conectados a GND)
#define DS2482_I2C_ADDR 0x18

typedef struct {
    i2c_port_t i2c_num;
    uint8_t address;
} ds2482_t;

esp_err_t ds2482_init(ds2482_t *dev, i2c_port_t i2c_num, uint8_t address);
esp_err_t ds2482_reset(ds2482_t *dev);
esp_err_t ds2482_1wire_reset(bool *presence);
esp_err_t ds2482_write_byte(uint8_t byte);
esp_err_t ds2482_read_byte(uint8_t *data);
esp_err_t ds2482_search_rom(uint64_t *rom_code);

esp_err_t ds2482_set_read_pointer(uint8_t reg);
esp_err_t ds2482_read_register(uint8_t *value);
esp_err_t ds2482_busy_wait();
esp_err_t ds2482_1wire_triplet(uint8_t direction, uint8_t *status);
esp_err_t ds2482_read_status(ds2482_t *dev, uint8_t *status);
esp_err_t ds2482_search_rom_all(uint64_t *roms, size_t max_devices, size_t *found);

// Causa del último escaneo truncado (ESP_ERR_INVALID_STATE en search_rom_all)
typedef enum {
    DS2482_FALLO_NINGUNO = 0,
    DS2482_FALLO_CONFLICTO,   // (1,1): ningún esclavo respondió un bit
    DS2482_FALLO_ROM_CRC,     // ROM completa con CRC-8 inválido
} ds2482_fallo_busqueda_t;

// Detalle de la última llamada a ds2482_search_rom_all
typedef struct {
    ds2482_fallo_busqueda_t fallo;   // causa si quedó truncada
    uint32_t reintentos_conflicto;   // también cuenta los que se recuperaron
    uint32_t reintentos_crc;
    int      bit_conflicto;          // último bit con (1,1); 0 = ninguno
    uint64_t rom_mala;               // última ROM con CRC-8 inválido; 0 = ninguna
    size_t   encontradas;            // ROMs válidas (hasta el fallo, si lo hubo)
    uint32_t duracion_ms;
} ds2482_busqueda_info_t;

const ds2482_busqueda_info_t *ds2482_ultima_busqueda(void);

// Contadores acumulados desde el arranque
typedef struct {
    uint32_t i2c_errores;
    uint32_t busy_timeouts;
    uint32_t resets_chip;          // Device Reset enviados por el firmware
    uint32_t chip_reiniciado;      // RST=1 sin que el firmware lo pidiera
    uint32_t config_reaplicada;
    uint32_t resets_1wire;
    uint32_t sin_presencia;
    uint32_t cortos;               // SD tras un reset 1-Wire
    uint32_t linea_baja_reset;     // LL=0 tras un reset 1-Wire
    uint32_t pruebas_reposo;
    uint32_t reposo_ll_bajo;
    uint32_t reposo_slot_bajo;
    uint8_t  ultimo_status;        // status del último reset 1-Wire
} ds2482_stats_t;

const ds2482_stats_t *ds2482_stats(void);

// Pruebas activas del bus
esp_err_t ds2482_verificar_rom(uint64_t rom, int *bit_fallo);
esp_err_t ds2482_1wire_bit(uint8_t bit, uint8_t *leido);
esp_err_t ds2482_linea_en_reposo(bool *ll_alto, bool *slot_alto);

// CRC-8 Dallas/Maxim sobre los 7 primeros bytes de una ROM 1-Wire.
// Debe coincidir con el byte 7 (rom8[7]) para que la ROM sea válida.
uint8_t ds2482_rom_crc8(const uint8_t *rom8);

// Bits del registro de configuración del DS2482
#define DS2482_CFG_APU  (1 << 0)  // Active Pullup — necesario para cables largos
#define DS2482_CFG_SPU  (1 << 2)  // Strong Pullup
#define DS2482_CFG_1WS  (1 << 3)  // 1-Wire Speed (overdrive)

// El byte de configuración requiere que los 4 bits altos sean el complemento
// de los 4 bits bajos. Esta macro lo construye correctamente.
#define DS2482_CFG_BYTE(cfg)  ((cfg) | ((~(cfg) & 0x0F) << 4))

esp_err_t ds2482_configure(ds2482_t *dev, uint8_t config);
// Detecta si el DS2482 se reinició o perdió la configuración y la reaplica
esp_err_t ds2482_vigilar(ds2482_t *dev, uint8_t config, bool *reaplicada);