# Fase 2E — Aislamiento offline de la regresión TX

## Conclusión y alcance

**La causa física de la regresión 2D no queda demostrada.** Se ha identificado
un mecanismo reproducible de bloqueo del avance de decode por el trabajo de
encode en su misma tarea, y tres diferencias a controlar: FetchGate, trazas y
**BOARD_NAME anunciado al servidor**. Las variantes finales A/B aíslan las dos
primeras, manteniendo BOARD_NAME igual al 2C instalado.

No se ha abierto el puerto ni modificado el dispositivo. Sigue instalado 2C;
su binario archivado `tmp/phase2d-evidence/installed-2c/build/xiaozhi.bin` mantiene
SHA-256 `7ac9aed35d9f2577abf128647085bc454b198289337ba516d6fd9f7bc25c4925`.
No se cambian buffers, prioridades, afinidades, parámetros acústicos, protocolos,
modelos ni pantalla. Sin push/merge. Waveshare permanece intacto.

Se leyeron 2C-validacion, 2D, 2D-validacion y 2C-restauracion. La recuperación
humana al restaurar 2C respalda una regresión asociada a 2D, pero esas pruebas
no fueron una comparación de idéntica carga/servidor. La aceptación de 2C conserva
la reserva de un corte musical inicial y avisos AFE conocidos.

## Comparación exacta 2C → 2D

Fuentes archivadas contrastadas en `tmp/phase2c-evidence/sources/` y
`tmp/phase2d-evidence/source-snapshot/`; diff en `tmp/phase2e-evidence/2c-2d.patch`.
Los fuentes runtime actuales coinciden con el archivo 2D; **2E no los modifica**.

| Dimensión | 2C | 2D |
| --- | --- | --- |
| Opciones SDK efectivas añadidas | Ninguna | SPUC_AFE_FETCH_GATE=y, SPUC_TX_TRACE=y |
| BOARD_NAME / SKU | spuc-s3-n16r8-dualmic-st7789 | spuc-s3-n16r8-dualmic-st7789-2d |
| Espera de salida vendor | 20 ms | 100 ms si hay indicación/feed en curso |
| Fetch sin feed nuevo | Sondeo mientras está activo | Notificación/espera acotada de 20 ms |
| Feed / reset / terminación | Ingreso asíncrono 2C | Indicaciones y avisos; drenaje tras desactivación y cierre coordinado |
| TX/RX | Diagnóstico acumulado 2C | Timestamps, contadores, circular de 128 eventos, lock común y análisis DMA |
| Pantalla, MMR y acústica | Configuración validada | Sin cambio |

La diferencia de sdkconfig es exactamente las dos opciones anteriores; no hay
cambio oculto de Opus, AEC, reloj, buffers o prioridad. Sin embargo, sdkconfig
no contiene BOARD_NAME: el CLI pasa `-DBOARD_NAME=<nombre de variante>` a CMake.
`Board` lo imprime como SKU y `WifiBoard::GetBoardJson()` lo anuncia como name.
Los boots archivados confirman ambos valores. Es un cambio de metadatos observado,
aunque los fuentes de transporte/protocolo permanecieran intactos.

En `AudioService`, las adiciones 2D son observadores bajo SPUC_TX_TRACE.
Se preprocesaron los métodos reales OpusCodecTask, AudioOutputTask, ResetDecoder,
PushPacketToDecodeQueue y Application::SetDeviceState: **2C == ambos flags off == A**
en tokens de esos métodos; **B == 2D**. En el motor con ambos flags off sólo quedan
formato y quitar llaves de un if de una instrucción respecto a 2C. El booleano
local añadido en OnReceived conserva el resultado y el incremento del mismo Push.
No se ha reconstruido una supuesta equivalencia byte a byte de todo 2C.

Los nuevos archivos 2D son `afe_fetch_gate.h`, `stream_trace_model.h`,
`stream_trace.h` y el publicador de placa `stream_trace_report.cc`. El resto del
diff inserta hooks guardados, opciones y un perfil de compilación. La comparación
incluye también el cierre de tareas, no sólo el timeout de fetch.

## Planificación y exclusión mutua

