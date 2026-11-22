# ESP32-S3 N16R8 DualMic + AEC + ST7789 — fase 2A

Fecha: 2026-11-17. Implementación y compilación completadas; sin flasheo ni
validación física. Base: [informe de fase 1](esp32s3-n16r8-dual-mic-phase1.md).

## Resultado y aislamiento

La placa `spuc-s3-n16r8-dualmic-st7789` compila con ESP-IDF 6.0.3, español,
WakeNet `wn9_alexa`, captura estéreo INMP441 y referencia de reproducción MMR.
Se generan aplicación, assets, bootloader, particiones y binario combinado.
El binario de assets contiene el identificador `wn9_alexa`.

| Elemento | Resultado |
| --- | --- |
| Repositorio | `serper/xiaozhi-esp32`; upstream `78/xiaozhi-esp32` |
| Base de esta fase | `ce68067`, incluye el informe de fase 1 |
| Rama | `dev/esp32s3-n16r8-dual-inmp441-aec` |
| Commit de implementación | `b787a9ba2afc1bd27de2d9de50cd062a8ae48593` |
| Worktree S3 | `<repo>/.worktrees/spuc-s3` |
| Checkout Waveshare | `<repo>`, detached en `ce68067` para liberar la rama al worktree |

La rama y sus commits previos se conservaron. El checkout Waveshare mantiene
exactamente su modificación local en `config.json`. Los SHA-256 de ese archivo,
su `sdkconfig`, `dependencies.lock` y `build/project_description.json` coinciden
con los registrados antes de esta fase. No se comparten los directorios de
componentes administrados ni de build. El directorio `.worktrees/` se excluyó
localmente mediante `.git/info/exclude`, sin cambiar `.gitignore` del proyecto.

No se han modificado fuentes de otras placas, referencias `main`/`upstream`,
credenciales ni dispositivos. No se ha ejecutado flash, push, merge ni rebase.
Los mensajes «To flash, run» de ESP-IDF son instrucciones impresas por el build;
no se ejecutaron esos comandos. `merge-bin` sólo creó un archivo local.

## Archivos y decisiones de implementación

| Archivos | Cambio |
| --- | --- |
| `main/boards/custom/spuc-s3-n16r8-dualmic-st7789/config.json` | Identidad propia, target S3 y AEC local por defecto |
| `…/config.h` | GPIO definitivos, 16 kHz, ST7789 240 × 240 a 20 MHz y retardo de referencia inicial cero |
| `…/spuc_s3_board.cc` | `WifiBoard`, SPI2 dedicado sin CS, panel y PWM; una fábrica `DECLARE_BOARD` |
| `…/audio_stream.h` | Conversión/saturación, volumen e historial temporal acotado de referencia |
| `…/dual_mic_i2s_audio_codec.{h,cc}` | RX estéreo real, salida mono duplicada, referencia de DMA, parciales, errores y diagnóstico |
| `…/README.md` | Cableado, contrato de audio, presupuestos y límites de sincronización |
| `main/Kconfig.projbuild` | Selección de placa ordenada y capacidad `USE_DEVICE_AEC` |
| `main/CMakeLists.txt` | Directorio de placa, fuentes UI de 16 px y emojis estáticos de 32 px |
| `main/audio/audio_codec.h` | Sobrecarga opcional de salida con generación, señal de cancelación y limpieza en la tarea de salida |
| `main/audio/audio_service.cc` | Generaciones también para audio ya retirado de cola; limpieza al cancelar en idle; prueba mono con cualquier número de canales |
| `main/audio/engines/afe_audio_engine.cc` | Solicitud explícita de SE para varios micros y comprobación de geometría/salida mono |
| `main/audio/README.md` | Contrato de cancelación y enlace a esta placa |
| `scripts/tests/test_spuc_dualmic.py` | Selección real de placa y codec real con I²S/reloj simulados |
| `scripts/tests/test_audio_output_cancel.py` | Métodos reales del servicio: carreras de cancelación y extracción mono M/MR/MMR |

El codec permanece en el directorio de placa y sólo se compila cuando se
selecciona ésta. No se reemplazaron codecs globales, controladores, ESP-SR,
`AudioService`, Opus ni protocolos. Las nuevas funciones virtuales del codec
tienen implementaciones compatibles con los codecs anteriores.

### Captura, reproducción y referencia

