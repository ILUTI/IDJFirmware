## Firmware for Cane Cage Identification

## Description
This project contains the firmware developed for the **ESP32-C6** microcontroller, designed to identify multiple **cane cages** connected to a **cane truck**. It uses a **DS2432** to read the unique addresses of several **DS2431** devices, enabling traceability and efficient management of the cages.

## Objective
To enable automatic identification of cane cages using 1-Wire technology, improving logistics and control in sugarcane transportation operations.

## Usage
Once the firmware is uploaded, the ESP32-C6 will begin scanning the connected DS2431 devices and report their unique addresses, allowing each cane cage to be identified.

## Diagnóstico por MQTT

`IDJ-XXXX` son los dos últimos bytes de la MAC del equipo, igual que en el nombre BLE.

### Tópicos que publica el equipo

| Tópico | Cuándo | Contenido |
|---|---|---|
| `GIO/IDJ` | cada ciclo (3 s) | Jaulas presentes. Con falla lleva `"error"`: `CORTO`, `LINEA_BAJA`, `BUS_CONFLICTO`, `ROM_CRC` o `DS2482_NO_DETECTADO`. Una jaula con la EEPROM dañada lleva su propio `"error":"EEPROM_CRC"`. |
| `GIO/DIAG/IDJ-XXXX` | cada 60 s y al pedirlo | Diagnóstico completo en JSON (ver abajo). |
| `GIO/LOG/IDJ-XXXX` | al pedirlo | Texto del log del ESP. |

### Comandos que recibe (payload de texto)

| Tópico | Payload | Efecto |
|---|---|---|
| `GIO/IDJ-XXXX/reset` | `RESET` | Reinicia el equipo. |
| `GIO/IDJ-XXXX/diag` | `DIAG` | Publica el DIAG en el siguiente ciclo. |
| | `TEST` | Prueba de margen: 50 escaneos con APU y 20 sin APU; el resultado sale en `prueba_margen`. Durante unos 30 s no se actualiza `GIO/IDJ`. |
| | `TEST_ESCLAVOS` | Prueba cada jaula conectada: la llama por su ROM y lee su memoria 20 veces. Solo lee. El resultado sale en `prueba_esclavos`. Mientras corre no se actualiza `GIO/IDJ`. |
| | `BASELINE` | Guarda en NVS la línea base (necesita 20 escaneos desde el arranque). Tomarla con el equipo sano, al instalarlo. |
| | `BASELINE_BORRAR` / `HISTORIAL_BORRAR` | Borran la línea base o el historial de fallas. |
| `GIO/IDJ-XXXX/log` | `DUMP` | Envía el log desde el arranque (últimos 4 KB). |
| | `PREV` | Envía lo que quedó del arranque anterior: lo previo a un reinicio, pánico o watchdog. No sobrevive a un corte de energía. |
| | `ON` / `OFF` | Log en vivo. Se apaga solo a los 15 min. |

Los comandos retenidos se ignoran, para que no se repitan en cada reconexión.

### Contenido de `GIO/DIAG/IDJ-XXXX`

- `esp32`: mismo formato que el GIO (uptime, `reset_reason`, `restart_cause`, memoria, firmware, RSSI), más los arranques, las desconexiones de Wi-Fi y las conexiones a MQTT.
- `ds2482`: errores de I2C, timeouts, reinicios del chip y veces que se reaplicó la configuración. Si el chip pierde el APU por un bajón de alimentación, se detecta y se corrige solo. Incluye los bits del último status (`ppd`, `sd`, `ll`, `rst`).
- `onewire`: escaneos buenos, vacíos y truncados por causa. Reintentos aun en escaneos buenos, que son la alerta temprana de un cable o conector que se degrada. Porcentajes sobre los últimos 100 escaneos y duración del escaneo. Resultados de la prueba de línea en reposo (LL y un slot de lectura). ROMs ajenas, duplicadas y fantasma. Detalle del último error: bit, jaulas encontradas y ROM mala. Falla en curso con la jaula sospechosa, que es la que se conectó hasta 2 min antes de que empezara la falla. Resultado de la verificación por ROM.
- `jaulas`: por jaula, conexiones y desconexiones, lecturas de EEPROM buenas, fallidas y con CRC malo, bits distintos en la doble lectura y si respondió a la verificación por ROM.
- `eventos`: últimos 24 eventos desde el arranque (conexiones, desconexiones, fallas, recuperaciones).
- `historial`: últimas 16 fallas guardadas en NVS, que sobreviven a reinicios. Cada una con el número de arranque y su uptime.
- `prueba_esclavos`: última prueba de las jaulas, o `null`. Por jaula, cuántas veces respondió, cuántas lecturas salieron iguales, los bits distintos y el estado de los datos (`programado`, `virgen`, `crc` o `sin_lectura`).
- `linea_base`, `prueba_margen` y `respuesta`, la respuesta al último comando.

Los tiempos `t_s` son segundos desde el arranque; `arranque` es el contador de arranques del equipo.

## License
This project is licensed under the MIT License. Property of ILU.
