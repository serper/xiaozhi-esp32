# Fase 2B.2 — latencias RX/TX y planificación

Fecha: 2026-11-17. Instrumentación diagnóstica local; **sin flashear**.
Se conserva el firmware instalado y el aprovisionamiento. No se ajustan MMR,
AEC, buffers, deadlines ni prioridades de las tareas de audio. ST7789 queda
sin cambios. No se modifica Waveshare ni se hace push/merge.

## Evidencia e hipótesis

Referencias leídas: informes de [diagnóstico](esp32s3-n16r8-dual-mic-phase2b1-diagnostico.md),
[instalación y validación RX](esp32s3-n16r8-dual-mic-phase2b1-rx-validacion.md)
y fases anteriores. La última prueba física registró 101 bloques perdidos,
64 discontinuidades, 404.859 µs entre lecturas y DMA con máximo de 10.064 µs.
La conversación funcionó y no reaparecieron reinicios RX. Los microcortes TX
son observación del usuario posterior; todavía no hay prueba de underrun.

La inspección confirma que `AudioInputTask` ejecuta `audio_engine_->Feed`
síncronamente. `AfeAudioEngine::Feed` toma `input_buffer_mutex_` y llama a
ESP-SR al acumular 1.024 frames; la tarea fetch también toma ese mutex para
resets/activaciones. Un bloqueo dentro de feed, en el mutex o durante el
procesamiento/control puede impedir consumir RX aunque DMA mantenga 10 ms.
**Esto es una hipótesis comprobable, no una causa física demostrada.**

También hay posibles demoras por decodificación/resampling, mutex de colas,
planificación de CPU o llegada de paquetes. No se atribuyen los carraspeos
a AEC ni a underrun basándose sólo en la escucha.

## Instrumentación entregada

Nueva variante `spuc-s3-n16r8-dualmic-st7789-latency`, con
`CONFIG_SPUC_LATENCY_DIAGNOSTICS=y`. La variante normal conserva el diagnóstico
anterior; estas nuevas sondas se eliminan por preprocesador cuando la opción
está desactivada. Se habilita la afinidad en los snapshots FreeRTOS para esta
variante. Las estadísticas de runtime por esp_timer ya estaban habilitadas.

Archivos nuevos: `main/audio/latency_trace.h`,
`main/boards/custom/spuc-s3-n16r8-dualmic-st7789/latency_report.cc` y
`scripts/tests/test_audio_latency.py`. Sondas acotadas en `audio_service.cc`,
`afe_audio_engine.cc`, el códec de esta placa y `Application::SetDeviceState`;
configuración en Kconfig y config.json. No se modifica el motor ni su contrato.

Un agregador fijo guarda count, suma uint64, máximo y número de muestras
superiores a 10/40 ms. No reserva memoria por evento ni conserva audio.
Una tarea nueva `audio_latency`, prioridad 1, stack 4.096 B y sin afinidad,
publica cada diez segundos más el coste de publicación. Ninguna sonda imprime
por UART; la callback TX sólo clasifica y cuenta. Se conserva el diagnóstico
RX previo de baja prioridad para correlacionar drop/gap/timeouts.

Los registros `AudioLatency` incluyen `window_end_us`, transiciones y estado
actual. Los slots `s` son **0 idle, 1 listening, 2 speaking, 3 audio_testing,
4 otros**. Los estados de conexión/activación se agrupan en otros y se distinguen
con los logs StateMachine. Las operaciones se atribuyen al estado al comenzar
cuando usan Span; las mediciones directas al estado al terminar. Una llamada
que cruza una transición o ventana requiere revisar ambos intervalos.

La copia y puesta a cero de agregados se realiza antes de imprimir, con
secciones críticas por registro. Hay un pequeño desfase entre registros durante
el snapshot; no es un corte atómico de todos los núcleos. No hay una sección
crítica que incluya UART, ESP-SR, Opus o escrituras I²S.

| Métrica | Qué mide |
| --- | --- |
| input_cadence / input_work | Intervalo entre iteraciones de captura normales / trabajo desde retorno de waitBits hasta fin de iteración |
| read / feed | ReadAudioData completo / llamada del servicio a AudioEngine::Feed |
| afe_mutex / afe_feed | Espera de input_buffer_mutex / llamada síncrona ESP-SR feed |
| afe_fetch_wait | fetch_with_delay, incluyendo espera bloqueante de datos |
| afe_reset / afe_control | Aplicación de reset y controles del AFE, incluyendo esperas |
| opus_encode / opus_decode | Invocación de codificador/decodificador, sin atribuir todo resampling a Opus |
| decoder_mutex / queue_mutex | Adquisición de mutex del decoder / entradas a mutex de colas con unique_lock |
| output_cadence / output | Intervalo entre entregas PCM / OutputData completo |
| tx_write | Cada intento I²S TX; incluye bloqueo y desplanificación |
| encode_q / decode_q / playback_q | Profundidad observada al extraer trabajo, antes del pop |
| drop | Descartes de colas encode/send; no equivale a pérdidas RX |
| source_zero / source_nonzero | Peticiones PCM TX totalmente cero / con algún valor no cero |
| dma_zero_no_write / dma_zero_busy_candidate / dma_nonzero | Descriptor TX totalmente cero sin/con OutputData activo / con PCM no cero |

