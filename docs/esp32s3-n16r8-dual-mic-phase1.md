# ESP32-S3 N16R8: estudio de integración de dos INMP441, AEC y ST7789

Fecha: 2026-11-17. Primera fase: inspección, diseño y preparación del desarrollo.
No se ha implementado todavía la nueva placa ni se ha generado un firmware para ella.

## Decisión propuesta

Crear una placa independiente `spuc-s3-n16r8-dualmic-st7789`, con un codec pequeño
derivado de `AudioCodec` que capture estéreo y entregue PCM intercalado `MMR`.
Mantener `AudioService`, el único `AfeAudioEngine`, Opus y los protocolos de Xiaozhi.
La referencia `R` será el PCM mono realmente enviado al MAX98357A después del
volumen y de cualquier conversión de frecuencia, asociado a su posición en DMA.

El AFE actual ya construye `MMR` cuando el codec declara tres canales y referencia.
Esto evita ampliar su interfaz para transportar una referencia por separado.
La calidad AEC y el aprovechamiento efectivo del segundo micrófono en el modo FD
siguen pendientes de medición; aceptar tres canales no demuestra esos resultados.

## 1. Estado del repositorio y aislamiento

| Elemento | Resultado inspeccionado |
| --- | --- |
| Repositorio | `origin`: `https://github.com/78/xiaozhi-esp32.git` |
| Rama inicial | `main` |
| Commit de partida | `aaf1eb7798cabee87a0c6a0649aabf4d17e9e383` |
| Versión declarada | `PROJECT_VER=2.6.0`; descripción Git inicial `v2.6.0-3-gaaf1eb7-dirty` |
| Rama creada y activa | `dev/esp32s3-n16r8-dual-inmp441-aec`, desde el mismo commit |
| Configuración activa | `esp32p4`, Waveshare ESP32-P4 Wi-Fi 6 Touch LCD 3.5, flash de 16 MB |
| Build preexistente | `build/project_description.json`: ESP32-P4, IDF en `~/.espressif/release-v6.0/esp-idf` |
| Lock preexistente | `dependencies.lock`: target `esp32p4`, IDF 6.0.3 |

Existía una modificación local en
`main/boards/waveshare/esp32-p4-wifi6-touch-lcd-3.5/config.json`:
añadía `ESP_HOSTED_MEMPOOL_PREFER_SPIRAM`, estilo WeChat y `USE_AUDIO_PROCESSOR`
al primer build. Se conserva íntegra, sin incluirla en el trabajo de esta fase.
Cambiar de rama conserva ese cambio sin confirmar; no convierte su contenido en
parte del commit base de la nueva rama.

No se han modificado fuentes de firmware, otras placas, `sdkconfig`, el lock ni
el build de Waveshare. No se ha ejecutado flash, push ni merge.

## 2. Arquitectura y puntos de extensión

| Capa | Archivos y contrato relevante |
| --- | --- |
| Selección de placa | `config.json` → `scripts/build.py` → `main/Kconfig.projbuild` → `main/CMakeLists.txt` → directorio de placa |
| Placa y red | `main/boards/common/board.h`, `wifi_board.*`: `GetAudioCodec()`, `GetDisplay()`, `GetBacklight()`; una sola fábrica `DECLARE_BOARD` |
| Codec | `main/audio/audio_codec.{h,cc}`: `Read/Write`, `InputData/OutputData`, frecuencias, número de canales y `input_reference()` |
| I²S directo actual | `main/audio/codecs/no_audio_codec.{h,cc}`: `NoAudioCodecSimplex` usa TX I²S0 y RX I²S1 con relojes separados, pero captura mono |
| Referencia software existente | `main/boards/espressif/esp32-s3-box-lite/box_audio_codec_lite.{h,cc}`: inserta referencia en `Read()`; admite dos micrófonos mediante parámetro explícito |
| Servicio de audio | `main/audio/audio_service.{h,cc}`: lectura única de bloques de 10 ms, conversión de frecuencia, tareas de salida y Opus, colas acotadas |
| Motor AFE | `main/audio/engines/afe_audio_engine.{h,cc}`: formato construido desde el codec, una instancia compartida para WakeNet/VAD/AEC y tarea de fetch propia |
| Panel SPI | `main/boards/bread-compact-wifi-lcd/compact_wifi_board_lcd.cc`: inicialización con `esp_lcd_new_panel_st7789()`; `config.h` contiene variantes 240 × 240 |
| UI y retroiluminación | `main/display/lcd_display.{h,cc}`: `SpiLcdDisplay`; `main/boards/common/backlight.*`: `PwmBacklight` |
| Estados y conversación | `main/application.*`, `main/device_state_machine.*`: activar escucha/AEC y gestionar interrupciones mediante las interfaces actuales |

