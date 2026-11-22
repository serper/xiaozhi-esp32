# Fase 2F — Diagnóstico dirigido de planificación y continuidad

## Resultado y alcance

Preparación e implementación **offline**, sin acceso al ESP32-S3. B sigue instalada según la última validación; no se ha intentado confirmarlo abriendo UART. No hay flasheo, push, merge, cambios en Waveshare ni parámetros acústicos nuevos.

Se prepara el perfil `spuc-s3-n16r8-dualmic-st7789-2f-scheduling`. Es instrumentación, **no una reparación del microcorte ni una causa física demostrada**. El baseline funcional es 2C con ingreso asíncrono, FetchGate y trazas 2D desactivados. Se conserva el SKU normal de 2C en el artefacto final para no repetir la variable externa de 2D. B y las recuperaciones 2C/A permanecen archivadas.

Se leyeron los informes completos de implementación/validación 2C y 2D, el análisis 2E, validación y postanálisis A y la validación B con sus dos capturas. Se consultaron el SDK local 6.0.3 y las copias fijadas de SPuCAssistant. Antes de editar se guardaron Git status y hashes de main/scripts en `tmp/phase2f-evidence/`, ignorado por Git. Rama `dev/esp32s3-n16r8-dual-inmp441-aec`, base `42a58bcd1e84eec024c3f7ccfc18bc532f13dcc2`; se conserva el trabajo local anterior.

## Evidencia de partida: lo medido no identifica una causa única

- 2C: dos pérdidas RX aisladas, MMR sin pérdidas en aquella captura y microcorte inicial de voz. AFE vacío/fetch_waits no son contadores de pérdida PCM.
- 2D: entrecortado extremo, paquetes disponibles antes de decode y entregas PCM tardías. Decode de pared, cola llena y DMA cero no separan CPU, bloqueo y falta de servicio. END audible no equivale a goodbye protocolario.
- A: 18 drop MMR en la ventana de transición, separados de 15 flushed; 995 accepted y **962 extracciones inferidas**. No se reinterpretan como descartes intencionados.
- B: primera captura con 18 drop y una expiración MMR cerca del cierre; segunda con MMR sin drop/expired/gaps y un pequeño corte de voz previo a música. La explicación se oyó sin cortes aunque algunas ventanas tenían intervalos TX largos. Gate no es requisito necesario para la saturación; A/B no demostraron por separado el fallo extremo de 2D.

Estos son resultados históricos, no mediciones de 2F. La nueva instrumentación no cambia el protocolo ni interpreta END de otra manera.

## Arquitectura: observar sin cambiar el flujo PCM

El flujo continúa siendo I²S RX → captura → cola MMR de 12 bloques → afe_ingress → ESP-SR → encode, y recepción → cola decode de 20 paquetes → Opus → cola PCM de dos bloques → salida I²S. Se mantienen 10 ms RX, 16 kHz, geometría M0/M1/R, AEC/SE/VAD/WakeNet Alexa, referencia y AUDIO_REFERENCE_DELAY_US, prioridades, afinidades, stacks y timeouts de audio.

```mermaid
flowchart LR
    K[Hooks de tareas FreeRTOS] --> C[Tiempo ejecutándose y despertar Ready]
    M[MMR y controles AFE] --> R0[Circular MMR]
    O[Opus, colas y salida] --> R1[Circular TX]
    M --> S[Spans de pared y tiempo ejecutándose]
    O --> S
    C --> P[Publicador prioridad 1]
    R0 --> P
    R1 --> P
    S --> P
    P --> U[UART fuera de audio e ISR]
```

`CONFIG_SPUC_SCHED_DIAGNOSTICS` es una opción independiente, desactivada en la variante normal. Exige esta placa, ingreso asíncrono y ausencia de las trazas 2B.2/2D; excluye Amazon FreeRTOS SMP y `ESP_TRACE_ENABLE` para evitar conflictos de macros. El SDK probado es **ESP-IDF 6.0.3 release-v6.0**, el mismo de los baselines, sin migración de SDK durante el experimento.