En métricas temporales, `sum/max` están en µs y `sum/n` da la media;
`gt10/gt40` cuentan excedencias, no percentiles. En profundidades las unidades
son elementos; en source_zero/source_nonzero son frames mono por petición.
En DMA `n` es número de bloques completados y sum/max son cero. Las profundidades
son muestras de cola, no una traza exhaustiva de su máximo entre extracciones.

`input_cadence` incluye pausas legítimas entre sesiones; `output_cadence` puede
incluir silencio entre respuestas. No convertir automáticamente esos máximos
en latencia de ejecución ni en underrun. `input_work`, read y feed ayudan a
separar esos casos. Las esperas del mutex en relock/condition_variable y los
locks internos del binario ESP-SR no quedan desglosados individualmente.

## Silencio y underrun TX

Se distingue PCM fuente a cero de PCM no cero y DMA cero con/sin escritura
activa. Esto permite contrastar silencios intencionados y huecos sospechosos,
pero **no es un contador de underruns demostrados**. No hay una etiqueta por
sample que acompañe el PCM hasta su descriptor DMA. Un descriptor cero puede
ser voz con pausa, silencio por volumen cero, auto-clear normal al terminar,
cancelación, o falta de datos. Un cero durante OutputData también puede ser
silencio válido. Las colas vacías entre paquetes necesitan contexto del origen.

Para confirmar underrun: reproducir una señal local/servidor conocida y continua
sin ceros, volumen fijo distinto de cero, sin cancelaciones, y correlacionar
los descriptores cero, las demoras TX/Opus y las colas. Capturar BCLK/WS/DOUT
con analizador para verificar el hueco digital. En conversación variable los
contadores sólo señalan candidatos. No se cambian clocks ni auto-clear.

## CPU, tareas y memoria

Cada publicación incluye snapshot de hasta 64 tareas: nombre/ID, afinidad,
prioridad, stack high-water mark y delta de runtime. Se emparejan handle e ID
para no restar contadores de una tarea nueva. El primer snapshot sólo establece
base (`valid=0`). Si se excede capacidad, uxTaskGetSystemState devuelve cero:
no interpretar esa ventana como CPU cero. No se amplía dinámicamente la tabla.

Con `elapsed_us` y delta de runtime en µs:

- CPU de una tarea = 100 × runtime_delta_us / elapsed_us. No dividir por dos
  para representar porcentaje de un núcleo; la suma de ambos puede alcanzar 200 %.
- CPU ocupada por núcleo = 100 × (1 − delta runtime IDLE de ese núcleo / elapsed_us).
  Identificar las tareas IDLE0/IDLE1 y verificar afinidades. Una tarea sin afinidad
  no permite repartir su tiempo entre núcleos con este snapshot.
- Stack libre está expresado en bytes según el port IDF; es mínimo histórico.

El snapshot suspende brevemente planificación según la API FreeRTOS; su coste
se imprime como snapshot_us. Considerarlo al evaluar perturbación. La impresión
ocurre después, en prioridad baja; su tiempo contribuye al runtime de
`audio_latency`. La unidad de runtime depende de que siga configurado esp_timer.

Heap por capacidades INTERNAL, DMA y SPIRAM: libre, mínimo histórico y mayor
bloque. Las capacidades pueden solaparse; no sumar sus cifras como memoria total.
No se deduce memoria libre desde el tamaño de PSRAM. La instrumentación añade
agregados fijos, snapshots y la tarea de publicación; medir su coste real antes
de usarla como base de rendimiento de producción.

## Procedimiento físico futuro

Esta fase no abre el puerto serie ni instala nada. Tras autorización nueva:

1. Comprobar identidad, hashes, tabla y preservación NVS. Usar sólo aplicación
   y offsets generados para la variante diagnóstica; no el combinado para
   sobrescribir datos persistentes. Conservar ELF/map y logs raw con timestamps.
2. Registrar dos ventanas en idle con Alexa, después una conversación breve
   y el retorno a idle. Anotar inicio/fin de escucha y cada carraspeo audible.
3. Repetir respuesta larga, interrupción y reproducción continua conocida,
   una condición cada vez. Separar silencios intencionados y cambios de volumen.
4. Correlacionar incremento RX drop con input_work/read/feed. Si feed crece,
   comparar afe_mutex frente a afe_feed, afe_control/reset y runtime del AFE.
   Una espera larga de fetch por sí sola no demuestra carga de CPU.
5. Si todas las llamadas son cortas pero input_cadence crece, revisar CPU/IDLE,
   prioridades y tareas competidoras. Si Opus o tx_write crecen, contrastar
   profundidad playback/decode y DMA cero bajo la señal conocida.
