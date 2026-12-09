#include "ds2482.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "string.h"

#define TAG "DS2482"

static i2c_port_t g_i2c_num;
static uint8_t g_i2c_addr;

#define DS2482_CMD_DEVICE_RESET   0xF0
#define DS2482_CMD_SET_READ_PTR   0xE1
#define DS2482_CMD_WRITE_BYTE     0xA5
#define DS2482_CMD_READ_BYTE      0x96
#define DS2482_CMD_1WIRE_RESET    0xB4
#define DS2482_CMD_1WIRE_SINGLE   0x87
#define DS2482_CMD_1WIRE_TRIPLET  0x78

#define DS2482_REG_STATUS         0xF0
#define DS2482_STATUS_BUSY        0x01
#define DS2482_STATUS_PPD         0x02
#define DS2482_STATUS_SD          0x04
#define DS2482_STATUS_LL          0x08
#define DS2482_STATUS_RST         0x10
#define DS2482_STATUS_SBR         0x20
#define DS2482_STATUS_TSB         0x40
#define DS2482_STATUS_DIR         0x80

#define DS2482_REG_CONFIG           0xC3
#define DS2482_CMD_1WIRE_SINGLE_BIT 0x87

// Contadores de diagnóstico: solo los modifica la tarea que usa el bus
static ds2482_stats_t s_stats;
static ds2482_busqueda_info_t s_busqueda;

const ds2482_stats_t *ds2482_stats(void) { return &s_stats; }
const ds2482_busqueda_info_t *ds2482_ultima_busqueda(void) { return &s_busqueda; }

// Transacciones I2C con el DS2482 contando los fallos
static esp_err_t i2c_wr(const uint8_t *buf, size_t len) {
    esp_err_t err = i2c_master_write_to_device(g_i2c_num, g_i2c_addr, buf, len,
                                               pdMS_TO_TICKS(100));
    if (err != ESP_OK) s_stats.i2c_errores++;
    return err;
}

static esp_err_t i2c_rd(uint8_t *buf, size_t len) {
    esp_err_t err = i2c_master_read_from_device(g_i2c_num, g_i2c_addr, buf, len,
                                                pdMS_TO_TICKS(100));
    if (err != ESP_OK) s_stats.i2c_errores++;
    return err;
}

esp_err_t ds2482_init(ds2482_t *dev, i2c_port_t i2c_num, uint8_t address) {
    dev->i2c_num = i2c_num;
    dev->address = address;
    g_i2c_num = i2c_num;
    g_i2c_addr = address;
    return ds2482_reset(dev);
}

esp_err_t ds2482_reset(ds2482_t *dev) {
    uint8_t cmd = DS2482_CMD_DEVICE_RESET;
    g_i2c_num = dev->i2c_num;
    g_i2c_addr = dev->address;
    s_stats.resets_chip++;
    return i2c_wr(&cmd, 1);
}

esp_err_t ds2482_set_read_pointer(uint8_t reg) {
    uint8_t cmd[2] = { DS2482_CMD_SET_READ_PTR, reg };
    return i2c_wr(cmd, 2);
}

esp_err_t ds2482_read_register(uint8_t *value) {
    return i2c_rd(value, 1);
}

// ─────────────────────────────────────────────────────────────────────────────
// CRC-8 Dallas/Maxim (poly X^8+X^5+X^4+1, forma LSB-first 0x8C)
// Se calcula sobre los bytes 0..6; el byte 7 de la ROM ES el CRC esperado.
// ─────────────────────────────────────────────────────────────────────────────
uint8_t ds2482_rom_crc8(const uint8_t *rom8) {
    uint8_t crc = 0;
    for (int i = 0; i < 7; i++) {
        uint8_t inbyte = rom8[i];
        for (int b = 0; b < 8; b++) {
            uint8_t mix = (crc ^ inbyte) & 0x01;
            crc >>= 1;
            if (mix) crc ^= 0x8C;
            inbyte >>= 1;
        }
    }
    return crc;
}