| Tarea | Prioridad | Afinidad | Stack reservado | Trabajo/esperas relevantes |
| --- | ---: | --- | ---: | --- |
| audio_input | 8 | core 0 | 6144 B | Read I²S y copia MMR; sin feed síncrono |
| afe_ingress | 3 | core 0 | 4096 B PSRAM | Cola, controles, input_buffer_mutex y feed vendor |
| audio_afe | 3 | Sin afinidad | 4096 B PSRAM | Reset/controles, fetch, VAD/WakeNet y callbacks |
| opus_codec | 2 | Sin afinidad | 24576 B | Un decode y después un encode en cada vuelta |
| audio_output | 4 | Sin afinidad | 4096 B | Cola PCM y escrituras I²S fuera de audio_queue_mutex |
| Daemon diagnóstico FreeRTOS | 1 | Configuración SDK | Existente | Publica cada aproximadamente 5/10 s |

AFE puede crear tareas internas adicionales. El header SDK declara core/prioridad
preferidos para SE; esta placa no los fija. El compilador confirma offsets
116/120 y el desensamblado de afe_config_init inicializa core 0/prioridad 5;
esto identifica defaults del SDK, no una medida de las tareas finalmente creadas
ni de su CPU. Se conservan layout y extracto del inicializador como evidencia.
No se confunde el daemon FreeRTOS con esp_timer.
Las prioridades y afinidades de la tabla son las mismas en 2C, A, B y 2D.

- **audio_queue_mutex:** protege colas y generaciones. Se libera antes de
  decode, encode e I²S. Paquetes en decode no garantizan que opus_codec esté
  disponible: puede estar dentro del encode anterior, desplanificado, adquiriendo
  otro mutex, configurando decoder/resampler o atendiendo callbacks.
- **decoder_mutex:** serializa decode, reset y cambios de decoder. ResetDecoder
  toma primero audio_queue_mutex y luego decoder_mutex. Opus libera decoder_mutex
  antes de volver a tomar audio_queue_mutex: no aparece un ciclo de esos dos
  locks en los caminos revisados. Un reset sí puede bloquear legítimamente.
- **input_buffer_mutex:** lo mantiene ingress durante feed. Fetch usa try_lock
  para reset/controles; si falla sigue drenando para no bloquear feed. No es
  el mutex de las colas Opus. La coordinación se conserva en A.
- **ingress_lock/history_lock:** secciones críticas para copias acotadas y
  metadata; nunca incluyen feed o espera I²S. Las colas MMR siguen en 12 bloques.
- **stream_trace::lock:** spinlock compartido por tareas e ISR. Hay caminos
  audio_queue/decoder/history → trace. El publicador libera trace antes de
  log y no adquiere aquellos mutex mientras lo mantiene. No se encuentra un ciclo
  inverso de locks, pero sí contención e interrupciones inhibidas durante cada
  sección crítica, sin herencia de prioridad del spinlock.

El pthread mutex de IDF 6.0.3 usa xSemaphoreCreateMutex; FreeRTOS ofrece herencia
de prioridad en ese tipo de mutex. Eso no garantiza deadlines ni resuelve que
Opus de prioridad 2 compita con trabajo de mayor prioridad en ambos núcleos.
La condition_variable local usa un semáforo por waiter. No se hallan referencias
TaskNotify en los símbolos sin resolver de la biblioteca AFE examinada; no hay
prueba de colisión de notificaciones, y los internals privados completos no se
emulan. No se demuestra una inversión de prioridad de 100 ms sólo por la tabla.

## Qué puede cambiar FetchGate

Antes de feed se añaden ceil(feed/fetch) indicaciones (1024/512 = 2), limitadas
a cuatro, y se notifica a fetch; al terminar se notifica otra vez. Sin trabajo
se espera como máximo 20 ms. Mientras feed está en curso se permite drenar aunque
las indicaciones se agoten o la sesión se desactive. La disponibilidad no se
consulta al vendor: son indicaciones de planificación, no un contador de salida.

El timeout real pasado al vendor cambia de dos a diez ticks (100 Hz), 20→100 ms.
Esto modifica el patrón de bloqueo/despertar, la interacción con locks internos
y el reparto de CPU, además de retirar el flood de logs. No se puede equiparar
ese timeout con 100 ms de CPU consumida. Las llamadas de feed y fetch suceden
sin ingress_lock tomado. Reset invalida indicaciones tras serializarse con feed;
las generaciones siguen rechazando resultados de una sesión anterior.

Las pruebas 2D de feed lento, drenaje, reset en curso, generaciones y cierre
limpio pasan también en la suite 2E. Cubren el contrato de la aplicación con un
shim; no prueban la planificación ni los locks internos de ESP-SR real.