`main/CMakeLists.txt` incorpora mediante glob los `.c/.cc` del directorio de placa
seleccionado. Un codec propio dentro del nuevo directorio se compila únicamente
con esta placa. No hace falta añadirlo a la lista global de codecs ni exponer
pines a módulos centrales. Cámara, batería, LED y táctil pueden quedar ausentes.

### Límites concretos encontrados

- `NoAudioCodecSimplex` no acepta hoy dos micrófonos ni genera referencia. Cambiar
  sólo sus pines o `input_reference_` produciría una declaración falsa de canales.
- `NoAudioCodec::Read()` convierte con desplazamiento de 12 bits y saturación;
  SPuCAssistant usa 16 bits. Copiar la ruta actual sin verificar niveles puede
  introducir clipping. Sus `Read/Write` también reservan vectores por llamada.
- `AudioCodec::InputData()` considera éxito cualquier lectura positiva y no
  reduce el vector ante lecturas parciales. El nuevo codec deberá completar el
  bloque solicitado o devolver fallo, sin publicar muestras incompletas.
- El modo de prueba de audio de `AudioService::AudioInputTask()` extrae el primer
  canal sólo cuando `input_channels()==2`. Con `MMR` enviaría tres canales al
  codificador mono. Debe generalizarse a `>1` antes de habilitar esa prueba.
- `USE_DEVICE_AEC` tiene una lista explícita de placas admitidas en Kconfig. La
  nueva identidad debe añadirse: declarar referencia no habilita esta opción.
- `scripts/build.py` deriva la opción semántica `aec_mode` de esa lista. No se
  necesita modificar el script para una placa convencional bien registrada.

El AFE usa `AFE_TYPE_FD`, `AFE_MODE_LOW_COST`, `AEC_MODE_FD_LOW_COST`, NLP
`VERYAGGR`, VAD y memoria preferentemente en PSRAM; desactiva NS y AGC.
Activa AEC durante wake-word cuando existe referencia y durante procesamiento
de voz si está solicitado el AEC local. La reproducción y las transiciones de
escucha deben conservar ese comportamiento.

## 3. Comparación con SPuCAssistant