// Espera a que el DS2482 libere el bus 1-Wire.
// Retorna ESP_FAIL inmediatamente si I2C falla — no loopea con bus muerto.
esp_err_t ds2482_busy_wait() {
    int intentos = 0;
    while (true) {
        uint8_t status;
        esp_err_t err = ds2482_set_read_pointer(DS2482_REG_STATUS);
        if (err != ESP_OK) return err;
        err = ds2482_read_register(&status);
        if (err != ESP_OK) return err;
        if (!(status & DS2482_STATUS_BUSY)) return ESP_OK;
        vTaskDelay(pdMS_TO_TICKS(3));  // 3ms entre polls: reduce ruido I2C en bus capacitivo
        if (++intentos >= 200) {
            ESP_LOGE(TAG, "busy_wait timeout — bus 1-Wire bloqueado");
            s_stats.busy_timeouts++;
            return ESP_ERR_TIMEOUT;
        }
    }
}

esp_err_t ds2482_1wire_reset(bool *presence) {
    uint8_t cmd = DS2482_CMD_1WIRE_RESET;
    esp_err_t err;
    err = ds2482_busy_wait();
    if (err != ESP_OK) return err;
    err = i2c_wr(&cmd, 1);
    if (err != ESP_OK) return err;
    err = ds2482_busy_wait();
    if (err != ESP_OK) return err;

    // FIX: status inicializado y retornos I2C verificados. Antes, un NAK dejaba
    // *presence con basura de stack → escaneos fantasma o ausencias falsas.
    uint8_t status = 0;
    err = ds2482_set_read_pointer(DS2482_REG_STATUS);
    if (err != ESP_OK) return err;
    err = ds2482_read_register(&status);
    if (err != ESP_OK) return err;

    *presence = (status & DS2482_STATUS_PPD) != 0;
    s_stats.ultimo_status = status;
    s_stats.resets_1wire++;
    if (!*presence) s_stats.sin_presencia++;
    // SD: el DS2482 vio la línea en corto durante el reset (PPD no es válido)
    if (status & DS2482_STATUS_SD) s_stats.cortos++;
    // LL: nivel de la línea al leer el status, ya terminado el reset; en
    // reposo tiene que estar en alto
    if (!(status & DS2482_STATUS_LL)) s_stats.linea_baja_reset++;
    // Pausa post-reset: 8ms para 80m de cable (~4-8nF de capacitancia).
    // El APU maneja el recovery del slot, pero el bus necesita estabilizarse
    // antes de que el master empiece a enviar Match ROM.
    vTaskDelay(pdMS_TO_TICKS(8));
    return ESP_OK;
}

esp_err_t ds2482_write_byte(uint8_t byte) {
    uint8_t cmd[2] = { DS2482_CMD_WRITE_BYTE, byte };
    esp_err_t err = ds2482_busy_wait();
    if (err != ESP_OK) return err;
    return i2c_wr(cmd, 2);
}

#define DS2482_REG_DATA           0xE1  // registro de datos del DS2482

esp_err_t ds2482_read_byte(uint8_t *data) {
    uint8_t cmd = DS2482_CMD_READ_BYTE;
    esp_err_t err;
    err = ds2482_busy_wait();
    if (err != ESP_OK) return err;
    err = i2c_wr(&cmd, 1);
    if (err != ESP_OK) return err;
    err = ds2482_busy_wait();
    if (err != ESP_OK) return err;
    // Apuntar al registro de DATOS antes de leer — sin esto se lee status (0xF0)
    uint8_t set_ptr[2] = { DS2482_CMD_SET_READ_PTR, DS2482_REG_DATA };
    err = i2c_wr(set_ptr, 2);
    if (err != ESP_OK) return err;
    return i2c_rd(data, 1);
}

