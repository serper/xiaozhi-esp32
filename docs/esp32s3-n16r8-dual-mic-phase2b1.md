# ESP32-S3 DualMic — fase 2B.1: primer flasheo y arranque

Fecha: 2026-11-17. **Primer flasheo correcto; aceptación de fase pendiente.**
El S3 arrancó sin excepciones durante la captura y reprodujo un aviso de voz
claro, confirmado por el usuario. La pantalla permanece apagada según su
observación. El firmware requiere aprovisionamiento Wi-Fi, por lo que todavía
no ha inicializado el AFE ni permite probar Alexa o conversación Xiaozhi.

Se detuvieron las pruebas en ese punto. No se cambiaron parámetros, no se
recompiló el firmware y no hubo un segundo flasheo.

## Alcance y estado inicial

- Único dispositivo autorizado y utilizado: `/dev/ttyACM0`.
- Worktree: `<repo>/.worktrees/spuc-s3`.
- Rama: `dev/esp32s3-n16r8-dual-inmp441-aec`, inicialmente limpia, HEAD `6d3e602`.
- Firmware: implementación `b787a9b`, informe de fase 2A `6d3e602`.
- SDK existente: `$IDF_PATH`, ESP-IDF 6.0.3;
  `esptool` 5.4.0.

Se leyó íntegramente el [informe de fase 2A](esp32s3-n16r8-dual-mic-phase2a.md).
Los 15 artefactos/metadatos y las 45 huellas de fuentes del manifiesto de esa
fase coincidieron antes de operar. No se reconstruyeron ni modificaron.

El puerto no era visible dentro del sandbox, pero sí en la ejecución autorizada
fuera de él, con acceso de lectura/escritura. `fuser` no encontró procesos
utilizándolo antes de identificar, antes de flashear ni después de cerrar el
monitor. No se abrió ningún otro puerto serie.

## Identificación del dispositivo

| Dato | Resultado observado |
| --- | --- |
| Chip | ESP32-S3 QFN56, revisión v0.2, Chip ID de imagen/seguridad 9 |
| Características | Wi-Fi, Bluetooth LE, Dual Core + LP Core, 240 MHz |
| MAC estación | `<MAC_ESP32>` |
| Cristal | 40 MHz |
| PSRAM identificada | Embedded PSRAM 8 MB, `AP_3v3` |
| Flash | 16 MB; manufacturer `68`, device `4018`; aplicación detecta chip `boya` |
| Flash por eFuse | Quad, 3,3 V |
| Secure Boot / cifrado flash | Ambos desactivados; no se modificaron eFuses |
| Adaptador USB | VID:PID `1a86:55d3`, `USB Single Serial`, serie `<USB_SERIAL>` |

La combinación S3/flash 16 MB/PSRAM 8 MB coincide con el hardware previsto.
El texto de identificación no permite leer por sí solo la etiqueta comercial
completa del módulo WROOM-1-N16R8. La MAC también coincidió en la sesión de
escritura, y se comprobó que la serie USB no había cambiado antes de escribir.

## Respaldo e integridad

Respaldo completo de flash realizado antes de escribir:

- Archivo: `tmp/phase2b1-evidence/flash-before.bin`.
- Tamaño: **16.777.216 bytes**, desde `0x0`.
- Duración comunicada por `esptool`: **240,6 s**, a 921600 baudios.
- Permisos del archivo: **0600**; excluido de Git.
- SHA-256: `e216cb7e104eca31e9ada8f59999512638e09f2de7522431825c4f44d77b2a59`.

El binario combinado validado ocupa **9.603.124 bytes**, termina en `0x928834`
y cabe en los 16 MiB. Sus cinco segmentos coinciden byte a byte con los
archivos y offsets de `build/flasher_args.json`; también se decodificó la tabla
de particiones generada y se validó la imagen de aplicación como ESP32-S3.

| Artefacto | SHA-256 |
| --- | --- |
| `build/merged-binary.bin` | `fc91aa833ae5250a6adfb0cf6add82af0c6edaa62f4be172d135cf5f9e791795` |
| `build/xiaozhi.bin` | `744321fd265746f557afc9e7fa50e1770a974d210f05316b631379b0c2dfdea6` |
| `build/generated_assets.bin` | `9b702a0e87b6bb587b8cad2d990847e6c3a65d6f2a285c2f2eb23a1b4a558dee` |
| `build/bootloader/bootloader.bin` | `e6a3a865642c92b69c648a0c8345810cbf6292cf3cc3a9d1673fedf818f17a8d` |
| `build/partition_table/partition-table.bin` | `4811619cacae08ef2e0e71b7220c6033a346ca5da7ca179082408c963ef530b5` |

