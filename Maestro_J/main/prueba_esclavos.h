// Prueba de esclavos: cada jaula se llama por su ROM y se lee su memoria
// varias veces. Solo lee: no cambia lo que la jaula tiene grabado.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "ds2482.h"

#define PRUEBA_ESCLAVO_VECES  20

typedef enum {
    ESCLAVO_SIN_LECTURA = 0,   // ninguna lectura se completó
    ESCLAVO_VIRGEN,            // sin programar
    ESCLAVO_PROGRAMADO,        // datos con CRC-16 correcto
    ESCLAVO_CRC,               // programado, con los datos dañados
} esclavo_datos_t;

typedef struct {
    uint64_t rom;
    uint8_t  responde;         // veces que contestó a su ROM
    uint8_t  lecturas_ok;      // lecturas iguales a la más repetida
    uint16_t bits_distintos;   // bits que no coincidieron con ella, sumados
    esclavo_datos_t datos;     // qué dice la lectura más repetida
} prueba_esclavo_t;

void prueba_esclavo_correr(ds2482_t *ds2482, uint64_t rom, prueba_esclavo_t *r);
const char *esclavo_datos_nombre(esclavo_datos_t d);