6. Detener ante excepción, watchdog, falta de memoria o pérdida sostenida.
   No introducir ajustes exploratorios. Guardar al menos dos ventanas antes y
   después del síntoma y el coste del profiler.

Si hay bloqueo síncrono AFE demostrado, estudiar separar ingestión y feed con
una cola acotada; si hay contención, reducir la sección concreta. Sólo plantear
cambios de prioridad o buffers con medidas que los justifiquen. No se realizan
esas correcciones definitivas en este encargo.

## Compilación y verificaciones

```sh
source $IDF_PATH/export.sh
python scripts/build.py custom/spuc-s3-n16r8-dualmic-st7789 \
  --name spuc-s3-n16r8-dualmic-st7789-latency --language es-ES \
  --wake-word wn9_alexa --build-options-json '{"aec_mode":"device"}'
PATH=/tmp/spuc-host-tools/bin:$PATH python3 -m unittest discover -s scripts/tests -v
```

Evidencias ignoradas: `tmp/phase2b2-evidence/`. La copia `installed-artifacts/`
conserva la compilación normal efectivamente instalada antes de reconstruir.
El manifiesto de esta fase vincula fuentes, sdkconfig y artefactos diagnósticos.
Resultados locales completados y conservados (no se repitieron al reanudar):

| Verificación | Evidencia y resultado |
| --- | --- |
| Suite host | `host-tests-final.log`: 189 tests en 82,498 s, cero fallos/errores, cinco omisiones |
| Prueba de instrumentación | `latency-final.log`: caso de 404.859 µs, atribución de estado inicial, reset de ventana y clasificación DMA; correcta |
| Regresión C3 | `build-c3-verified.log`: build correcto de xmini-c3 |
| Regresión P4 | `build-p4-verified.log`: build correcto de esp32-p4-function-ev-board |
| Variante S3 de latencias | `build-canonical-final.log`: build y empaquetado correctos, sin warnings C/C++ |
| Imagen y enlace | `image-info.log`, `symbols.txt`: ESP32-S3, checksum/hash válidos, una fábrica create_board |
| Integridad | Cinco segmentos del combinado coinciden byte a byte con flasher_args; fuentes comunes C3/P4 iguales a las del S3 |
| Aislamiento | Hashes protegidos del Waveshare iguales a los anteriores; archivos de pantalla conservados |

Las cinco omisiones corresponden a dependencias opcionales cJSON/mbedTLS,
cJSON, OpenSSL y dos pruebas de assets con numpy/Pillow/packaging. El primer
intento host tuvo seis errores de entorno al no encontrar `python` en los
subprocesos de CI; la ejecución final con el entorno IDF pasó completa.

Los logs retienen intentos S3 descartados: errores iniciales de formato y de
campo opcional xCoreID, un solapamiento accidental de verificaciones sobre el
mismo build que produjo una lectura ELF incompleta, y un intento de merge-bin
IDF sin los argumentos requeridos por este proyecto. Se corrigió la configuración
de afinidad y se cerró con una ejecución canónica sin solapamiento. Esos intentos
no se presentan como builds válidos ni como fallos del dispositivo; ninguno
abrió un puerto ni escribió flash. Al reanudar se comprobaron las evidencias
finales existentes y no se repitió ninguna compilación ni la suite.

`size.log`: DIRAM estática enlazada **161.857 B**, 47,36 % de 341.760 B;
179.903 B restantes en el mapa. Son **9.392 B más** que la compilación normal
corregida de fase 2B.1; no es heap libre medido. La tarea diagnóstica reserva
además su stack de 4.096 B y TCB en ejecución. Hay que confirmar heap mínimo
y stacks reales antes de aceptar cualquier medición de carga en hardware.

### Artefactos diagnósticos finales

`build/` representa exclusivamente la variante de latencias. El patrón LCD
está desactivado. La aplicación mantiene MMR/AEC local, Alexa y español.
Copia estable en `tmp/phase2b2-evidence/diagnostic-artifacts/`:

| Archivo | Bytes | SHA-256 |
| --- | ---: | --- |
| xiaozhi.bin | 2.601.824 | `3006654ad0a0125a2c712ef26a6ec5e435f9715394a609ab91f2754b43d7b766` |
| merged-binary.bin | 9.603.124 | `d17d59795d41683789e7f91fbcea6b0ef79de9e4432a160058faa1da1e635eae` |
| xiaozhi.elf | 29.766.668 | `36c70207fc67ad493887b2a6ae2720b6652f5f3bb5163d52ffbd3aa1fc92318a` |

La aplicación cabe en el slot 0x3f0000 con 37 % libre; el combinado cabe en
16 MiB. El manifiesto registra también map, assets, bootloader, tabla,
argumentos, sdkconfig, lock, fuentes y logs. No confundir esta compilación
con la normal instalada: no se ha autorizado ni realizado su instalación.

**Resultado de fase:** compilación diagnóstica y procedimiento de medida
entregados. Causa de la pausa AFE/planificación y existencia de underruns TX
pendientes de evidencia física; no se declaran corregidos ni demostrados.