RX I²S1 usa GPIO18/7/17, Philips estéreo, palabras/slots de 32 bits. Conserva
L/R por separado, convierte `raw >> 16` y entrega exactamente `M0,M1,R` PCM16.
No se mezclan los micrófonos. TX I²S0 usa GPIO14/15/16, PCM16 mono con volumen
lineal limitado a 0–100, duplicado en L/R físicos con slots de 32 bits.
La salida lógica sigue siendo mono y el protocolo conserva sus frecuencias y
tramas; el servicio existente convierte las respuestas a los 16 kHz del codec.

Se refinó el diseño de fase 1 para obtener referencia **después de la transmisión
DMA**, en lugar de mantener una reserva especulativa antes de cada escritura.
La callback `on_sent` copia 160 muestras mono desde el descriptor completado
antes del auto-clear de IDF. Es una copia fija de 320 B sin heap, AFE ni esperas
de tarea. Se justifica copiar en ISR porque el puntero DMA deja de representar
esas muestras al salir de la callback. Esto evita publicar bytes no escritos y
representa también los silencios que realmente transmite DMA.

Un historial circular de 16 bloques (160 ms) usa timestamps EOF; las callbacks
RX mantienen una cola fija de metadatos. Se retiene un bloque de micrófonos
durante 10 ms para dar margen a la callback TX. La referencia se busca por tiempo,
redondeando al sample más cercano; los huecos se rellenan con cero y se cuentan.
El wrap normal del historial se cuenta por separado de las solicitudes sin
cobertura y del overflow RX. No existe crecimiento de cola ilimitado.

Las lecturas/escrituras conservan offsets en bytes ante parciales, con intentos
I²S de 20 ms y deadline de bloque de 60 ms. Una captura incompleta se descarta y
reinicia RX en su tarea. Un TX fallido/incompleto limpia los descriptores para
no reutilizar palabras parciales. No hay asignaciones de buffers por bloque ni
un mutex global retenido durante I/O.

Reset/stop invalidan la generación de salida sin esperar. `AudioOutputTask`
rechaza audio obsoleto y ejecuta la limpieza, incluso con la cola vacía: detiene
TX, precarga silencio en los cuatro descriptores, borra referencia y reactiva
TX. El cancelado puede conservar una cola física breve hasta que retorne la
escritura en curso; no se afirma cancelación instantánea.

TX mantiene relojes y silencios durante el idle lógico para disponer de un
timeline continuo. Es un coste de consumo deliberado y pendiente de medir.
RX mantiene la gestión de activación del servicio. Las tareas y transiciones
de conversación siguen siendo las de Xiaozhi.

### AFE y pantalla

Configuración solicitada: `MMR`, `AFE_TYPE_FD`, `AFE_MODE_LOW_COST`,
`AEC_MODE_FD_LOW_COST`, NLP `VERYAGGR`, VAD, WakeNet y preferencia PSRAM; NS y
AGC siguen desactivados. Para más de un micro se solicita `se_init=true` y se
desactiva la fijación de salida al primer micro. Tras `afe_config_check` se
rechaza cualquier geometría incompatible o pérdida de SE. Después de crear el
AFE se verifica feed de tres canales, tamaños positivos y fetch mono.

Los valores **reales de ejecución** de feed/fetch y la efectividad de SE/AEC aún
no se han observado: requieren arrancar el dispositivo. Se imprimen parámetros
comprobados y pipeline al inicializar. No se cambió a AFE SR ni se promete
beamforming o mejora acústica por el hecho de aceptar MMR.

ST7789: SPI2 a 20 MHz, modo 0, RGB565, 240 × 240, CS no utilizado, GPIO8/9/12/13
y PWM GPIO10. Inicio con RGB, inversión activada, offsets cero y sin espejos ni
rotación. Se usa la UI clásica existente con emojis estáticos; no se activan
GIF, táctil ni un refresco completo periódico adicional. No se asumen botones,
cámara, batería o LED.

## Compilación reproducible y artefactos

Desde el worktree S3:

```sh
cd <repo>/.worktrees/spuc-s3
source $IDF_PATH/export.sh
idf.py --version
python scripts/build.py custom/spuc-s3-n16r8-dualmic-st7789 \
    --name spuc-s3-n16r8-dualmic-st7789 --language es-ES \
    --wake-word wn9_alexa --build-options-json '{"aec_mode":"device"}'
idf.py size
```