El CMake del proyecto fuerza una cabecera propia **sólo en el componente FreeRTOS del perfil**; no se edita ninguna fuente del SDK, managed_components o components. Usa los puntos traceTASK_SWITCHED_IN/OUT, traceMOVED_TASK_TO_READY_STATE y creación/borrado de tarea del kernel IDF. La referencia a `pxCurrentTCBs` es una dependencia explícita del kernel IDF probado; debe revisarse antes de habilitar el perfil con otra versión/implementación. No se introduce una traza global de eventos de todos los cambios de contexto.

## Planificación: qué mide y qué no

Un modelo interno acotado a **32 tareas y dos núcleos** acumula tiempo ejecutándose y tiempo por núcleo mediante reloj monotónico `esp_timer_get_time()`. Incluye el tramo actualmente en ejecución al leer un span; no confunde el contador parcial actualizado sólo al desplanificar con CPU consumida durante una llamada. El modelo soporta migración entre núcleos sin sumar dos veces el mismo tramo.

**Tiempo ejecutándose no es CPU de instrucciones pura:** incluye ISR/servicio del sistema cargado a la tarea interrumpida, como las estadísticas habituales del kernel. La diferencia pared−ejecutándose incluye desplanificación y bloqueo; no identifica por sí sola cuál de ambos. La instrumentación también consume CPU y añade bordes de medida; diferencias de pocos microsegundos no se usan como prueba causal.

- Los eventos de audio llevan slot/epoch de tarea y núcleo observado, además de estado de aplicación y generaciones de captura/reproducción.
- El hook Ready mide el máximo **desde despertar hasta ejecutarse**, no todos los intervalos Ready tras una preempción. No llama a una tarea que ya ejecuta «Ready» sólo por recibir otra marca del kernel.
- El publicador toma `uxTaskGetSystemState` cada aproximadamente cinco segundos: prioridad base/efectiva, afinidad, estado muestreado y HWM en bytes. Ready/Running/Blocked/Suspended son muestras, **no un historial exhaustivo ni duraciones de cada estado**. Los máximos de wake-to-run complementan esas muestras.
- Los nombres se copian, hasta 16 caracteres, al crear la tarea, mientras su TCB sigue vivo; el publicador no imprime `TaskStatus_t.pcTaskName` después de liberar el lock del kernel. Las tareas anteriores a activar el perfil se identifican como `pre-profile`, con número de tarea y slot. Las de audio y las internas ESP-SR creadas después pueden aparecer con nombre real.
- Un borrado retira su cuenta; reutilizar un slot incrementa epoch y no hereda CPU/contexto MMR del usuario anterior. El inventario puede quedar desfasado si una tarea transitoria nace/muere entre snapshot y publicación; para los análisis se usan epoch y tareas persistentes, sin atribuir a una muestra retrospectiva una transición exacta.
- Capacidad de inventario 64: si no cabe, la API devuelve cero y ese resultado se publica. `registry_full` señala agotamiento de slots; no se inventa CPU para tareas sin registrar. La captura previa 2B.3 tenía 17 tareas; 32 slots dejan margen para ingress/publicador, pero el número efectivo requiere hardware.

No se modifican prioridades existentes: audio_input 8/core 0, afe_ingress 3/core 0, audio_afe 3/sin fijar, opus_codec 2/sin fijar y audio_output 4/sin fijar. Se añade únicamente `sched_report`, prioridad 1, sin afinidad, stack 4096 B, para publicar fuera de las tareas críticas. Las tareas privadas ESP-SR se descubren; no se fuerzan sus valores preferred.

## Spans Opus, mutex y disponibilidad PCM