esp_err_t ds2482_1wire_triplet(uint8_t direction, uint8_t *status) {
    uint8_t cmd[2] = { DS2482_CMD_1WIRE_TRIPLET, (direction ? 0x80 : 0x00) };
    esp_err_t err;
    err = ds2482_busy_wait();
    if (err != ESP_OK) return err;
    err = i2c_wr(cmd, 2);
    if (err != ESP_OK) return err;
    err = ds2482_busy_wait();
    if (err != ESP_OK) return err;
    err = ds2482_set_read_pointer(DS2482_REG_STATUS);
    if (err != ESP_OK) return err;
    return ds2482_read_register(status);
}

esp_err_t ds2482_search_rom(uint64_t *rom_code) {
    *rom_code = 0;
    esp_err_t err;

    bool presence;
    err = ds2482_1wire_reset(&presence);
    if (err != ESP_OK) return err;
    if (!presence) {
        ESP_LOGW(TAG, "No 1-Wire device present");
        return ESP_ERR_NOT_FOUND;
    }

    err = ds2482_write_byte(0xF0);  // Search ROM
    if (err != ESP_OK) return err;

    for (int bit = 0; bit < 64; bit++) {
        uint8_t direction = 0;
        uint8_t status;
        err = ds2482_1wire_triplet(direction, &status);
        if (err != ESP_OK) return err;

        if ((status & DS2482_STATUS_SBR) && (status & DS2482_STATUS_TSB)) {
            ESP_LOGE(TAG, "ROM search conflict");
            return ESP_FAIL;
        }

        uint8_t bit_value = (status & DS2482_STATUS_DIR) ? 1 : 0;
        *rom_code |= ((uint64_t)bit_value << bit);
    }

    return ESP_OK;
}

esp_err_t ds2482_read_status(ds2482_t *dev, uint8_t *status) {
    g_i2c_num = dev->i2c_num;
    g_i2c_addr = dev->address;
    esp_err_t err = ds2482_set_read_pointer(DS2482_REG_STATUS);
    if (err != ESP_OK) return err;
    return ds2482_read_register(status);
}

// ─────────────────────────────────────────────────────────────────────────────
// Búsqueda completa de ROMs con validación CRC-8 y señalización de truncamiento
//
//   Retorna:
//     ESP_OK              → censo COMPLETO y confiable (usar roms[]/found)
//     ESP_ERR_NOT_FOUND   → bus vacío (sin presencia)
//     ESP_ERR_INVALID_STATE → escaneo TRUNCADO por ruido (censo NO confiable;
//                             el llamador debe conservar el estado previo y
//                             NO penalizar ausencias este ciclo)
//     otro esp_err_t      → fallo de I2C irrecuperable
// ─────────────────────────────────────────────────────────────────────────────
static esp_err_t search_rom_all(uint64_t *roms, size_t max_devices, size_t *found);

esp_err_t ds2482_search_rom_all(uint64_t *roms, size_t max_devices, size_t *found) {
    memset(&s_busqueda, 0, sizeof(s_busqueda));
    int64_t inicio = esp_timer_get_time();
    esp_err_t err = search_rom_all(roms, max_devices, found);
    s_busqueda.encontradas = *found;
    s_busqueda.duracion_ms = (uint32_t)((esp_timer_get_time() - inicio) / 1000);
    return err;
}