## Coste y alcance de las trazas

B mantiene exactamente las trazas 2D, sin corregirlas ni reducirlas para evitar
cambiar el objeto del experimento. Trabajan bajo un lock común con acumulados,
un circular de 128 y muestreo de los primeros 16 eventos ordinarios por tipo y
generación. No hay malloc ni UART en Record/ISR. Write registra también intervalo;
FirstPcm y WriteInterval usan recursión interna acotada, sin readquirir el lock.

El callback TX recorre hasta 320 PCM16 para clasificar ceros, antes de adquirir
trace::lock: hasta 32.000 comparaciones/s con cadencia nominal de 10 ms. Sigue
siendo trabajo adicional en ISR. El publicador copia/reinicializa 456 B de stats
bajo lock, después imprime fuera de él y extrae hasta 16 eventos. Su mayor carga
UART no es una espera ejecutada directamente por Opus, pero puede contender por
recursos globales. No se ha medido el coste en ciclos ni el máximo de espera
cross-core; tampoco se demuestra que cueste 100 ms.

Las marcas Receive se toman bajo audio_queue_mutex y **antes** de rechazar una
cola llena; incluyen sonidos locales. Decode mide pared dentro de la función,
excluye su mutex previo y no separa CPU de preempción. Output no es el instante
analógico; DMA cero puede ser silencio legítimo. Sobrescrituras y muestreo
impiden reconstruir cada corte. Estos límites se mantienen en B.

## Evidencia física previa y experimento host

En 2D hubo 583 Receive frente a 391 Decode en unos 35 s de física cuántica;
PCM quedaba en cero tras cada pop y decode tiene capacidad 20. Hubo huecos de
100–155 ms con I²S individual alrededor de 10 ms. El episodio monotónico
94.030.148→94.150.545 µs separó dos Output de 60 ms mientras había paquetes
esperando. El siguiente decode sólo duró 6,49 ms: gran parte del hueco fue antes
de entrar en esa función. Es evidencia de servicio tardío local, no una medida
exacta de CPU ni un contador de underrun.

`test_phase2e.py` extrae **OpusCodecTask y PushPacketToDecodeQueue reales**.
Un encoder shim queda retenido por condition_variable 125 ms. En paralelo se
consumen PCM, se reciben 20 paquetes y corre una tarea host que compite por CPU.
El siguiente paquete se rechaza; mientras encode no vuelve, decode no progresa.
Al liberar, se recuperan las 21 entregas esperadas y las tareas terminan. Se
prueba con hooks trace off y on, usando el modelo de eventos real y un mutex host.
Capacidades del shim: decode 20, PCM 2, send 40, como producción.

Resultados reproducibles en la suite: pared del encoder aproximadamente
**125,25 ms**, CPU de ese hilo **0,039–0,047 ms**. Demuestran que pared y CPU no
son intercambiables y que el head-of-line blocking es posible en el bucle real.
**El encoder fue retenido deliberadamente**, no se midió Opus vendor. La tarea
competidora no emula el scheduler SMP, prioridades ni afinidades ESP32; esto no
prueba que encode ni FetchGate causaran el corte físico.

Hipótesis respaldada: disponibilidad de paquetes junto con servicio local tardío.
Pendientes: encode, mutex, desplanificación por AFE, sobrecarga de trace y efectos
de logging. No respaldados como explicación única: sólo falta de paquetes de
red o una escritura I²S bloqueada 155 ms en el episodio descrito. Un deadlock
permanente no concuerda con recuperación y ausencia de watchdog, pero el análisis
no certifica todos los caminos privados del SDK.

## END y cierre de sesión

No se cambió el control de cierre ni los fuentes MQTT/WebSocket/Protocol entre
2C y 2D. El hook StateChanged observa la transición ya aceptada. Un texto TTS
END no equivale a un mensaje MQTT goodbye. En la captura original 2C hubo goodbye
a 144,198 y 344,698 s y cierre a idle; en la captura 2D fallida no aparece ese
mensaje y el usuario oyó END. Tras restaurar 2C confirma cierre correcto.

El distinto SKU es una diferencia real anunciada al servidor y otro posible
factor externo que antes no se había aislado. No se demuestra que cambiase la
configuración del servidor ni que causase END o los cortes. Las variantes finales
mantienen el SKU normal para controlar esa variable, sin modificar el protocolo.

