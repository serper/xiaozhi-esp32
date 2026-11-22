# Fase 2C — captura continua y arranque LCD directo

Preparación local, **sin flashear**. La aceptación física queda pendiente de una
instalación autorizada y una medición nueva. Se leyeron los informes 2B.2,
2B.3, 2B.4 y 2B.5 antes de modificar fuentes. El usuario comunica la sustitución
del panel defectuoso por otro idéntico que funciona; no se reabre ese diagnóstico.

Worktree `.worktrees/spuc-s3`, rama `dev/esp32s3-n16r8-dual-inmp441-aec`.
Los cambios locales de fases anteriores se conservaron. Copia identificada del
firmware instalado: `tmp/phase2c-evidence/installed-row-diagnostic/`, equivalente
a row-artifacts de 2B.5, aplicación SHA
`8c2d8d171f45099a8b5e3734480d73fd484f6aea764735cd17fb21e693aa073d`.
Es una copia del artefacto conocido instalado; no una nueva lectura física.

## Decisión de arquitectura

La medición 2B.3 mostró `afe_feed` síncrono hasta 70,847 ms frente a cuatro
bloques DMA/captura de 10 ms. Se separa la ingestión dentro del AfeAudioEngine,
en lugar de sustituir AudioService o crear otro códec completo:

```mermaid
flowchart LR
  I[I²S RX estéreo PCM32] --> C[AudioInputTask: lectura continua]
  T[Historial de PCM TX transmitido] --> C
  C --> Q[Cola MMR acotada: PCM + EOF + secuencia + generación]
  Q --> W[afe_ingress: acumulación y feed ESP-SR]
  W --> A[AFE existente: AEC / SE / VAD / WakeNet]
  A --> F[Fetch existente y salida mono]
```

El códec sigue construyendo M0,M1,R a 16 kHz a partir de captura y referencia
por EOF. Esa referencia queda congelada en el bloque antes de encolarlo; no
se vuelve a consultar el historial usando el tiempo del trabajador. El retardo
AUDIO_REFERENCE_DELAY_US permanece en cero y su calibración sigue pendiente.

La nueva opción `SPUC_ASYNC_CAPTURE`, limitada a esta placa y activa por defecto,
hace que Feed sólo valide y copie 480 valores PCM16. No toma el mutex del AFE,
no llama a ESP-SR ni espera al trabajador. C3/P4 y demás placas conservan el
Feed síncrono cuando no está seleccionada la opción.

## Bloques, metadatos y memoria acotada

Cada bloque contiene 160 frames MMR (960 B), timestamp EOF, secuencia de la
captura y generación de sesión. El códec publica metadatos sólo cuando una
lectura completa de 480 valores coincide con un bloque alineado; no inventa
una marca válida para una petición parcial o fallida. El camino normal consume
exactamente esos bloques. Interfaces nuevas de metadata/diagnóstico tienen
defaults compatibles para los códecs y motores anteriores.

La cola tiene **12 bloques**, no es un aumento de los cuatro buffers RX DMA:
se dimensiona para ocho intervalos de 10 ms que cubren el feed máximo medido
(70,8 ms), más cuatro intervalos de margen de despacho/control. Capacidad
nominal 120 ms, con un límite independiente de antigüedad de **120 ms desde
EOF**. La referencia, micros, secuencia y timestamp se copian como una unidad.

Política explícita:

- Si está llena, descartar el bloque más antiguo, conservar el más reciente y
  aumentar `drop`. No esperar desde la captura ni reiniciar I²S.
- Rechazar geometría/metadata inválida, timestamps futuros o previos al corte
  de sesión: `rejected`. Descartar los demasiado antiguos: `expired`.
- Un salto de secuencia o tiempo en el trabajador provoca reset de acumulación
  y buffers AFE antes de seguir; se cuenta `gaps`. No unir PCM a ambos lados
  de una pérdida como si fuese continuo.