El detalle completo de hashes está en `preflight.json` y en el manifiesto de
fase 2A. Se volvieron a comprobar antes de escribir y al terminar esta fase.

## Comandos ejecutados y escritura

Desde el worktree, con las operaciones serie ejecutadas fuera del sandbox:

```sh
source $IDF_PATH/export.sh
python -m esptool --chip esp32s3 image-info build/xiaozhi.bin
python "$IDF_PATH/components/partition_table/gen_esp32part.py" \
    build/partition_table/partition-table.bin
python -m esptool --port /dev/ttyACM0 --baud 115200 --after no-reset chip-id
python -m esptool --chip esp32s3 --port /dev/ttyACM0 --baud 115200 \
    --after no-reset flash-id
python -m esptool --chip esp32s3 --port /dev/ttyACM0 --baud 115200 \
    --after no-reset get-security-info
umask 077
python -m esptool --chip esp32s3 --port /dev/ttyACM0 --baud 921600 \
    --after no-reset read-flash 0x0 0x1000000 \
    tmp/phase2b1-evidence/flash-before.bin
cd build
python -m esptool --chip esp32s3 --port /dev/ttyACM0 --baud 921600 \
    --after no-reset write-flash @flash_args
cd ..
python tmp/phase2b1-evidence/capture_boot.py 90
```

Se emplearon los segmentos generados por ESP-IDF, sin invocar un build implícito:

| Offset | Archivo | Bytes |
| --- | --- | ---: |
| `0x0` | `bootloader/bootloader.bin` | 16.528 |
| `0x8000` | `partition_table/partition-table.bin` | 3.072 |
| `0xd000` | `ota_data_initial.bin` | 8.192 |
| `0x20000` | `xiaozhi.bin` | 2.596.640 |
| `0x800000` | `generated_assets.bin` | 1.214.516 |

Parámetros de escritura: DIO, 80 MHz, 16 MB. Esto evita escribir todos los
huecos del binario combinado; no se escribió directamente la partición NVS
actual de `0x9000` a `0xcfff`. La aplicación sí creó sus propios datos y guardó
calibración RF durante el arranque, según el log.

La sesión de escritura duró unos **39 s**, terminó con código **0** y verificó
el hash de **los cinco segmentos**. No se ejecutó `erase-flash` como operación
independiente. Se mantuvo el chip en bootloader hasta abrir el monitor y sólo
entonces se realizó el reset normal por RTS, con la secuencia de `esptool`.

## Captura de arranque y resultados

Captura UART0 a 115200 abierta antes del reset, durante **72,084 s**. Se cerró
al detener las pruebas por el aprovisionamiento pendiente. Se conservan tanto
los bytes originales como la decodificación UTF-8. Hubo una sola cabecera ROM,
sin excepción, backtrace, watchdog ni reinicio inesperado observados.

`CONFIG_BOOTLOADER_LOG_LEVEL_NONE=y`: el firmware no imprime el diagnóstico
detallado del segundo bootloader. Sí se capturó desde `ESP-ROM`, el reset y la
carga de segmentos hasta los mensajes de aplicación; no se cambió esa opción.

| Comprobación | Resultado |
| --- | --- |
| Identidad / flash | S3 rev. 0.2 y flash 16 MB confirmados por `esptool` |
| PSRAM | Inicialización octal correcta, 80 MHz, 8.388.608 bytes añadidos al heap |
| Firmware | Xiaozhi 2.6.0, SKU personalizado; SHA ELF impreso `9dd2e6897...`, consistente con la imagen validada |
| I²S0 TX / MAX98357A | Inicializado; aviso de configuración oído por el usuario con voz clara |
| I²S1 RX | Configuración de canal completada sin error; captura de los dos micros todavía no probada |
| Declaración de codec | Log `MMR 16kHz`, RX32 estéreo, TX16 en slots de 32 bits, DMA 4 × 160 |
| AFE real / SE / fetch mono | **Pendiente**: el motor no se inicializa mientras permanece en `wifi_configuring` |
| Assets / modelo | Model loader carga `srmodels`; Alexa está en los assets validados, pero no se ha inicializado ni probado WakeNet |
| ST7789 / PWM | API de inicialización completada y objetivo de brillo 75 % registrado; **pantalla apagada según el usuario** |
| Wi-Fi | Hotspot `Xiaozhi-XXXX`, portal `http://192.168.4.1`; necesita credenciales introducidas personalmente |
| Protocolo / conversación | No iniciados; pendientes de Wi-Fi y posible vinculación Xiaozhi |
| Contadores de captura / AFE | No se emitieron: no hubo captura ni motor AFE activos |
| DMA / estabilidad | Sin errores registrados en esta ventana; no valida captura ni AEC bajo carga |