static esp_err_t search_rom_all(uint64_t *roms, size_t max_devices, size_t *found) {
    *found = 0;
    uint64_t last_rom = 0;
    int last_discrepancy = 0;
    int last_device_flag = 0;
    esp_err_t err;

    while (!last_device_flag && *found < max_devices) {
        uint64_t rom = 0;
        int current_discrepancy = 0;
        int bit_number = 1;
        bool conflict = false;

        // Hasta 3 intentos por dispositivo — bus largo/ruidoso puede necesitar
        // recuperación. Un CRC-8 malo también dispara un reintento aquí.
        for (int retry = 0; retry < 3; retry++) {
            rom = 0;
            current_discrepancy = 0;
            bit_number = 1;
            conflict = false;

            bool presence;
            err = ds2482_1wire_reset(&presence);
            if (err != ESP_OK) return err;
            if (!presence) {
                ESP_LOGW(TAG, "No hay dispositivos 1-Wire presentes");
                return ESP_ERR_NOT_FOUND;
            }

            err = ds2482_write_byte(0xF0); // Search ROM
            if (err != ESP_OK) return err;

            // Delay extra post-comando: con 80m de cable los esclavos necesitan
            // tiempo para decodificar 0xF0 y preparar su primer bit de salida.
            vTaskDelay(pdMS_TO_TICKS(20));

            for (int byte_idx = 0; byte_idx < 8; byte_idx++) {
                uint8_t byte_val = 0;

                for (int bit = 0; bit < 8; bit++, bit_number++) {
                    uint8_t search_direction;

                    if (bit_number < last_discrepancy) {
                        search_direction = (last_rom >> (bit_number - 1)) & 0x01;
                    } else if (bit_number == last_discrepancy) {
                        search_direction = 1;
                    } else {
                        search_direction = 0;
                    }

                    uint8_t status;
                    err = ds2482_1wire_triplet(search_direction, &status);
                    if (err != ESP_OK) return err;

                    uint8_t id_bit     = (status & DS2482_STATUS_SBR) ? 1 : 0;
                    uint8_t cmp_id_bit = (status & DS2482_STATUS_TSB) ? 1 : 0;
                    uint8_t branch_dir = (status & DS2482_STATUS_DIR) ? 1 : 0;

                    if (id_bit && cmp_id_bit) {
                        // (1,1): ningún esclavo respondió — bus inestable.
                        // 1-Wire reset (NO device reset) para limpiar el bus
                        // sin perder la configuración APU del DS2482.
                        ESP_LOGW(TAG, "Conflicto 1,1 en bit %d — reintento %d/3", bit_number, retry + 1);
                        bool dummy;
                        ds2482_1wire_reset(&dummy);
                        vTaskDelay(pdMS_TO_TICKS(50)); // 50ms: bus capacitivo se estabiliza
                        conflict = true;
                        s_busqueda.fallo = DS2482_FALLO_CONFLICTO;
                        s_busqueda.reintentos_conflicto++;
                        s_busqueda.bit_conflicto = bit_number;
                        break;
                    }

                    if (!id_bit && !cmp_id_bit && search_direction == 0) {
                        current_discrepancy = bit_number;
                    }

                    byte_val |= (branch_dir << bit);
                }

                if (conflict) break;
                rom |= ((uint64_t)byte_val << (byte_idx * 8));
            }

            // Validación CRC-8 de la ROM completa. Con 1k y ruido de campo un
            // bit corrupto durante los triplets es realista; sin este chequeo
            // una ROM basura entraría a last_rom y descarrilaría el resto del
            // recorrido del árbol (fantasmas + esclavos perdidos/duplicados).
            if (!conflict) {
                uint8_t rb[8];
                for (int i = 0; i < 8; i++) rb[i] = (uint8_t)((rom >> (i * 8)) & 0xFF);
                if (ds2482_rom_crc8(rb) != rb[7]) {
                    ESP_LOGW(TAG, "CRC-8 ROM inválido (0x%016llX) — reintento %d/3",
                             (unsigned long long)rom, retry + 1);
                    bool dummy;
                    ds2482_1wire_reset(&dummy);
                    vTaskDelay(pdMS_TO_TICKS(50));
                    conflict = true;   // reusa la ruta de reintento
                    s_busqueda.fallo = DS2482_FALLO_ROM_CRC;
                    s_busqueda.reintentos_crc++;
                    s_busqueda.rom_mala = rom;
                    // NO se actualiza last_rom/last_discrepancy con una ROM mala
                }
            }

            if (!conflict) {
                // Los reintentos quedan contados aunque al final saliera bien
                s_busqueda.fallo = DS2482_FALLO_NINGUNO;
                break; // búsqueda de este dispositivo exitosa
            }
        }

        if (conflict) {
            // 3 reintentos agotados. El censo quedó INCOMPLETO: no es confiable.
            // Se retorna un estado propio para que el llamador NO evicte esclavos
            // reales que quedaron sin descubrir.
            ESP_LOGW(TAG, "Escaneo truncado tras 3 reintentos (found=%d)", (int)*found);
            return ESP_ERR_INVALID_STATE;
        } else {
            roms[*found] = rom;
            (*found)++;

            if (current_discrepancy == 0) {
                last_device_flag = 1;
            } else {
                last_discrepancy = current_discrepancy;
                last_rom = rom;
            }
        }
    }

    return ESP_OK;
}