Los spans registran entrada/salida, pared y tiempo ejecutándose para encode, decode, lectura de captura, feed/fetch, reset/control, espera de control del trabajador, bloque MMR extraído, salida e I²S write. Se miden adquisiciones de audio_queue_mutex en las tareas Opus/salida y recepción, readquisiciones del bucle Opus, decoder_mutex en configuración/decode y input_buffer_mutex en feed. Los try_lock de reset/control publican éxito/fallo sin sustituirlos por esperas bloqueantes.

La identificación de paquetes usa **24 entradas estáticas** del observador: cubre 20 en decode más trabajo en curso. No se añaden campos al protocolo ni se modifica AudioStreamPacket. La marca inicial se toma al entrar en AudioService; el paquete aceptado conserva su identificador y ese tiempo hasta **inmediatamente antes del decode vendor**, incluyendo espera inicial de mutex, cola, configuración y decoder_mutex. No es llegada física UDP/red. Rechazos por cola llena y por parada/generación se registran aparte; `packet_lost` señala pérdida de asociación del propio observador.

Se observan profundidades y bloques PCM encolados/retirados, el estado al esperar PCM (decode pendiente/in-flight), generación y entrega al códec. Se distingue contenido PCM completamente cero antes de aplicar volumen mediante PcmSource, sin volver a recorrer descriptores DMA desde ISR como hacía 2D. Cancelación limpia las asociaciones de paquetes del observador junto a la generación real.

Interpretación posterior:

| Combinación de evidencia | Interpretación proporcionada |
| --- | --- |
| Paquete pendiente + encode de pared largo | Posible bloqueo de avance por tarea compartida; comparar su tiempo ejecutándose |
| Decode listo, poca CPU Opus y Ready muestreado/wake-to-run alto | Respalda falta de servicio; no separa cada intervalo entre muestras |
| Espera de mutex larga, poca CPU y Blocked muestreado | Respalda bloqueo; no demuestra dueño ni inversión sólo con ese dato |
| PCM vacío y decode pendiente en speaking | Posible falta de alimentación local; examinar spans y controles |
| PCM cero o colas drenadas en idle/transición | Compatible con silencio legítimo; preservar el contexto |
| Hueco TX sin recepción pendiente | Puede ser separación de frases, silencio/red u otra demora upstream |

**No se añade un detector inequívoco de underrun DMA.** PcmSource, Output y Write no son el instante analógico del altavoz. No se declara underrun por un hueco o un cero; hay que correlacionar disponibilidad, estado, generación, medición audible y, si hace falta, señal I²S física.

## Captura disparada MMR y TX

Hay dos circulares independientes en PSRAM, **384 eventos cada uno**. Antes del disparo conservan historia reciente; después guardan hasta 96 eventos posteriores, o congelan al cumplirse 500 ms si no llegan tantos. La duración temporal anterior/posterior depende de la tasa de eventos: **500 ms no es un mínimo garantizado**. En un bloqueo muy largo puede faltar su final. Los registros congelados son inmutables y se drenan fuera de las rutas de audio. No se rearman automáticamente durante el boot: así no se destruye el primer episodio.

- Circular `r=0`: se dispara al aumentar drop o expired detectado en Push/Pop. Incluye snapshots de dropped/expired/rejected y flushed/profundidad por separado, secuencia, EOF de 64 bits, generación, flags pendientes y bloque ya extraído. Un descarte por antigüedad después de esperar controles se ve en MmrHeld/contadores; no se promete disparo individual de esa ruta adicional.
- Circular `r=1`: decode de pared mayor de 60 ms o edad hasta inicio de decode mayor de 60 ms. Es el periodo Opus existente, un umbral diagnóstico, **no un timeout o nuevo buffer**. No significa que ese evento haya sido audible.
- Los dos reciben eventos de ambos caminos para correlacionarlos. Un decode lento no congela prematuramente el circular MMR.
- MmrLost identifica el bloque antiguo realmente retirado por drop-oldest, distinto del nuevo bloque que provocó la saturación. MmrPop/Context y el span MmrHeld permiten ver el bloque fuera de la cola, esperando controles o entrando en acumulación/feed.
- ResetRequest conserva generación de control, generación de cola y flushed acumulado; Reset mide la llamada vendor efectiva. Solicitudes agrupadas no se convierten en resets ejecutados artificialmente. El reset se sigue ejecutando desde fetch con try_lock; no se cambia la coordinación.
- El EOF y el MMR se observan sin reordenar ni reconstruir referencia. La generación/seq del contexto feed es el último bloque entregado al acumulador; **no se inventa una correspondencia 1:1 entre bloques de 10 ms y chunks vendor de 1024 frames**.