Extractos del log:

```text
I (76) esp_psram: Found 8MB PSRAM device
I (79) esp_psram: Speed: 80MHz
I (278) SpucS3: PSRAM detected: 8388608 bytes (expected 8 MiB)
I (468) LcdDisplay: Turning display on
I (488) Backlight: Set brightness to 75
I (548) SpucAudio: MMR 16kHz; RX32 stereo -> PCM16; TX16 dual slots/32bit; DMA=4 x 160; reference=160 ms; capture staging=10ms; delay=0 us
I (648) MODEL_LOADER: Successfully load srmodels
I (2308) StateMachine: State: starting -> wifi_configuring
I (2378) WifiConfigurationAp: Access Point started with SSID Xiaozhi-XXXX
I (2418) AudioService: Resampling audio from 24000 to 16000
I (62678) SystemInfo: free sram: 165695 minimal sram: 57820
```

Después de inicializar placa/audio se registraron 219.135 B de SRAM libre y
117.608 B de mínimo. Durante el hotspot, el último dato fue 165.695 B libres y
57.820 B de mínimo. Son medidas de esta ejecución sin AFE; no demuestran el
margen disponible cuando se activen captura, procesamiento y conexión segura.

## Anomalías y punto de parada

1. **Pantalla apagada.** La observación humana impide darla por validada. El log
   sólo acredita llamadas software: GPIO10, PWM no invertido a 25 kHz y objetivo
   de 75 %. No se han medido alimentación, PWM ni señales SPI. La causa no está
   identificada. Revisar alimentación del módulo, masa común, conexión BLK y su
   polaridad efectiva antes de proponer cambios de firmware o de cableado.
2. **Aprovisionamiento pendiente.** `SsidManager` indica que no existe el namespace
   `wifi`; se abrió el portal normal. El estado desactiva voz y wake-word, por
   lo que no hay evidencia todavía de SE, geometría AFE real, Alexa ni micrófonos.
   No se introdujeron credenciales ni se intentó vincular el equipo en nombre
   del usuario.
3. **Calibración RF inicial ausente.** El driver informó datos `0xffffffff`, hizo
   calibración completa y los guardó. Después inició el hotspot sin error; no
   hubo excepción asociada.
4. **Emojis `robot_2` y `gear` ausentes.** Avisos de assets; el código tiene
   fallback para el primero. No son prueba de la causa de la pantalla apagada.

El log «storage free size 22080 KB» corresponde a páginas libres del espacio
de mapeo MMU en `Assets::FindPartition`, no a capacidad física de flash. La
flash física de 16 MB se comprobó independientemente con `flash-id`.

No se ejecutaron órdenes MCP, cambios de automatizaciones, calibración del
retardo AEC ni pruebas prolongadas. No hubo modificaciones de código C/C++,
configuraciones de compilación ni un segundo flasheo.

## Evidencias y continuación

Directorio local ignorado: `tmp/phase2b1-evidence/` en el worktree S3.

- Identificación: `chip-id.log`, `flash-id.log`, `security-info.log`, `serial-device.json`.
- Integridad: `preflight.json`, `merged-map.json`, `image-info.log`, `partitions-decoded.csv`.
- Respaldo: `flash-before.bin`, `backup.json`, `backup.log`.
- Escritura: `flash.log`, `flash-session.json`, `commands.txt`.
- Arranque: [log serie completo](../tmp/phase2b1-evidence/boot-serial.log),
  `boot-serial.raw`, `boot-capture.json`, `boot-analysis.json`.
- Observación humana: `human-observations.json`.
- Protección del Waveshare: `waveshare-before.json`, `waveshare-after.json`, estados Git.

Los cuatro hashes protegidos del Waveshare siguen iguales y su modificación
local de `config.json` permanece intacta. Su rama, configuración y build no se
han modificado. Los artefactos S3 también siguen coincidiendo con fase 2A.
El monitor está cerrado y el puerto quedó libre; el S3 permanece ejecutando el
firmware instalado en modo de configuración Wi-Fi.

Siguiente paso: el usuario introduce personalmente Wi-Fi mediante el hotspot
indicado. Después se debe capturar la activación de red/AFE y cualquier solicitud
de vinculación, sin un nuevo flasheo. En paralelo, diagnosticar físicamente la
pantalla y contrastar BLK/PWM antes de decidir una corrección. Sólo cuando se
verifiquen pantalla, AFE, Alexa y conversación se podrá declarar completada la
fase 2B.1. Los cambios de funcionalidad que requieran reflasheo necesitan una
nueva autorización.