ESP-IDF 6.0.3, CMake 4.0.3, Ninja 1.12.1, Python 3.14.4 y toolchain Xtensa GCC
15.2.0 (`esp-15.2.0_20251204`). El SDK existente no se modificó. Se resolvieron
las dependencias S3 en el worktree: ESP-SR 2.4.7, audio codec 2.5.0, audio effects
1.3.0~1, codec dev 1.6.2, LVGL 9.5.0 y LVGL port 2.9.0.

Configuración generada comprobada: S3 a 240 MHz, flash 16 MB, PSRAM octal a
80 MHz, AFE, AEC local, español y `SR_WN_WN9_ALEXA=y`; AEC de servidor e ISR
I²S IRAM-safe desactivados. Los argumentos generados de empaquetado usan DIO a
80 MHz; se conservan en `build/flash_args`, sin alterar los defaults del proyecto.
La detección física de 8 MiB de PSRAM se registra al arrancar y está pendiente.

| Artefacto | Bytes | Ubicación / límite |
| --- | ---: | --- |
| Aplicación | 2.596.640 | `build/xiaozhi.bin`, offset `0x20000` |
| Slot OTA | 4.128.768 | Cada slot de `partitions/v2/16m.csv`; quedan 1.532.128 B (37 %) |
| Assets, incluye Alexa | 1.214.516 | `build/generated_assets.bin`, offset `0x800000`, partición 8.388.608 B |
| Bootloader | 16.528 | `build/bootloader/bootloader.bin`, offset `0x0` |
| Tabla de particiones | 3.072 | `build/partition_table/partition-table.bin`, offset `0x8000` |
| Combinado | 9.603.124 | `build/merged-binary.bin`; llega al final de los assets y no rellena toda la flash |

Se conservan también `xiaozhi.elf`, `xiaozhi.map`, datos OTA iniciales,
`flasher_args.json`, `project_description.json`, `compile_commands.json`,
`sdkconfig` y el lock S3. El manifiesto
[`tmp/phase2a-evidence/artifacts.json`](../tmp/phase2a-evidence/artifacts.json)
vincula fuentes/commit/SDK/dependencias con tamaños y SHA-256 de artefactos y
metadatos. Logs y copias de configuración están en ese mismo directorio,
ignorado por Git. Se retienen los binarios en el `build/` propio del worktree.

El análisis de símbolos encontró exactamente un `create_board()` y el objeto
estático del codec ocupa 9.944 B. `idf.py size` informa DIRAM estática de
147.021 B sobre 341.760 B (43,02 %), con 194.739 B restantes en el mapa. **No es
heap libre medido**: faltan asignaciones de tareas, Wi-Fi, modelos, AFE y UI.

DMA estimado por configuración: RX 5.120 B y TX 2.560 B, más descriptores/colas.
El historial contiene 5.120 B PCM y 128 B de timestamps. Los buffers de trabajo
y demás metadatos están incluidos en el objeto estático anterior. El máximo
frame estático observado en las nuevas fuentes de placa es 256 B; el límite
del proyecto de 1.536 B por función permanece activo.

| Tarea existente | Stack configurado | Prioridad | Afinidad |
| --- | ---: | ---: | --- |
| `audio_input` | 6.144 B | 8 | Core 0 |
| `audio_output` | 4.096 B | 4 | Sin fijar |
| `opus_codec` | 24.576 B | 2 | Sin fijar |
| `audio_afe` | 4.096 B, en PSRAM | 3 | Sin fijar |

Las tareas internas de ESP-SR conservan sus defaults; no se infieren sus costes
a partir del enlace. Heap mínimo, PSRAM libre, stack high-water marks, CPU y
latencias percentiles siguen pendientes de ejecución física. La lectura por
bloques de 10 ms y staging de 10 ms no eliminan la trama Opus de 60 ms ni los
retardos del AFE y la red.

## Verificación