`overwritten_pre` cuenta historia reemplazada antes de congelar, `omitted_frozen` eventos posteriores fuera de esa captura y `suppressed` disparos adicionales. Ninguno representa pérdidas PCM. Los agregados de spans y contadores normales continúan tras congelar el circular. Cada boot tiene su propio epoch; no se concatenan CPU/generaciones de arranques diferentes.

## Formato y publicación

Los tags son SchedTrace (eventos y ventana), SchedSpan, SchedTask, SchedTrigger y SchedHeap. `k` sigue el enum de `main/audio/scheduling_model.h`, archivado junto al firmware; no reutiliza los números StreamTrace de B.

- Un span tiene entrada `c=0` y salida `c=1`, con `a=pared_us`, `b=ejecutándose_us` al salir. InputLock `c=2` marca el resultado booleano de try_lock en `a`.
- Receive aceptado: `a=id`, `b=profundidad`; `c=1` con id=0 es observación de cola al retirar, `c=2/3` son rechazo por capacidad/parada-generación.
- DecodeStart: `a=id`, `b=edad_us`, `c=profundidad suministrada` (en esta llamada vale cero); su agregado usa wall para edad, no para tiempo de decode.
- MmrCounters: `a=drop`, `b=expired`, `c=rejected`; MmrQueue: `a=flushed`, `b=profundidad`, `c=high_water`. MmrPush: profundidad/aceptado/delta drop. MmrPop: campos `b/c` indican reset/control pendientes.
- PcmSource: `a=valores`, `b=generación del bloque`, `c=todo cero`. PcmPush/PcmPop conservan profundidades y contexto; no usan el schema de spans.
- Los timestamps de evento se ordenan por `us`, no por impresión tardía. `eof_us` es un campo independiente de 64 bits. Las decisiones MMR se copian bajo su lock original y los registros se generan después de liberarlo: el timestamp de observación puede retrasarse si hay preempción entre ambos. No es una marca dentro del vendor ni el instante físico DMA; el EOF se conserva por separado. Los registros de tareas incluyen core0_us/core1_us y CPU acumulada por epoch; restar snapshots del mismo epoch y dividir por su pared da ocupación aproximada de esa ventana.

Publicación cada 200 ms de **hasta dos eventos por circular**: máximo cuatro, unos 20 eventos/s sumando ambos; no una ráfaga global permanente. Un circular lleno tarda aproximadamente 38,4 s en drenarse si no hay demora de UART. Inventario/agregados se publican aproximadamente cada cinco segundos, sin mantener locks durante formato/UART. Se conserva el flood AFE del baseline: puede perturbar la medida y no se oculta.

Se publican `inventory_us`, `hook_max_us`, `hook_sum_us` y `record_max_us`. Los tiempos de hook son del cuerpo bajo lock, **no incluyen su espera cross-core ni toda la entrada/salida**; son una cota parcial de coste, no CPU total del profiler. `record_max_us` incluye adquisición de sus locks y escritura en los circulares, hasta justo antes de liberar el último lock. Evaluar también duración real de ventanas/UART y CPU del publicador. No hay un porcentaje de sobrecarga medido en S3 todavía. Los hooks recorren como máximo 32 slots y las operaciones por evento son constantes, con dos copias de 48 B a PSRAM. A 1000 observaciones/s eso supondría unos 96 kB/s de datos de evento (estimación de tráfico, no medida CPU ni tasa real). Limitar a 20 eventos/s deja más margen UART a 115200 8N1 (~11520 B/s teóricos) junto a los avisos vendor; el inventario y las líneas agregadas también consumen ese presupuesto y hay que medir su duración real.

