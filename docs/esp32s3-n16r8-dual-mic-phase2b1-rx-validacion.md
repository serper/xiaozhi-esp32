# Fase 2B.1-R — instalación y validación RX

Fecha: 2026-11-17. **Instalación correcta y conversación confirmada; continuidad
RX no validada por pérdidas durante conversación.** Se detuvieron las pruebas
sin cambiar código, recompilar ni repetir la instalación.

## Comprobaciones automáticas previas

Se revisaron los informes 2A, primer arranque y diagnóstico. Se operó desde
`.worktrees/spuc-s3`, rama `dev/esp32s3-n16r8-dual-inmp441-aec`, con los cambios
locales ya documentados y ESP-IDF 6.0.3. No se modificaron fuentes ni esos cambios.
Los hashes de configuración Waveshare, sdkconfig, lock y metadatos de su build
coinciden con los protegidos en el diagnóstico, antes y después de esta fase.

La variante normal coincide íntegramente con
`tmp/phase2b1-diagnostico-evidence/normal-artifacts/sha256.json`:

| Artefacto | SHA-256 |
| --- | --- |
| Combinado, sólo comprobado | `04f6c925b28792871bca33749e8130ae67419a2290cae3f941f7937dc82faadf` |
| Aplicación instalada, 2.598.160 B | `99f5afe7ca5f794ae46327c0fd59c69f627e52d7bb2c0c54de2ba14468d9c558` |
| Tabla de particiones | `4811619cacae08ef2e0e71b7220c6033a346ca5da7ca179082408c963ef530b5` |

Se comprobaron también bootloader, assets, OTA inicial, ELF/map y metadatos
contra el mismo manifiesto. El respaldo anterior existe, ocupa 16.777.216 B y
su SHA-256 coincide: `e216cb7e104eca31e9ada8f59999512638e09f2de7522431825c4f44d77b2a59`.
No se repitió el respaldo completo.

## Identidad real y escritura

El puerto sólo era visible fuera del sandbox. Antes de operar estaba libre.
USB `1a86:55d3`, serie `<USB_SERIAL>`; ESP32-S3 QFN56 revisión v0.2,
MAC `<MAC_ESP32>`, flash 16 MB (manufacturer 68, device 4018),
PSRAM integrada 8 MB AP_3v3. Coinciden con el primer flasheo.

Se leyeron 4.096 B desde `0x8000` y se compararon los bytes de la tabla con
la compilación: coincidencia exacta. Sólo se escribió **la aplicación en
`0x20000`**, con los ajustes DIO/80 MHz/16 MB del manifiesto generado:

```sh
source $IDF_PATH/export.sh
python -m esptool --chip esp32s3 --port /dev/ttyACM0 --after no-reset flash-id
python -m esptool --chip esp32s3 --port /dev/ttyACM0 --after no-reset \
  read-flash 0x8000 0x1000 tmp/phase2b1-rx-evidence/partitions-device.bin
python -m esptool --chip esp32s3 --port /dev/ttyACM0 --baud 921600 \
  --after no-reset write-flash --flash-mode dio --flash-size 16MB \
  --flash-freq 80m 0x20000 build/xiaozhi.bin
python -m esptool --chip esp32s3 --port /dev/ttyACM0 --after no-reset \
  verify-flash 0x20000 build/xiaozhi.bin
python tmp/phase2b1-rx-evidence/capture_boot.py 180
```

Una única escritura, salida 0, hash verificado por el flasher y verificación
posterior independiente correcta. No se usó el combinado, ni erase-flash,
ni se escribieron bootloader, tabla, assets, NVS o datos OTA. El borrado de
sectores efectuado por write-flash quedó entre `0x20000` y `0x29afff`, dentro
del slot de aplicación. No hubo reintentos de escritura.

## Mediciones del dispositivo

Se abrió UART a 115200 antes de pulsar EN mediante el puente serie. Captura
desde el reinicio: 18:41:26–18:44:02 UTC, 156,13 s, 18.739 bytes originales.
Hay timestamps UTC por bloque recibido y offsets en el archivo raw, además
de los tiempos de ejecución impresos por IDF. Se cerró el monitor y se comprobó
que el puerto quedó libre. El firmware permanece ejecutándose.

- Aplicación 2.6.0; SHA ELF de arranque `74404f3b1...`, correspondiente al ELF
  normal completo `74404f3b15b656aa9c33aa87b1baa2a40246760774304523f1fd3e0f6df13e8a`.
- PSRAM detectada: 8.388.608 B; pool de 8.192 KiB añadido. Flash 16 MB
  confirmada por esptool. La memoria PSRAM libre no se imprime en este log;
  no se confunde el tamaño detectado con memoria libre.
- Códec RX32 estéreo/TX16, DMA 4 × 160, MMR a 16 kHz. La asignación I²S1 RX
  e I²S0 TX corresponde al binario validado; no hay un log separado por host.