// Comando Write Configuration del DS2482
#define DS2482_CMD_WRITE_CONFIG  0xD2

esp_err_t ds2482_configure(ds2482_t *dev, uint8_t config) {
    // Construir el byte de configuración con complemento en nibble alto
    uint8_t config_byte = DS2482_CFG_BYTE(config);

    uint8_t buf[2] = { DS2482_CMD_WRITE_CONFIG, config_byte };

    g_i2c_num = dev->i2c_num;
    g_i2c_addr = dev->address;
    esp_err_t err = i2c_wr(buf, sizeof(buf));

    if (err != ESP_OK) {
        ESP_LOGE("DS2482", "Error escribiendo configuración: %s", esp_err_to_name(err));
        return err;
    }

    // Leer de vuelta el registro de configuración para verificar
    // El DS2482 devuelve solo los 4 bits bajos si la escritura fue exitosa
    uint8_t readback = 0;
    err = ds2482_read_register(&readback);
    if (err != ESP_OK) return err;

    if ((readback & 0x0F) != (config & 0x0F)) {
        ESP_LOGE("DS2482", "Configuración rechazada por DS2482. Byte enviado: 0x%02X, recibido: 0x%02X",
                 config_byte, readback);
        return ESP_ERR_INVALID_RESPONSE;
    }

    ESP_LOGI("DS2482", "Configuración aplicada: APU=%d SPU=%d 1WS=%d",
             (config & DS2482_CFG_APU) ? 1 : 0,
             (config & DS2482_CFG_SPU) ? 1 : 0,
             (config & DS2482_CFG_1WS) ? 1 : 0);

    return ESP_OK;
}

// ─────────────────────────────────────────────────────────────────────────────
// Verify ROM (Maxim AN187): búsqueda dirigida que sigue el camino de una sola
// ROM. Si el esclavo está en el bus el recorrido completa sus 64 bits; si no,
// en algún bit nadie responde (1,1) o el bus fuerza el otro valor.
// Funciona aunque la búsqueda completa esté fallando por otro esclavo.
// ─────────────────────────────────────────────────────────────────────────────
esp_err_t ds2482_verificar_rom(uint64_t rom, int *bit_fallo) {
    *bit_fallo = 0;
    bool presence = false;
    esp_err_t err = ds2482_1wire_reset(&presence);
    if (err != ESP_OK) return err;
    if (!presence) return ESP_ERR_NOT_FOUND;

    err = ds2482_write_byte(0xF0); // Search ROM
    if (err != ESP_OK) return err;
    vTaskDelay(pdMS_TO_TICKS(20)); // mismo margen que la búsqueda completa

    for (int bit = 1; bit <= 64; bit++) {
        uint8_t dir = (rom >> (bit - 1)) & 0x01;
        uint8_t status;
        err = ds2482_1wire_triplet(dir, &status);
        if (err != ESP_OK) return err;
        bool id_bit  = (status & DS2482_STATUS_SBR) != 0;
        bool cmp_bit = (status & DS2482_STATUS_TSB) != 0;
        uint8_t tomado = (status & DS2482_STATUS_DIR) ? 1 : 0;
        if ((id_bit && cmp_bit) || tomado != dir) {
            *bit_fallo = bit;
            return ESP_ERR_NOT_FOUND;
        }
    }
    return ESP_OK;
}