## Archivos, memoria y compatibilidad

Archivos nuevos: `audio/scheduling_model.h`, `scheduling_trace.h`, `scheduling_kernel_hooks.h`, publicador propio de placa `scheduling_report.cc` y `scripts/tests/test_phase2f.py`. Se amplían condicionalmente AudioService, AfeAudioEngine, observación de estado Application, modelo MMR, códec de esta placa, Kconfig/CMake/config.json y la comprobación de selección de variantes. Se preservan protocolos y otros dispositivos.

Memoria obtenida con compilador S3 y mapa final:

| Recurso | Tamaño |
| --- | ---: |
| Event | 48 B |
| FlightRecorder | 18472 B; dos = **36944 B PSRAM**, reservados una vez |
| Scheduler, 32 tareas | 2336 B internos |
| Queue MMR con metadata diagnóstica | 11904 B, +24 B; **misma capacidad 12** |
| Stack de nuevo publicador | 4096 B internos + TCB; no modifica stacks existentes |
| DIRAM estática total | 161533 B; +9020 frente a 2C, +4892 frente a B |

No hay asignación por evento/bloque en el observador. Los 24 slots de asociación de paquetes, contextos por tarea, estadísticas e inventario son estáticos y quedan incluidos en el mapa. PSRAM y stack/TCB nuevos son reservas runtime adicionales, **no están descontados de DIRAM estática ni son heap/HWM físicos**. El modelo tiene constantes de capacidad y cuenta agotamiento; no crece para ocultar pérdidas.

Frames estáticos del compilador, sin callees: audio_input 112 B, audio_output 208 B, opus_codec 368 B, FeedSynchronous 112 B, IngressTask 1152 B, ProcessingTask 64 B y Reporter 240 B. Comparación 2E: 112/96/272/48/1072/32 B respectivamente. No equivalen al máximo real de stack ni autorizan ampliar stacks sin medir.

Doce métodos reales preprocesados con el perfil desactivado y Gate/Trace off son idénticos en tokens a las fuentes archivadas de 2D con esas mismas opciones. Incluyen captura, salida, bucle Opus, recepción, cancelación, feed/fetch, ingress y controles. Esto respalda que el observador apagado no cambia esos caminos; **no promete igualdad binaria** por fechas/SDK/configuración. C3/P4 usan esos caminos apagados y no enlazan símbolos del perfilador.

## Referencia SPuCAssistant, sin trasplante

Se verificaron hashes de las copias locales fijadas al commit **20926ee98ec2189bb19a58cd198fa8ba2c1b1ae7**, conservadas en el postanálisis 2E, sin consultar otra rama ni acceder al repositorio/dispositivo de nuevo. Referencia sólo arquitectónica de `components/audio_hal/audio_hal.c`, `components/esp_sr_afe/esp_sr_afe.c` y `components/snapclient_lite/snapclient_lite.c`.

SPuCAssistant protege reproducción con mixer prioridad 22/core 1 y scheduler 22/core 0; AFE de aplicación/interno solicitan 14/core 1, recepción 18/core 0. Usa reservas, prebuffer y un camino musical PCM que no demuestra resolver encode/decode Opus compartidos. En Xiaozhi, salida 4 puede estar lista pero sin PCM porque su productor Opus 2 compite con AFE 3 y tareas internas. **No se copian esos números ni buffers**; se miden CPU, espera y disponibilidad para decidir después.

Su feed/fetch reside en una tarea, con priming y espera de fetch cero cuando está disponible; hay taskYIELD y cada cuarta vuelta vTaskDelay(1 tick). Xiaozhi conserva feed/fetch separados, cola MMR y sondeo 20 ms de 2C. Ni taskYIELD garantiza servicio a tareas de menor prioridad, ni las tareas internas quedan descritas por un único campo preferred. El perfil nuevo busca observar el sistema efectivo en lugar de inferirlo de esas declaraciones.