- Una invalidación vacía la cola, cuenta `flushed` e incrementa generación.
  Los frames capturados antes del corte no pueden entrar en la sesión nueva,
  aunque Read estuviera en curso al interrumpir.

No hay crecimiento ilimitado ni ocultación de pérdida si el AFE no alcanza
la tasa media. Captura continua no significa conservación de todos los frames
bajo sobrecarga sostenida. Los máximos/contadores deben comprobarse en hardware.

AudioInputTask reutiliza un vector de 480 valores. El trabajador reutiliza otro
vector de 480 y se reserva una vez el acumulador de feed (chunk×3 + 480 valores).
La cola y su almacenamiento se reservan una vez en PSRAM; no se asigna por
bloque en esta ruta. Se conserva el resto de asignaciones y comportamiento
existentes de encoder/decoder y audio_testing, ajenos al nuevo camino normal.

## Estados, interrupción y reset sin interbloqueo

Idle con WakeNet sigue capturando y procesando. Durante conexión sin bits de
consumidor, AudioInputTask despierta con plazo de 10 ms y drena RX descartando
PCM deliberadamente; no alimenta al AFE inactivo. Esto evita que el intervalo
sin consumidor de 384–452 ms llene la cola de hardware. Se cuenta aparte como
`discard_inactive_frames`, no se simula procesamiento exitoso.

Se mantiene warm-up de 120 ms mediante consumo/descarte, con contador propio
`warmup_frames`. No se vuelve a dormir 120 ms dejando RX sin leer.
Start/Stop del servicio, activaciones/desactivaciones y ResetDecoder invalidan la ingestión mediante
corte temporal y generación. Esto cubre interrupción/cancelación de TTS,
reactivación y transiciones listening/speaking sin cambiar protocolos.

Una llamada ESP-SR ya en curso no se puede abortar arbitrariamente. Sus resultados
viejos se rechazan mediante control_generation y reset pendiente en el fetch.
Las muestras pendientes de la generación antigua se vacían; el acumulador se
borra antes de alimentar la siguiente generación.

Sólo la tarea fetch ejecuta reset_buffer y controles de AFE. En esta ruta usa
try_lock: si el feed tiene el mutex, conserva la solicitud y sigue drenando
fetch, evitando la espera circular feed→fetch→mutex. El fetch usa un plazo de
20 ms para volver a comprobar controles aun sin nuevos frames; no se amplía
ningún timeout I²S. El trabajador espera el reset/control, **nunca la captura**.
Los timeouts de sondeo fetch se cuentan y no imprimen UART por cada sondeo.

El buffer de entrada se serializa entre trabajador y fetch. El productor y los
cambios de sesión sólo usan el lock corto de cola. Ningún lock de cola abarca
ESP-SR, UART, una asignación de heap o una espera de tarea. El estado VAD mutable
se restablece desde el dueño fetch en esta configuración.

## Tareas, recursos y latencia añadida

Las tareas existentes mantienen prioridad, afinidad y stacks. La tarea nueva
`afe_ingress` usa prioridad **3**, core **0**, stack **4.096 B en PSRAM** y TCB
interno. La captura conserva prioridad 8/core 0; puede preemptar el cálculo.
Se mantiene en core 0 el feed que antes consumía 58–73 % de ese núcleo, pero
se coloca al nivel de procesamiento (3), por debajo de captura y reproducción.
La medición anterior mostró margen medio en ambos núcleos; no se eleva ninguna
prioridad para ocultar el problema. Hay que verificar el reparto real nuevo.

| Tarea | Stack configurado | Prioridad | Afinidad |
| --- | ---: | ---: | --- |
| audio_input | 6.144 B | 8 | core 0 |
| afe_ingress (nueva) | 4.096 B PSRAM | 3 | core 0 |
| audio_afe | 4.096 B PSRAM | 3 | sin fijar |
| audio_output | 4.096 B | 4 | sin fijar |
| opus_codec | 24.576 B | 2 | sin fijar |
| Tmr Svc, logger existente | 2.048 B | 1 | sin fijar |