// 1-Wire Single Bit: escribe un bit; con bit=1 es un slot de lectura y
// *leido trae lo que había en la línea
esp_err_t ds2482_1wire_bit(uint8_t bit, uint8_t *leido) {
    uint8_t cmd[2] = { DS2482_CMD_1WIRE_SINGLE_BIT, bit ? 0x80 : 0x00 };
    esp_err_t err = ds2482_busy_wait();
    if (err != ESP_OK) return err;
    err = i2c_wr(cmd, 2);
    if (err != ESP_OK) return err;
    err = ds2482_busy_wait();
    if (err != ESP_OK) return err;
    uint8_t status = 0;
    err = ds2482_set_read_pointer(DS2482_REG_STATUS);
    if (err != ESP_OK) return err;
    err = ds2482_read_register(&status);
    if (err != ESP_OK) return err;
    if (leido) *leido = (status & DS2482_STATUS_SBR) ? 1 : 0;
    return ESP_OK;
}

// ─────────────────────────────────────────────────────────────────────────────
// Línea en reposo: el bit LL del status (nivel de la línea sin comunicar) y
// un slot de lectura tras un reset, cuando los esclavos esperan un comando
// ROM y no manejan la línea. Las dos tienen que dar 1; un 0 es una línea
// tirada a GND (corto, esclavo dañado o mala referencia de tierra).
// ─────────────────────────────────────────────────────────────────────────────
esp_err_t ds2482_linea_en_reposo(bool *ll_alto, bool *slot_alto) {
    uint8_t status = 0;
    esp_err_t err = ds2482_busy_wait();
    if (err != ESP_OK) return err;
    err = ds2482_set_read_pointer(DS2482_REG_STATUS);
    if (err != ESP_OK) return err;
    err = ds2482_read_register(&status);
    if (err != ESP_OK) return err;
    *ll_alto = (status & DS2482_STATUS_LL) != 0;

    bool presence = false;
    err = ds2482_1wire_reset(&presence);
    if (err != ESP_OK) return err;
    uint8_t bit = 1;
    err = ds2482_1wire_bit(1, &bit);
    if (err != ESP_OK) return err;
    *slot_alto = bit != 0;

    s_stats.pruebas_reposo++;
    if (!*ll_alto)   s_stats.reposo_ll_bajo++;
    if (!*slot_alto) s_stats.reposo_slot_bajo++;
    return ESP_OK;
}

// ─────────────────────────────────────────────────────────────────────────────
// Vigilancia del DS2482: un bajón de alimentación lo reinicia y pierde la
// configuración (APU apagado), con lo que el bus largo empieza a fallar sin
// causa aparente. RST=1 en el status o un registro de configuración distinto
// indican que pasó; se vuelve a aplicar la configuración.
// ─────────────────────────────────────────────────────────────────────────────
esp_err_t ds2482_vigilar(ds2482_t *dev, uint8_t config, bool *reaplicada) {
    *reaplicada = false;
    esp_err_t err = ds2482_busy_wait();
    if (err != ESP_OK) return err;

    uint8_t status = 0;
    err = ds2482_set_read_pointer(DS2482_REG_STATUS);
    if (err != ESP_OK) return err;
    err = ds2482_read_register(&status);
    if (err != ESP_OK) return err;

    uint8_t cfg_leida = 0;
    err = ds2482_set_read_pointer(DS2482_REG_CONFIG);
    if (err != ESP_OK) return err;
    err = ds2482_read_register(&cfg_leida);
    if (err != ESP_OK) return err;

    bool reiniciado = (status & DS2482_STATUS_RST) != 0;
    bool cfg_mala   = (cfg_leida & 0x0F) != (config & 0x0F);
    if (!reiniciado && !cfg_mala) return ESP_OK;

    ESP_LOGW(TAG, "DS2482 perdió la configuración (RST=%d cfg=0x%02X) — reaplicando",
             reiniciado ? 1 : 0, cfg_leida);
    if (reiniciado) s_stats.chip_reiniciado++;
    s_stats.config_reaplicada++;
    *reaplicada = true;
    return ds2482_configure(dev, config);
}