## Pruebas y compilación reproducible

Se mantienen los tests existentes de stalls AFE de 70,8 ms, 125/300 ms, geometría MMR, saturación, edad, cancelación y reset durante feed. Nuevas pruebas ejecutan el modelo real de recorder/scheduler, migración, CPU frente a pared, reutilización de epoch, capacidad y congelación independiente de los dos circulares; usan la cola real y métodos reales Opus/ingress/reset/fetch con backend retenido y observadores activados. No emulan el scheduler Xtensa ni el DSP vendor.

Resultado final: **209 pruebas, cinco omisiones, cero fallos/errores**, 93,409 s (`host-release.log`). S3 final sin warnings C/C++ (`build-s3-delivery.log`); C3 xmini y P4 function-ev-board compilados sin warnings C/C++ (`build-c3-release.log`, `build-p4-release.log`) con fuentes comunes iguales; los dos últimos en `tmp/validation-c3` y `tmp/validation-p4`, sin utilizar el proyecto Waveshare. Los modelos se ejecutan con UBSan y warnings como errores. La regresión de formato comprueba aridad de campos publicados para evitar logs corruptos. Tras reducir la cuota final de publicación, se repitieron las siete pruebas 2F: correctas, 5,594 s (`host-targeted-delivery.log`), y se recompiló S3.

Comando host final:

```sh
source $IDF_PATH/export.sh
ASAN_OPTIONS=detect_leaks=0 PATH=/tmp/spuc-host-tools/bin:$PATH \
  python -B -m unittest discover -s scripts/tests -v
```

Las cinco omisiones son dependencias host opcionales cJSON/mbedTLS, cJSON, OpenSSL y dos tests de assets con numpy/Pillow/packaging. LeakSanitizer no funciona bajo ptrace en este entorno: sólo se desactiva **detección de fugas**, no ASan de accesos ni UBSan. La cota de memoria del observador se demuestra por estructuras/capacidades y ausencia de asignación por evento, no por LeakSanitizer físico.

Se conservan los intentos iniciales fallidos: preparación de fixtures/lista de variantes, Python de CI fuera de IDF, LeakSanitizer bajo ptrace y la comprobación de atomic<bool> no libre de locks en Xtensa. Esta última se resolvió usando la bandera de activación bajo el lock del perfilador; los callbacks no dependen de un helper atómico desconocido. También se corrigieron argumentos ausentes del informe por núcleo y se añadió su regresión de formato. Los resultados finales no se atribuyen a esos intentos. Persisten notas Kconfig preexistentes del vendor (`default False`); no se edita ESP-SR.

La compilación usa las opciones completas del configurador canónico guardadas en `controlled-options.json`, con BOARD_NAME normal. Reproducción equivalente:

```sh
source $IDF_PATH/export.sh
python scripts/build.py custom/spuc-s3-n16r8-dualmic-st7789 \
  --name spuc-s3-n16r8-dualmic-st7789-2f-scheduling \
  --language es-ES --wake-word wn9_alexa --build-options-json '{"aec_mode":"device"}'
idf.py -DBOARD_NAME=spuc-s3-n16r8-dualmic-st7789 reconfigure
idf.py build
```

La ejecución archivada evita el primer build redundante mediante `build_s3.py` y el mismo `_configure_build`, igual que 2E. No se edita sdkconfig generado manualmente. Se selecciona el perfil por config.json/Kconfig y CMake, manteniendo una sola fábrica de placa. No se promete que recompilar en otra fecha produzca el mismo SHA: se conservan fuentes, comandos, opciones, SDK, ELF y artefactos para reproducir la configuración.

## Artefacto entregado e integridad

Directorio privado: `tmp/phase2f-evidence/diagnostic-artifacts/`.