Tamaños medidos con compilador Xtensa de este target: Queue **11.880 B** en
PSRAM; Block 984 B; metadata 16 B. Cola + stack nuevo: **15.976 B PSRAM**,
más TCB interno, vector reutilizado del trabajador (960 B) y objetos pequeños.
El bloque de trabajo ocupa parte de su stack, no un framebuffer adicional.
Las cifras de mapa no son heap disponible ni high-water marks físicos.

La cola no impone una espera fija: cuando no hay backlog el trabajador toma el
bloque al ser notificado. Se mide `age_max_us` desde EOF a dequeue, además de
revalidar edad tras esperar un reset. Se conserva staging de referencia de
10 ms y el feed de 1.024 frames (64 ms), así como Opus de 60 ms.
No se deben sumar ciegamente todos los máximos como una latencia medida.

La edad antes de admitir un bloque al procesamiento está limitada a 120 ms;
eso no incluye el tiempo de una llamada ESP-SR ya iniciada ni garantiza un
plazo duro de salida si el vendor se bloquea. Bajo los 70,8 ms observados,
la cota conservadora debe considerar además ensamblaje del chunk y feed;
la latencia efectiva y sus percentiles requieren medición nueva.

El logger de baja prioridad ya existente publica `MMR queue accepted/drop/
expired/rejected/flushed/depth/max/gaps/age_max_us/fetch_waits` y los dos tipos
de descarte intencionado. Es una instantánea con lock corto. No se añade otra
tarea de logging; la instrumentación pesada de latencias queda desactivada
en la variante normal. No se imprime desde ISR o captura.

## LCD normal sin diagnóstico

La configuración propia queda fijada a **SPI2, modo 3, 1 MHz**, sin CS,
GPIO8/9/12/13 y PWM10, RGB565/RGB, inversión y offsets 0,0. Se retira la
selección que podía volver a modo 0/20 MHz; los artefactos históricos permanecen
archivados. La variante normal declara LCD_DIAGNOSTIC=n y ROW_DIAGNOSTIC=n.

No se eliminan los ayudantes de diagnóstico, pero sus llamadas y pausas sólo
existen bajo la opción desactivada. No se modifica la inicialización del SDK,
RESET, SLPOUT, DISPON ni sus retardos necesarios. No se intenta corregir por
software el panel sustituido.

## Cambios de fuentes

| Archivo | Responsabilidad |
| --- | --- |
| audio/input_metadata.h | Metadata y snapshot de diagnóstico compatibles |
| audio/mmr_ingress.h | Cola fija, edad, generaciones y contadores |
| audio/audio_codec.h, audio/audio_engine.h | Interfaces opcionales con defaults |
| audio/audio_service.* | Vector de captura reutilizado, drenaje sin consumidor, metadata y corte de sesión |
| audio/engines/afe_audio_engine.* | Trabajador, reset/control, descarte de generaciones antiguas |
| Placa: dual_mic_i2s_audio_codec.* | EOF/secuencia del bloque MMR real y publicación de counters |
| Placa: config.h/config.json, main/Kconfig.projbuild | Normal async, LCD fijo 3/1 MHz y diagnósticos apagados |
| Tests y fixtures afectados/nuevos | Stalls, saturación, cancelación, metadata y regresión |

No se modifican Application, protocolos, MCP, fuentes Waveshare ni vendor.

## Pruebas y compilación

Las pruebas nuevas ejercitan Queue real con bloqueos virtuales de **70.800,
125.000 y 300.000 µs**, productores a 10 ms, orden M0/M1/R, timestamps,
capacidad 12, política drop-oldest, edad y generaciones. No son tiempos de CPU
físicos de ESP-SR. El harness concurrente compila los métodos de producción
Feed/IngressTask/ResetInputSession/ApplyPendingReset/ProcessingTask, reteniendo
el backend: la captura sigue encolando, el reset no bloquea fetch detrás del
feed, se descartan resultados antiguos y se recupera después de un salto.