## Variantes finales, configuración y construcción

| Perfil | Gate | Trace | Sondeo | BOARD_NAME efectivo |
| --- | --- | --- | --- | --- |
| 2C instalado | off | off | 20 ms | spuc-s3-n16r8-dualmic-st7789 |
| A: 2e-a-fetchgate | on | off | Según Gate, 100 ms vendor | El mismo de 2C |
| B: 2e-b-trace | off | on | 20 ms | El mismo de 2C |

Cada perfil difiere de la configuración 2C sólo en **una opción**; A frente a B
difiere en ambas por diseño. Se fijan ambas explícitamente. Flags AEC/SE, WakeNet,
idioma es-ES, 16 kHz, LCD modo 3/1 MHz sin patrones, buffers, tareas y dependencias
se conservan. Las fuentes runtime comunes son idénticas en A y B y a 2D.

Hay dos entradas de perfil en config.json. El build CLI convencional cambia su
BOARD_NAME; sus primeras compilaciones están en `preliminary/` y **no son los
artefactos finales de comparación**. La versión final usa las opciones completas
emitidas por ese CLI y su mismo configurador `_configure_build`, pero pasa el
BOARD_NAME de 2C. `controlled_build.py`, sus opciones JSON y logs documentan el
procedimiento sin modificar el build script común ni editar sdkconfig a mano.

Procedimiento equivalente reproducible, desde el worktree y entorno IDF 6.0.3:

```sh
source $IDF_PATH/export.sh
# Sustituir el sufijo por 2e-b-trace para B.
python scripts/build.py custom/spuc-s3-n16r8-dualmic-st7789 \
  --name spuc-s3-n16r8-dualmic-st7789-2e-a-fetchgate --language es-ES \
  --wake-word wn9_alexa --build-options-json '{"aec_mode":"device"}'
idf.py -DBOARD_NAME=spuc-s3-n16r8-dualmic-st7789 reconfigure
idf.py build
idf.py merge-bin
```

La ejecución realizada evita compilar dos veces: `controlled_build.py a`/`b`
reutiliza las opciones del CLI, configura y construye una sola vez cada final.
Se archiva A antes de configurar B. `archive_build.py` guarda imágenes, ELF, mapa,
sdkconfig, CMakeCache, compile_commands y SHA-256; verifica el BOARD_NAME normal.
Fechas de compilación y hashes ELF/imagen son metadatos de cada build; no se
promete igualdad binaria al recompilar en otra fecha. Se preservan SDK, fuentes,
opciones y artefactos para reproducir la configuración.

### Artefactos finales y SHA-256