```text
Archivo: build/xiaozhi.bin
Bytes: 2611312
SHA-256: 360d632e9d6ea9beaae811c0029f6a5d953d3e984d4f5ff4df804237dafcd086
Perfil: spuc-s3-n16r8-dualmic-st7789-2f-scheduling
SKU: spuc-s3-n16r8-dualmic-st7789
Offset compilado: ota_0 / 0x20000; capacidad 0x3f0000
Espacio libre: 1517456 bytes
```

Frente a 2C: aplicación +10304 B; frente a B: +4672 B. El delta efectivo de sdkconfig respecto a 2C sólo habilita SPUC_SCHED_DIAGNOSTICS y FREERTOS_VTASKLIST_INCLUDE_COREID; trace facility y funciones de inventario ya estaban habilitadas en esa referencia. No cambia AEC, prioridades, frecuencia SPI ni colas. Tabla, assets y dependencies.lock se contrastan con 2C.

Se archivan imagen, ELF, mapa, configuración, CMakeCache/compile_commands, tabla/auxiliares e índices SHA. **No se entrega ni regenera un combinado**: un merged-binary antiguo de build no representa este perfil. El desensamblado confirma callbacks en IRAM y llamadas directas a IRAM/ROM, sin dependencias directas de código flash en esos callbacks; es una comprobación estática, no certifica la totalidad de la temporización bajo caché desactivada.

Waveshare conserva los cuatro hashes protegidos de configuración/build/lock y su edición local anterior. Firmware B instalado y recuperación 2C mantienen sus hashes. No se ejecutó ninguna orden de puerto, reset, lectura de flash o monitor durante 2F. Los logs que imprimen ejemplos automáticos de flash al terminar IDF **no son órdenes ejecutadas**.

## Procedimiento físico futuro y criterios de lectura

Requiere autorización independiente de instalación **de este hash** y de captura. Antes: identidad/USB/MAC, particiones reales, aplicación exclusivamente, preservación NVS/OTA/assets y disponibilidad de B/2C. Ninguna autorización anterior se reutiliza para instalar 2F.

Tener al usuario listo antes de abrir UART. Un propietario y un descriptor durante toda la ventana, lectura continua mientras espera respuestas; usar el monitor ya preparado, nunca capture_follow/reapertura. Registrar apertura/reset acordado, arranque, arm y etapas. Separar cualquier POWERON asociado a la apertura y los epochs. Si termina el límite, cerrar y declarar incompleto; no prolongar mediante otra apertura automática.

Medir aproximadamente 30 s de espera, consulta breve/cierre, explicación larga, música 20–30 s, interrupción inequívoca **mientras aún habla** y petición nueva; confirmar expresamente ausencia de fragmentos anteriores y cierre sin END. Marcar frase/momento de cada corte. Mantener al menos 60 s al final para drenar circulares congelados e inventario. Parar ante excepciones, watchdog, pérdida sostenida o entrecortado extremo; no hacer rollback automático.

Leer primero saturación MMR y ControlWait/MmrHeld, después inicio/final de reset/control y feed/fetch con sus CPU y esperas. No llamar feed a cada Pop ni contabilizar flush como drop. Para TX seguir id aceptado→DecodeStart→Decode→PcmPush/Pop→Output→Write, asociando generaciones y spans encode concurrentes. Usar prioridad efectiva frente a base e inventario ESP-SR como evidencia contextual; una inversión requiere dueño/espera y no queda demostrada por un máximo de Ready aislado.

Aceptar el perfilador como útil sólo si sus propios costes (`inventory_us`, hook/Record, CPU del publicador, agotamientos y duración UART) permiten interpretar la misma carga sin generar una nueva regresión. Una mejora/empeoramiento respecto a B no se atribuye automáticamente al firmware de referencia: el observador altera el sistema. Faltan medidas físicas 2F, historia completa de Ready/Blocked, dueños de mutex, separación de ISR de CPU de tarea y un detector eléctrico de underrun. Este encargo entrega instrumentos y criterios para resolver esas hipótesis, no una causalidad ya medida ni cambios definitivos de planificación.
