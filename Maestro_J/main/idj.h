// Tipos compartidos entre main.c y diag_idj.c
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define MAX_DEVICES 20

typedef enum {
    VERIF_SIN_PROBAR = 0,
    VERIF_RESPONDE,
    VERIF_NO_RESPONDE,
} verificacion_t;

typedef struct {
    uint64_t rom;
    char     rom_str[17];
    char     unidad[12];
    bool     asignado;
    uint8_t  ausencias;
    bool     presente;
    bool     crc_error;   // última lectura de EEPROM con CRC-16 inválido

    // Diagnóstico (desde el arranque, no se guarda en NVS)
    uint32_t veces_visto;          // escaneos en que apareció
    uint32_t conexiones;
    uint32_t desconexiones;
    uint32_t t_conexion_s;         // uptime de la última conexión
    uint32_t t_desconexion_s;
    uint32_t eeprom_ok;
    uint32_t eeprom_fallos;        // sin respuesta tras los reintentos
    uint32_t eeprom_crc;
    uint32_t lecturas_comparadas;  // dobles lecturas hechas
    uint32_t bits_distintos;       // bits que no coincidieron, acumulado
    verificacion_t verificacion;   // resultado de la última verificación por ROM
    uint8_t  verif_bit;            // bit donde falló, si no respondió
} dispositivo_t;