Referencia consultada mediante el conector GitHub, rama `master`, commit fijado
[`20926ee98ec2189bb19a58cd198fa8ba2c1b1ae7`](https://github.com/serper/SPuCAssistant/commit/20926ee98ec2189bb19a58cd198fa8ba2c1b1ae7).
La validación física de SPuCAssistant es la indicada por el usuario; esta fase
verifica el código, no reproduce aquella prueba.

| Aspecto | SPuCAssistant inspeccionado | Xiaozhi / integración propuesta |
| --- | --- | --- |
| SDK y ESP-SR | Lock: IDF 5.5.4, ESP-SR 2.4.0 | IDF mínimo 6.0.1; lock actual 6.0.3 y ESP-SR 2.4.7. No trasladar SDK ni lock antiguos |
| Captura | `audio_hal_read_mics(int16_t*, frames)`, estéreo a 16 kHz | `Read(int16_t*, samples)`: cuenta valores PCM, incluidos todos los canales; 160 frames MMR son 480 valores |
| RX físico | I²S1 Philips, estéreo, datos y slots de 32 bits, `raw >> 16` | Mantener geometría validada y conversión inicial; verificar orden L/R, amplitud y signo |
| Reproducción | I²S0, PCM estéreo de 16 bits en slots de 32 bits; frecuencia variable | Mantener salida lógica mono de Xiaozhi; duplicar mono en L/R físicos para evitar dependencia del selector del MAX98357A |
| Referencia | Hook del PCM final de salida; estéreo a mono y resample a 16 kHz | Tomarla en `Write()` después del volumen; salida inicial fija a 16 kHz evita otro resampler de referencia |
| Alimentación AFE | Anillos de micros, referencia y salida; forma `M0,M1,R` | Construir el mismo intercalado en el codec y usar el feed/fetch ya existentes |
| AFE | `AFE_TYPE_SR`, modo efectivo `LOW_COST`; `se_init`, AEC, VAD y WakeNet activados | Conservar inicialmente `FD`; comprobar configuración efectiva, dos micros y geometría de entrada/salida |
| Concurrencia | Anillos acotados con protección y contadores | Un productor TX y consumidor RX de referencia; memoria preasignada y sincronización breve |
| Instrumentación | Underflows, overflows, errores fetch, volumen y ocupación | Reutilizar el enfoque de contadores, añadiendo retardo, CPU y memoria; sin trasladar la arquitectura de aplicación |

Fuentes de esa comparación:
[`audio_hal.c`](https://github.com/serper/SPuCAssistant/blob/20926ee98ec2189bb19a58cd198fa8ba2c1b1ae7/components/audio_hal/audio_hal.c),
[`audio_hal.h`](https://github.com/serper/SPuCAssistant/blob/20926ee98ec2189bb19a58cd198fa8ba2c1b1ae7/components/audio_hal/include/audio_hal.h),
[`esp_sr_afe.c`](https://github.com/serper/SPuCAssistant/blob/20926ee98ec2189bb19a58cd198fa8ba2c1b1ae7/components/esp_sr_afe/esp_sr_afe.c),
[`board.h`](https://github.com/serper/SPuCAssistant/blob/20926ee98ec2189bb19a58cd198fa8ba2c1b1ae7/components/board/include/board.h) y
[`dependencies.lock`](https://github.com/serper/SPuCAssistant/blob/20926ee98ec2189bb19a58cd198fa8ba2c1b1ae7/dependencies.lock).

Precauciones al reutilizar ideas:

- El hook de referencia se ejecuta **antes** de `i2s_channel_write()`. El código
  no demuestra alineación con el instante físico de salida ni corrige la
  referencia según los bytes efectivamente escritos. Es un patrón de captura
  útil, pero no una prueba de sincronización AEC.
- El log de SPuCAssistant anuncia `HIGH_PERF`, aunque la inicialización usa
  `AFE_MODE_LOW_COST`: para comparar hay que usar la configuración efectiva.
- Su placa inicializa una tira LED en GPIO8, que aquí corresponde a MOSI.
  No copiar `board_init()` ni activar ese periférico.
- Box Lite es otra referencia conceptual de Xiaozhi, pero sus posiciones de
  lectura/escritura software no tienen protección concurrente y desplazan
  memoria. No reutilizar literalmente ese búfer.

La [documentación oficial AFE](https://docs.espressif.com/projects/esp-sr/en/latest/esp32s3/audio_front_end/README.html)
define entrada intercalada PCM16 a 16 kHz, `M` para micrófono y `R` para playback.
Para los detalles de la versión instalada se han leído además las cabeceras
locales de ESP-SR 2.4.7. `esp_afe_config.h` advierte que desactivar SE/BSS puede
dejar únicamente el primer micrófono. No se debe prometer beamforming ni sumar
los micros manualmente: registrar el pipeline FD real y comparar M, MM y MMR.

## 4. Diseño mínimo de la nueva placa

### Identidad, hardware y configuración

Directorio propuesto: `main/boards/custom/spuc-s3-n16r8-dualmic-st7789/`.
Tipo y nombre de firmware: `spuc-s3-n16r8-dualmic-st7789`.
Símbolo: `BOARD_TYPE_SPUC_S3_N16R8_DUALMIC_ST7789`, dependiente de `IDF_TARGET_ESP32S3`.
La fábrica será única y la clase derivará de `WifiBoard`.

| Función | GPIO / decisión |
| --- | --- |
| INMP441 RX I²S1 | BCLK 18, WS 7, DIN 17; slots L y R separados |
| MAX98357A TX I²S0 | BCLK 14, WS 15, DOUT 16; fuente mono duplicada en slots L/R |
| ST7789 SPI dedicado | MOSI 8, CLK 9, DC 12, RST 13, CS `GPIO_NUM_NC` |
| Retroiluminación | GPIO10 mediante `PwmBacklight`; comprobar polaridad y conexión del módulo |
| Memoria | Flash 16 MB, PSRAM octal 8 MB; verificar detección al arrancar |
| Audio inicial | RX y TX a 16 kHz; salida lógica mono; entrada lógica de tres canales MMR |
| Funciones no especificadas | Sin cámara, táctil ni LED; no asumir botón conectado |

Usar los defaults existentes del S3 (PSRAM octal a 80 MHz, CPU 240 MHz) y la tabla
`partitions/v2/16m.csv`, que ya es el default aplicable. Sólo añadir overrides
que realmente sean necesarios y comprobar los valores finales. Esta tabla tiene
dos slots OTA de `0x3f0000` y 8 MiB de assets. Los modelos deben seguir el empaquetado
de assets de Xiaozhi; no crear una partición `model` sólo porque la usa el ejemplo
de SPuCAssistant. `AudioService` acepta la lista cargada desde assets.

La alimentación de pantalla a 5 V se toma como dato del módulo validado. Mantener
las señales GPIO a nivel de 3,3 V y confirmar el circuito de BLK antes de tratarlo
como una entrada PWM; no deducir el esquema eléctrico únicamente de su etiqueta.
Faltan por confirmar L/R físico, selector de salida del amplificador, offsets,
rotación, inversión y orden RGB/BGR del panel, y botón de aprovisionamiento.

### Codec y referencia

Implementar `dual_mic_i2s_audio_codec.{h,cc}` en el nuevo directorio. Es una
adaptación del contrato existente, no un reemplazo del HAL o del servicio de audio.
Mantenerla local hasta que exista una segunda placa que justifique promoverla.

1. Crear TX I²S0 y RX I²S1 independientes; recibir estéreo real de 32 bits y
   convertir a PCM16 con buffers reutilizables. No compartir un mutex durante
   operaciones bloqueantes de captura y reproducción.
2. Declarar `input_channels_=3`, `input_reference_=true`, salida lógica mono.
   Entregar exactamente `[M0(n), M1(n), R(n)]`; `R` nunca es el segundo INMP441.
3. Aplicar volumen y saturación una sola vez en TX. Capturar esa misma señal
   como referencia, sin modificar el vector original que pertenece al servicio.
4. Preasignar un anillo de referencia acotado con secuencias de frames y una
   relación explícita entre frames enviados, aceptados por el driver y completados
   por DMA. Las callbacks DMA sólo actualizan contadores/notificaciones; ninguna
   asignación ni operación AFE en ISR.
5. Publicar la referencia de cada bloque pequeño en el mismo orden que TX, con
   reserva/confirmación para distinguir muestras pendientes de las aceptadas.
   Una escritura parcial o fallida debe cancelar o invalidar lo no transmitido.
   RX no espera a TX para formar un bloque; usa silencio y cuenta la falta de
   referencia cuando corresponda. Calibrar el desfase RX/TX/DMA con correlación.
6. Al no reproducir, `R=0` es normal. Distinguir silencio esperado de un underflow
   durante playback. Limpiar referencia obsoleta al desactivar/reiniciar canales,
   y tratar explícitamente el audio aún pendiente en DMA al cancelar reproducción.
7. Usar timeouts finitos y procesar todos los bytes devueltos. No tratar una
   lectura parcial como un bloque completo; propagar fallo o acumular hasta
   completarlo. Anillos llenos requieren descarte definido, contadores y resincronización.

La salida fija a 16 kHz permite que el resampler de Xiaozhi convierta las respuestas
a esa frecuencia antes de `Write()`. Si más adelante se eligen 24/48 kHz, la
referencia necesita conversión continua a 16 kHz con estado y retardo medidos;
no basta reducir el número de muestras. Los dos buses mantienen relojes separados:
medir deriva y ocupación a largo plazo, aunque compartan fuente nominal.

### AFE y pantalla

Conservar primero la configuración FD de Xiaozhi y verificar en arranque
`get_feed_channel_num()==3`, tamaños feed/fetch, frecuencia, `se_init` y pipeline
efectivo. Si no aprovecha ambos micros, evaluar una opción pequeña por capacidad
del codec para configurar el AFE. Nunca comprobar nombres concretos de placa en
el motor. Cambiar FD por SR requiere una comparación específica de voz, AEC,
WakeNet, interrupción y coste; no forma parte del diseño inicial por defecto.

Usar el controlador ST7789 de ESP-IDF y `SpiLcdDisplay(240,240,...)` existente.
SPI sin CS debe quedar dedicado. Probar inicialmente 20 MHz y ajustar modo
SPI, offsets, inversión y colores en la placa, usando patrones de bordes y RGB.
Limitar refresco/animaciones durante audio y medir su efecto sobre CPU y DMA.

## 5. Archivos previstos para implementación

| Archivo | Acción futura |
| --- | --- |
| `main/boards/custom/spuc-s3-n16r8-dualmic-st7789/config.json` | Nuevo tipo/nombre/target, AEC local y overrides mínimos |
| `…/config.h` | Pines propios, geometría LCD y frecuencias; no incluirlo desde el core |
| `…/spuc_s3_board.cc` | `WifiBoard`, panel SPI, PWM, codec y una sola fábrica |
| `…/dual_mic_i2s_audio_codec.{h,cc}` | Captura estéreo, playback mono y referencia sincronizada |
| `…/README.md` | Cableado, alimentación, aprovisionamiento y resultados medidos |
| `main/Kconfig.projbuild` | Nueva selección S3 y admisión en `USE_DEVICE_AEC` |
| `main/CMakeLists.txt` | Nuevo `BOARD_DIR` y fuentes/tamaño de fuentes UI adecuados a 240 × 240 |
| `main/audio/audio_service.cc` | Corregir extracción mono del modo de prueba para cualquier cantidad de canales |
| `scripts/tests/` | Pruebas significativas de selección de placa, intercalado, parciales, volumen, wrap, cancelación y concurrencia de referencia |
| `main/audio/README.md` | Contrato de referencia software y mediciones cuando estén implementados |
| `main/audio/engines/afe_audio_engine.{h,cc}` | Sólo si validación exige una capacidad adicional o instrumentación de geometría/tiempos |

No se prevén cambios en `Board`, `Protocol`, WebSocket, MQTT/UDP, el controlador
ST7789, placas existentes ni reemplazos de componentes. Tampoco hace falta editar
manualmente `sdkconfig*`, `managed_components/`, `components/` o archivos generados.

## 6. Entorno y procedimiento de compilación

Comprobaciones realizadas tras cargar
`/home/sergio/.espressif/release-v6.0/esp-idf/export.sh`:

| Comprobación | Resultado |
| --- | --- |
| `idf.py --version` | ESP-IDF v6.0.3; checkout SDK separado en commit `90f35139`, sin rama activa ni tags descriptivos locales |
| Python del entorno | 3.14.4, `~/.espressif/python_env/idf6.0_py3.14_env/bin/python` |
| CMake / Ninja | 4.0.3 / 1.12.1 |
| Compilador S3 | `xtensa-esp-elf-gcc` 15.2.0, toolchain `esp-15.2.0_20251204` |
| `idf_tools.py check` | Herramientas requeridas localizadas |
| `idf_tools.py check-python-dependencies` | Requisitos Python satisfechos |
| Catálogo con IDF activo | `scripts/build.py --list-boards --json`: 196 variantes; aviso previo de selección ambigua en T-CameraPlus-S3 |
| Dependencias locales relevantes | ESP-SR 2.4.7, audio codec 2.5.0, audio effects 1.3.0~1, codec dev 1.6.2, LVGL 9.5.0 y LVGL port 2.9.0 presentes |

`README.md` y el manifiesto exigen IDF >=6.0.1; CI recomienda `release/v6.1`.
No se ha localizado una instalación 6.1 en las rutas de ESP-IDF inspeccionadas.
6.0.3 sirve para iniciar S3. No se ha cambiado ni instalado ningún SDK. La
advertencia de falta de tags al consultar IDF se resuelve leyendo su versión de
fuentes; no significa que se esté usando IDF 5.x.

El lock y los componentes presentes corresponden al build P4: no certifican la
resolución de todas las dependencias específicas de S3. Se verificará con una
compilación real aislada. El informe previo `docs/audio-codec-input-audit.md`
registra bloqueos de configuración en otras revisiones; no se asume que esos
bloqueos se reproduzcan ahora ni se cambian dependencias preventivamente.

Comandos canónicos cuando exista la nueva placa, desde un checkout/copia de
fuentes separado con build y configuración propios:

```sh
source /home/sergio/.espressif/release-v6.0/esp-idf/export.sh
idf.py --version
python scripts/build.py --list-boards
python scripts/build.py custom/spuc-s3-n16r8-dualmic-st7789 \
    --name spuc-s3-n16r8-dualmic-st7789 --language es-ES \
    --build-options-json '{"aec_mode":"device"}'
```

Estos comandos futuros no se han ejecutado contra una placa inexistente. El
script regenera `sdkconfig`, usa `build/`, configura target/identidad y empaqueta
`merged-binary.bin`; no ofrece una opción CLI general de directorio de build.
Una rama por sí sola no aísla esos artefactos: usar otro checkout antes de
compilar S3 para conservar el entorno de Waveshare. No ejecutar `set-target` o
`fullclean` en el build P4 por rutina. Lenguaje y wake word son opciones del
usuario, no selecciones fijas de la nueva placa.

## 7. Riesgos y validación medible

| Riesgo | Control y prueba |
| --- | --- |
| Referencia desplazada o nunca reproducida | Secuencias DMA, parciales y cancelación; correlación de playback con eco; registrar retardo y deriva |
| Entrada con clipping, orden incorrecto o un solo micro | WAV L/R y estadísticas pico/RMS/clipping con excitación individual; verificar L/R del INMP441 |
| MMR aceptado pero segundo micro sin efecto útil | Registrar pipeline/SE y comparar M/MM/MMR en varias posiciones acústicas |
| Agotamiento de SRAM interna pese a PSRAM libre | Heap interno/DMA libre, mínimo y bloque mayor antes/después de AFE, Wi-Fi y UI; stacks por tarea |
| Audio discontinuo por pantalla o Wi-Fi | Medir p95/p99/máximo de lectura, feed, fetch y TX bajo refresco y tráfico simultáneos |
| Regresión en modo de prueba o core | Test de extracción mono con 1/2/3 canales y builds representativos S3/P4/C3 |
| OTA o assets incompatibles | Identidad única, tamaño de ambos slots OTA, assets/modelos y mapa final de memoria |

Presupuesto inicial de transporte, no mediciones: a 16 kHz, RX estéreo de 32 bits
son 128 kB/s y MMR PCM16 son 96 kB/s. Un bloque de 10 ms necesita 1.280 bytes
RX crudos y 960 bytes MMR. Un anillo mono de referencia de 100 ms ocupa 3.200
bytes, sin metadatos. El límite debe cubrir DMA, retardo calibrado y jitter, sin
convertirse en una cola creciente. Los 6 × 240 frames DMA del codec actual
equivalen a 90 ms de capacidad a 16 kHz, no a una latencia observada. Ensayar
4 × 160 frames como punto de partida (40 ms de capacidad), ajustando con medidas.
No alterar la configuración DMA global de otras placas.

La trama Opus existente es de 60 ms. No prometer una latencia extremo a extremo
de 10 ms por leer bloques de ese tamaño: intervienen chunk AFE, DMA, agrupación
Opus, colas, red y servidor. Medir por separado cada tramo.

Fases y criterios de avance propuestos:

1. **Preparación reproducible:** resolver herramientas host faltantes; compilar
   una placa S3 existente en checkout aislado y después la nueva identidad.
   Comprobar flash, PSRAM, particiones y exactamente una fábrica en el binario.
2. **Periféricos sin AEC:** capturar ambos micros, reproducir mono y verificar
   panel/PWM; medir 10 minutos con pantalla activa. Sin pérdidas RX/TX y sin
   clipping con voz normal antes de pasar a cancelación.
3. **Referencia y AFE:** validar primero el intercalado con señales deterministas;
   medir retardo con playback conocido, activar MMR y comparar AEC on/off.
   Probar silencio, sólo playback, sólo voz, doble habla y varios volúmenes.
   Registrar ERLE en intervalos de sólo eco junto a distorsión de voz; no evaluar
   AEC únicamente por VAD o por ausencia de falsas activaciones.
4. **Integración de conversación:** wake/VAD, captura, playback, interrupción,
   cancelación a mitad de DMA, suspensión/activación de audio, pérdidas de Wi-Fi
   y reconexión; WebSocket y MQTT/UDP con el mismo contrato de audio.
5. **Estabilidad y regresión:** una hora de conversación/playback/UI y ciclos de
   reconexión, sin overflow/underflow durante playback estable, sin crecimiento
   sostenido del heap y sin WDT. Medir CPU por núcleo/tarea, mínimos de memoria,
   stacks, latencia p50/p95/p99 y ocupación de referencia. Como objetivo inicial,
   margen de CPU >=20 % por núcleo y tiempos p99 de transporte de bloque de
   10 ms inferiores a su periodo; revisar el presupuesto con el chunk real AFE.
   Compilar S3 con/sin AEC, P4 con referencia y un C3/Lite si se toca el core.

Los umbrales de calidad acústica se fijarán a partir del baseline grabado en el
mismo montaje. No se afirma una mejora en dB, una carga de CPU ni una latencia
final sin medir en el dispositivo.

## 8. Verificación de esta fase

Se ha inspeccionado el código local y la referencia fijada de SPuCAssistant,
creado la rama, comprobado SDK/herramientas/dependencias Python y generado el
catálogo de variantes sin reconfigurar el firmware.

La primera ejecución host fuera de IDF terminó con 168 tests, dos fallos, ocho
errores y 48 omitidos. Se identificó falta de `python` para los scripts CI,
ausencia de `c++` y falta de cabeceras C (`stdint.h`). El compilador Xtensa
instalado no sustituye el toolchain nativo de las pruebas host.

La repetición con IDF activado terminó con **168 tests, dos fallos, dos errores
y 48 omitidos**, en 55,109 s. Los tests de selección CI pasan al estar disponible
`python`. Permanecen los errores de compilación de las pruebas GIF/JPEG por
cabeceras C ausentes y el error Ogg por falta de `c++`; no son resultados de una
implementación nueva. No se han instalado paquetes del sistema ni corregido
tests o fuentes ajenos a esta fase.

Comandos de comprobación ejecutados:

```sh
source /home/sergio/.espressif/release-v6.0/esp-idf/export.sh
idf.py --version
python "$IDF_PATH/tools/idf_tools.py" check
python "$IDF_PATH/tools/idf_tools.py" check-python-dependencies
python scripts/build.py --list-boards --json
python -m unittest discover -s scripts/tests -v
git diff --check
```

Logs temporales: `/tmp/xiaozhi-phase1-host-tests-idf.log` (última ejecución),
`/tmp/xiaozhi-phase1-host-tests.log` (primera ejecución) y
`/tmp/xiaozhi-phase1-idf-export.log`. Los SHA-256 de la configuración Waveshare,
`sdkconfig`, `build/project_description.json` y `dependencies.lock` coinciden
antes y después de esas comprobaciones. La revisión final de diferencias sólo
añade este informe y conserva el cambio local previo de Waveshare.

No se han compilado ni flasheado firmwares en esta fase. Quedan pendientes la
resolución de dependencias/build S3 y todas las validaciones físicas descritas.