Las pruebas del códec real verifican metadata de los bloques recuperados
(secuencias 9 y 11 con EOF 90.000 y 110.000 µs), sin cambiar sus datos ni la
referencia. El warm-up se ejecuta con rutas síncrona/async y mono/MMR. Se conservan
los tests existentes de salida, parciales, cancelación y hardware simulado.

Compilación canónica:

```sh
source $IDF_PATH/export.sh
python scripts/build.py custom/spuc-s3-n16r8-dualmic-st7789 \
  --name spuc-s3-n16r8-dualmic-st7789 --language es-ES \
  --wake-word wn9_alexa --build-options-json '{"aec_mode":"device"}'
PATH=/tmp/spuc-host-tools/bin:$PATH python3 -m unittest discover -s scripts/tests -v
```

Resultados finales:

| Verificación | Resultado / evidencia |
| --- | --- |
| Suite host completa | **192 tests, 0 fallos/errores, 5 omisiones**, 74,571 s; host-complete.log |
| Cola y latencia virtual | Test adicional de cierre correcto; ingress-latency-final.log |
| S3 normal | Correcto, build-complete.log, sin warnings C/C++ |
| C3 xmini | Correcto, build-c3-complete.log |
| P4 function-ev-board | Correcto, build-p4-complete.log |
| Código común de las copias C3/P4 | Hashes idénticos a las fuentes verificadas; ASYNC desactivado |
| Configuración normal | ASYNC=y; LCD/ROW/LATENCY diagnostics desactivados |
| Arranque LCD sin patrón | Sin símbolos ShowLcdDiagnostic/ShowRowDiagnostic ni cadenas de sus esperas en aplicación |
| Integridad | Imagen S3 válida, una fábrica, cinco segmentos combinados coincidentes |
| Protección | Hashes del Waveshare y copia del firmware instalado conservados |

Las cinco omisiones son las dependencias opcionales cJSON/mbedTLS, cJSON,
OpenSSL y dos tests de assets numpy/Pillow/packaging. Las pruebas nuevas sí se
ejecutaron con C++23, UBSan y warnings como errores. C3/P4 se construyeron en
copias locales independientes, con los mismos cambios comunes. No se abrió
un puerto serie ni se modificaron los archivos de build del Waveshare.

La simulación de cola registra:

| AFE detenido (virtual) | Bloques capturados | Ocupación máxima | Drop | Mayor edad al sacar |
| ---: | ---: | ---: | ---: | ---: |
| 70.800 µs | 7 | 7 | 0 | 60.800 µs |
| 125.000 µs | 12 | 12 | 0 | 115.000 µs |
| 300.000 µs | 30 | 12 | 18 | 110.000 µs |

Son latencias del modelo de cola probado, no del hardware ni del DSP. El caso
largo demuestra política de saturación y recuperación, no pérdida escondida.

### Comparación con la compilación anterior

Aplicación normal 2C: 2.601.008 B, +2.848 B frente a la normal corregida 2B.1
(2.598.160 B), −816 B frente a la diagnóstica 2B.2 (2.601.824 B).
DIRAM estática: **152.513 B**, 44,63 % de 341.760 B, 189.247 B restantes;
+48 B frente a la normal 2B.1 y −9.344 B frente a 2B.2 de latencias. Esta
reducción incluye retirar la instrumentación pesada; no compensa ni oculta los
15.976 B PSRAM de cola/pila nueva y sus pequeñas reservas internas en ejecución.
No se ha medido todavía el nuevo heap mínimo, CPU ni high-water marks físicos.


## Instalación futura y aceptación física