| Comprobación | Resultado |
| --- | --- |
| Build canónico S3 personalizado | Correcto; empaquetado completo con español/Alexa/AEC local |
| Build `xmini/c3 --name xmini-c3` | Correcto, en `tmp/validation-c3`; Lite/OLED/Wi-Fi |
| Build `espressif/esp32-p4-function-ev-board --name esp32-p4-function-ev-board` | Correcto, en `tmp/validation-p4`; P4/AFE/red con coprocesador |
| Suite host | 185 tests, cero fallos, cero errores, cinco omisiones; última ejecución completa 67,055 s |
| Codec específico | 15 escenarios: conversión/signo/saturación/volumen, MMR/L-R, silencio sin referencia, parciales, errores, timeouts, overflow, wrap y cancelación/generaciones |
| Servicio | Código real para extracción mono de 1/2/3 canales, reset después del pop, reset durante escritura y limpieza con cola vacía |
| Sanitizadores de pruebas específicas | UBSan activo; prueba de cámara existente con ASan/UBSan pasó fuera de la restricción ptrace |
| Formato y diferencias | clang-format 20 en todos los C/C++ tocados y `git diff --check` correctos |
| Protección Waveshare | Hashes y cambio local previo conservados |

Los builds compilan tanto WebSocket como MQTT/UDP; no hubo cambios de contrato.
No se han verificado sus reconexiones ni comportamiento de audio en hardware.
El C3 excluye el motor AFE por diseño. Las fuentes comunes que usa y las fuentes
AFE de la copia P4 coinciden con las verificadas para el S3.

Para las pruebas se extrajeron paquetes Ubuntu GCC/C++15, libc y cabeceras a
`/tmp/spuc-host-tools`, con wrappers de compilación nativa, sin instalar como
root. Sudo requería autenticación; no era necesario cambiar el sistema. En una
máquina con herramientas nativas instaladas basta el comando estándar:

```sh
source $IDF_PATH/export.sh
PATH=/tmp/spuc-host-tools/bin:$PATH python -m unittest discover -s scripts/tests -v
```

Las cinco omisiones son clases/pruebas que requieren cJSON/mbedTLS, cJSON,
OpenSSL o numpy/Pillow/packaging (dos pruebas). No se desactivaron sanitizadores
ni se cambiaron pruebas preexistentes para ocultar fallos. La falta de C++ y
cabeceras C de fase 1 quedó resuelta con el toolchain temporal. LeakSanitizer
falló inicialmente bajo ptrace del sandbox y pasó fuera de esa restricción.

No hubo avisos C/C++ `warning:` en los tres logs finales. Persisten avisos
preexistentes: falta de tags locales del SDK, selección ambigua de
T-CameraPlus-S3 al listar, opciones nano-libc/calendario LVGL no visibles y un
primer pase de configuración con `Missing kconfig option`. El mecanismo normal
de reintento del build resolvió este último sin modificar dependencias ni
generados manualmente. Los logs completos se conservan como evidencia.

## Límites y fase 2B

La fase 2A cumple sus criterios de implementación, compilación y artefactos.
No se ha probado que el AEC converja, que la alineación sea correcta o que los
dos micrófonos mejoren el reconocimiento. Los timestamps de ISR incluyen jitter
y no sustituyen medidas en la línea I²S ni grabaciones. La opción de retardo
inicial cero es una hipótesis de arranque, no una calibración.

La fase 2B necesita autorización independiente para flashear y deberá:

1. Verificar hashes, alimentación, identificación N16R8, L/R opuestos y módulo
   BLK; guardar cualquier firmware/configuración previa antes de instalar.
2. Confirmar flash/PSRAM detectadas, geometría AFE real, SE, fetch mono y modelo
   Alexa en los logs. Detener la validación si falla una de las comprobaciones.
3. Grabar ambos micros por separado, revisar signo, canales, RMS/picos/clipping,
   y probar playback mono y patrones de pantalla/PWM.
4. Registrar PCM de reproducción y eco; estimar retardo por correlación y ajustar
   `AUDIO_REFERENCE_DELAY_US`. Medir jitter y deriva de los dos buses, errores,
   huecos de referencia y duración de la limpieza de DMA tras interrupciones.
5. Comparar AEC on/off y M/MM/MMR, sólo eco/voz/doble habla y varios volúmenes;
   medir ERLE sólo en intervalos de eco y comprobar preservación de voz.
6. Probar Alexa durante playback, VAD, interrupción, audio tras cancelación,
   reconexiones WebSocket/MQTT-UDP y recuperación de aprovisionamiento sin botón.
7. Medir CPU por núcleo/tarea, heap interno/DMA/PSRAM, stacks y latencias
   p50/p95/p99 bajo UI y Wi-Fi; realizar prueba prolongada y ciclos de reconexión.
   Evaluar también el consumo con TX silencioso continuo.

No se incluye una autorización implícita de instalación ni se ha modificado la
integración MCP de Home Assistant. Snapcast y Wyoming permanecen fuera del alcance.
