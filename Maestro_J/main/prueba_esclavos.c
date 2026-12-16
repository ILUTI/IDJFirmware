#include <stdbool.h>
#include <string.h>
#include "esp_task_wdt.h"
#include "ds2431.h"
#include "prueba_esclavos.h"

const char *esclavo_datos_nombre(esclavo_datos_t d)
{
    switch (d) {
    case ESCLAVO_VIRGEN:     return "virgen";
    case ESCLAVO_PROGRAMADO: return "programado";
    case ESCLAVO_CRC:        return "crc";
    default:                 return "sin_lectura";
    }
}

static esclavo_datos_t clasificar(const uint8_t *buf)
{
    if (buf[0] != DS2431_MAGIC_BYTE0 || buf[1] != DS2431_MAGIC_BYTE1)
        return ESCLAVO_VIRGEN;
    uint16_t leido = (uint16_t)(buf[DS2431_ADDR_CRC16] | (buf[DS2431_ADDR_CRC16 + 1] << 8));
    return leido == ds2431_crc16(buf, DS2431_CRC_DATA_LEN) ? ESCLAVO_PROGRAMADO : ESCLAVO_CRC;
}

void prueba_esclavo_correr(ds2482_t *ds2482, uint64_t rom, prueba_esclavo_t *r)
{
    // Estático: son 480 bytes y solo lo usa la tarea principal
    static uint8_t lecturas[PRUEBA_ESCLAVO_VECES][DS2431_EEPROM_BUF_LEN];
    size_t n = 0;
    memset(r, 0, sizeof(*r));
    r->rom = rom;

    for (int i = 0; i < PRUEBA_ESCLAVO_VECES; i++) {
        esp_task_wdt_reset();
        // Read Memory no avisa si nadie contesta (llegan puros 1): solo se lee
        // después de que la jaula contestó a su ROM
        int bit = 0;
        if (ds2482_verificar_rom(rom, &bit) != ESP_OK) continue;
        r->responde++;
        ds2431_t esclavo = { .rom_code = rom };
        if (ds2431_read_memory(ds2482, &esclavo, 0x00, lecturas[n], DS2431_EEPROM_BUF_LEN) == ESP_OK)
            n++;
    }
    if (n == 0) return;

    // La lectura más repetida es la buena; las demás son errores de lectura
    size_t mejor = 0, iguales_mejor = 0;
    for (size_t i = 0; i < n; i++) {
        size_t iguales = 0;
        for (size_t j = 0; j < n; j++)
            if (memcmp(lecturas[i], lecturas[j], DS2431_EEPROM_BUF_LEN) == 0) iguales++;
        if (iguales > iguales_mejor) { mejor = i; iguales_mejor = iguales; }
    }
    r->lecturas_ok = (uint8_t)iguales_mejor;
    for (size_t i = 0; i < n; i++)
        for (size_t k = 0; k < DS2431_EEPROM_BUF_LEN; k++)
            r->bits_distintos += __builtin_popcount((unsigned)(lecturas[i][k] ^ lecturas[mejor][k]));
    r->datos = clasificar(lecturas[mejor]);
}