- AFE solicita MMR, dos micros, una referencia, SE y AEC; geometría real
  feed `1024 × 3`, fetch `512 × 1`; modelo `wn9_alexa`, SE(BSS) disponible.
  El pipeline solicitado incluye AEC; su eficacia acústica no se valida aquí.
- Wi-Fi recuperada sin aprovisionamiento; MQTT conectado y activación
  completada. Partición ejecutada `ota_0`.
- Sin excepción, watchdog ni reinicio inesperado en la captura.
- SRAM libre en espera: unos 146.059 B; al final 145.479 B, mínimo 36.696 B.

### Continuidad RX observada

| Tiempo desde boot, ms | Bloques | drop | gap | bad / timeout | enable |
| ---: | ---: | ---: | ---: | --- | --- |
| 20.508 | 1.067 | 1 | 1 | 0 / 0 | 1/0 |
| 25.508 | 1.567 | 1 | 1 | 0 / 0 | 1/0 |
| 100.508 | 9.067 | 1 | 1 | 0 / 0 | 1/0 |
| 105.508 | 9.567 | 1 | 1 | 0 / 0 | 1/0 |
| 115.508 | 10.567 | 48 | 14 | 0 / 0 | 1/0 |
| 125.508 | 11.567 | 81 | 47 | 0 / 0 | 1/0 |
| 135.508 | 12.566 | 101 | 64 | 0 / 0 | 1/0 |
| 145.508 | 13.567 | 101 | 64 | 0 / 0 | 1/0 |

Siempre `req=480`, `dma_bytes=1280`, `qmax=4`, `reason=0`; errores de
transferencia cero. Una activación de entrada, ninguna desactivación:
**desaparecieron los reinicios periódicos de 110–130 ms**. En espera el contador
avanza unos 500 bloques/5 s y la pérdida inicial permanece estable.

Durante conversación aumenta la pérdida de nuestra cola y aparecen saltos de
secuencia. Máximos acumulados: intervalo del consumidor 404.859 µs, espera
17.129 µs, lectura 17.335 µs, intervalo DMA 10.064 µs. Los informes periódicos
aparecen a intervalos de 5 o 10 s, no siempre exactamente cada cinco segundos.
No se puede atribuir cada pérdida a un estado concreto a partir de agregados
de 10 s; sí se demuestra crecimiento durante la conversación y estabilización
al regresar a idle. Por ello **no se acepta continuidad en listening**.

## Conversación y observación humana

El log registra Alexa a 108.728 ms, conexión, listening, saludo TTS y regreso
a listening. El servidor reconoce «¡Hola!» y después «¿Qué hora es eso?»;
responde «Déjame consultar la hora actual...» y da la hora. Reconoce «Adiós»,
responde y vuelve a idle a 133.028 ms. Esto prueba uplink de voz posterior
al saludo; no sólo detección WakeNet.

El usuario confirmó: «La conversación ha funcionado, le he pedido la hora y
me la ha dado. La pantalla está iluminada pero no muestra nada». La reproducción
audible y el estado del panel son observaciones humanas, no inferencias del log.
No se completó otra sesión independiente: se detuvieron las pruebas por el
crecimiento de drop/gap. No se ejecutaron herramientas de Home Assistant.

## Diagnóstico pendiente y siguiente paso

La captura DMA conserva su cadencia y no tiene geometría inválida ni timeouts;
el consumidor llega a quedar unos 405 ms sin volver a leer. Esto orienta a
bloqueo o falta de planificación aguas abajo del códec, pero **no demuestra**
si ocurre dentro de Feed AFE, esperando un lock o por otra tarea. La cola
acotada se recupera sin reiniciar y permite conversar, aunque pierde PCM.

El siguiente diagnóstico debe medir por separado tiempo de `ReadAudioData`,
`audio_engine_->Feed`, espera de mutex y feed ESP-SR, con contadores acotados
y sin UART en tareas de audio. Correlacionar esos máximos con estados y cambios
de control AFE; no aumentar buffers/timeouts como sustituto del diagnóstico.
Esto requiere autorización posterior para cambios y compilación; no se hizo
durante esta instalación. AEC acústico y ST7789 siguen pendientes por separado.

## Evidencias y límites

Directorio ignorado por Git y con permisos privados:
`tmp/phase2b1-rx-evidence/`. Incluye identidad, tabla real, comandos, flash y
verificación, `boot-serial.raw`, texto decodificado, `timestamps.jsonl`,
`boot-capture.json`, `counters.json`, observación humana e índice SHA-256.
`WRITE_ATTEMPTED` registra la única instalación. No hubo cambios de código,
recompilación, segundo flasheo, push ni merge; Waveshare permanece intacto.

**Resultado:** arranque y conversación correctos; reinicios RX corregidos;
continuidad estricta no superada por pérdidas de bloques durante conversación.