No se abre el puerto ni se flashea en esta fase. Tras autorización específica:
revalidar S3/MAC/USB, artefactos y tabla real, preservar NVS y datos OTA, y
escribir sólo aplicación al offset generado. No usar combinado ni borrar flash
completa. Conservar el firmware row-diagnostic archivado como referencia.

Capturar desde boot y comprobar LCD directo, modo 3/1 MHz, ausencia de BEGIN de
patrones y demora artificial, 16 MB/8 MB, MMR 3 canales/SE/AEC y salida mono.
Comparar dos ventanas idle, conversación, música e interrupción. En escucha
estable deben mantenerse RX drop/bad/timeouts/gap sin incrementos sostenidos;
la cola async no debe crecer indefinidamente ni perder continuamente. Anotar
por separado descartes de conexión/warm-up y cortes de sesión.

Medir edad/depth máximas, backlog, CPU por tarea/núcleo, heap interno/DMA/PSRAM
y high-water marks de audio_input/afe_ingress/audio_afe/opus_codec. La compilación
normal no incluye los snapshots pesados; un muestreo adicional requiere preparar
una variante autorizada por separado si los contadores no bastan. No inferir CPU
ni ausencia de jitter por el simple éxito de un build.

Probar Alexa, voz reconocida, TTS, referencia durante reproducción e interrupción
sin cola de voz vieja al reactivar. Detener ante excepción, error de geometría,
watchdog, memoria insuficiente o pérdidas sostenidas; conservar logs sin ajustar
prioridades, buffers o retardo AEC exploratoriamente. La aceptación definitiva
de continuidad queda pendiente de estas observaciones reales.


## Artefactos finales e integridad

| Archivo | Bytes | SHA-256 |
| --- | ---: | --- |
| xiaozhi.bin | 2601008 | `7ac9aed35d9f2577abf128647085bc454b198289337ba516d6fd9f7bc25c4925` |
| merged-binary.bin | 9603124 | `cbd06489502ec09832b22e5ce771839a2b921003f549fa12bdadae4297f6f189` |
| xiaozhi.elf | 29918680 | `06e0566dfbc7ea90bc959a85d42ffaf4f691923e4ce5d916350d3133bbcb0b50` |

Copia estable: `tmp/phase2c-evidence/normal-artifacts/`; índice sha256.json.
El build del worktree queda representando esta variante normal. Los segmentos
conservan la partición app en 0x20000; el combinado ocupa 9.603.124 B y cabe
en 16 MiB. El manifiesto une fuentes, rama/base, SDK, artefactos y logs.
El firmware row-diagnostic instalado y todos sus metadatos se conservan aparte.

Análisis estático de stack del compilador (.su): AudioInputTask 112 B,
IngressTask 1.072 B, FeedSynchronous 48 B y ApplyPendingReset 48 B por función.
No son la profundidad total ni el high-water mark de la tarea: los frames
anidados de ESP-SR y FreeRTOS aún requieren medida física. Se mantiene el
límite de compilación de frame 1.536 B; no se amplían stacks existentes.

No hubo warnings C/C++ en los builds de cierre. Las notas del SDK/registry y
las omisiones opcionales se conservan en los logs, sin editar vendor.
La comprobación final de formato usa .clang-format en los nuevos archivos y
rangos modificados de los comunes; git diff --check correcto. Las copias
C3/P4 se comprobaron contra las mismas fuentes finales. Waveshare mantiene su
configuración local preexistente y los hashes protegidos de build/config/lock.

**Cierre de implementación:** ingestión separada con pruebas de saturación y
generaciones, geometría preservada, regresiones compiladas y LCD normal sin
patrones. No se ejecutó esptool contra un puerto, monitor ni flasheo. No se
hizo push/merge. El siguiente paso es una instalación autorizada y aceptación
física; no se declara aún continuidad RX real ni AEC acústico calibrado.


La instalación posterior y su aceptación con reservas se documentan en
[validación física 2C](esp32s3-n16r8-dual-mic-phase2c-validacion.md).