Directorios relativos a `tmp/phase2e-evidence/`; aplicación en `build/xiaozhi.bin`.
**No usar los de preliminary/** para este ensayo de una sola dimensión.

| Perfil | Directorio | Bytes de aplicación | DIRAM estática usada |
| --- | --- | ---: | ---: |
| Referencia 2C | Archivo conservado en installed-2c | 2.601.008 | 152.513 |
| A | a-artifacts | **2.601.408** | **152.513** |
| B | b-artifacts | **2.606.640** | **156.641** |

A, `spuc-s3-n16r8-dualmic-st7789-2e-a-fetchgate`:

```text
ad09877ff6e7a76213f247eaa0958579dd92cb2dd64228baaaee0a521adb992d
```

B, `spuc-s3-n16r8-dualmic-st7789-2e-b-trace`:

```text
c35d316f7a6524016355d297ce97c03d7d64e743c0469e756d3078fc4fe2bfe7
```

Ambas caben en ota_0 de 0x3f0000 en 0x20000; libres 1.527.360 B (A) y
1.522.128 B (B). Estos son offsets **compilados**, sin consultar la placa en 2E.
Los hashes por archivo constan en `sha256.json` y el manifiesto general.
Comandos de compilación A/B idénticos, con BOARD_NAME normal verificado en ambos
CMakeCache: la diferencia funcional de configuración reside en los dos flags
SDK según la matriz. Appdesc/ELF/fechas son metadatos de compilación.

A crece 400 B de imagen frente al binario 2C y conserva DIRAM estática usada.
B crece 5.632 B de imagen y 4.128 B de DIRAM. En B los símbolos trace ocupan
3.656 B de modelo + 456 de instantánea + 8 de lock; en A esos símbolos no existen.
Gate añade estado pequeño al objeto AFE, sin nuevas tareas ni colas PCM; no se
presenta como un heap libre medido. No hay medición CPU/PSRAM libre ni HWM runtime.

Se compilaron objetos privados con los comandos del firmware y `-fstack-usage`,
fuera del build y sin cambiar el binario, para revisar frames estáticos:

| Función | Frame A / B |
| --- | ---: |
| AudioInputTask | 112 / 112 B |
| AudioOutputTask | 96 / 96 B |
| OpusCodecTask | 272 / 272 B |
| FeedSynchronous | 48 / 48 B |
| IngressTask | 1.072 / 1.072 B |
| ProcessingTask | 32 / 32 B |
| LogDiagnostics | 288 / 288 B |
| stream_trace::Report | No compilado / 96 B |

Un frame no suma callees, callbacks, ISR ni SDK vendor: no certifica el margen
real de stack ni reemplaza high-water marks. Reservas de tareas siguen idénticas.


## Pruebas y comprobaciones

- Suite host completa: **197 pruebas, cinco omisiones, cero fallos/errores**,
  117,770 s, `host-full.log`. Incluye concurrencia AFE 2C/2D, MMR lento de 70,8 ms
  y pausas mayores de 100 ms, cancelación y la nueva prueba Opus con trace off/on.
- Primera prueba nueva requirió completar un typedef y un tipo sin signo del
  shim; `host-targeted.log` conserva ese fallo de preparación. La suite final pasa
  con C++23, UBSan y warnings como errores. El shim no es el vendor ni FreeRTOS.
- S3 A/B finales: compilación y empaquetado correctos; se conservan también los
  preliminares que motivaron controlar SKU. No se instalan.
- C3 xmini y P4 function-ev-board: `idf.py build` correcto en snapshots aislados.
  Fuentes comunes idénticas al worktree, flags SPuC desactivados. No se recompila
  ni modifica el proyecto Waveshare.
- sdkconfig final: delta A/2C sólo Gate; B/2C sólo Trace. Particiones, assets y
  dependencies.lock coinciden con 2C. Se contrastan offsets y componentes de cada
  combinado offline, tamaño de aplicación, checksum y hash de imagen.
- Un factory `create_board()` por S3. A no debe contener modelo/publicador trace;
  B sí. Se verifica CMakeCache y comandos de compilación para controlar SKU.
- Formato del fixture nuevo y `git diff --check` correctos. No hay cambios de
  fuentes runtime, protocolos, GPIO ni acústica en esta fase.

## Comparación física posterior, no autorizada ni ejecutada aquí

Conservar 2C como referencia funcional y evidencias 2D. Cada instalación A/B
requiere autorización específica para su **hash final**, identidad S3/MAC/USB,
tabla real y escritura de aplicación únicamente. Las etiquetas de perfil del
archivo son distintas, pero ambas anunciarán el SKU normal por control experimental.

Repetir la misma voz, texto y volumen con red/servidor estables: idle, hora,
física cuántica, música breve, interrupción y despedida. Anotar instante/frase de
cada corte y si vuelve audio antiguo; registrar por separado END y goodbye.
Capturar arranque, warnings/fetch_waits, MMR y RX, heap y duración real. Detener
actividad de audio si reaparecen cortes extremos, excepciones o pérdidas sostenidas;
no compensarlos con cambios de prioridad/buffers ni otra escritura automática.

A no publica trazas TX por diseño: su calidad se compara por observación o
registro externo de audio, además de los contadores 2C. B permite correlacionar
Receive/Decode/PCM/Write y descriptores, conservando las limitaciones del circular.
No introducir instrumentación extra en A durante esa comparación. Guardar las
sobrescrituras y no equiparar ceros a underruns.

- Si sólo A empeora: Gate/planificación asociada gana respaldo.
- Si sólo B empeora: trazas/contención/logging ganan respaldo.
- Si ambos son correctos y 2D falla: considerar interacción o el SKU externo, sin
  separarlos causalmente por esa sola observación.
- Si ambos empeoran: no adjudicar una causa única; revisar carga y configuración
  externa y comparar con la misma referencia 2C.

Para identificar CPU real posteriormente haría falta un perfil de tiempo por tarea
junto a paredes de vuelta Opus/encode/mutex, o trazado externo. Añadirlo ahora a
estos binarios cambiaría el experimento. No se ha realizado y las simulaciones
no sustituyen esa medida.
