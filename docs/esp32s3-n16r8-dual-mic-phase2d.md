# Fase 2D — Espera AFE y trazas TX/RX

## Alcance y estado

Preparación local en `dev/esp32s3-n16r8-dual-inmp441-aec`. No se ha abierto el
puerto serie, flasheado, publicado ni fusionado nada en esta fase. El dispositivo
conserva la aplicación 2C instalada. La reducción real de avisos AFE, los dos
descartes RX aislados y el microcorte TTS requieren una medición posterior.

Se han leído los informes 2C y 2C-validacion. Referencia física: aproximadamente
416 s, dos pérdidas RX, MMR sin drop/expired/gaps, edad máxima 83.019 µs,
14.848 avisos vendor y 14.706 fetch_waits. El microcorte se oyó al comienzo de
la explicación de física cuántica; no hay prueba de un underrun que lo explique.

Antes de reconstruir se conservó una copia identificada de 2C en
`tmp/phase2d-evidence/installed-2c/`, además del original de fase 2C.
SHA-256 de su aplicación: `7ac9aed35d9f2577abf128647085bc454b198289337ba516d6fd9f7bc25c4925`.
Las evidencias de esta fase están bajo `tmp/phase2d-evidence/`, ignorado por Git.

## Causa del sondeo y solución delimitada

En 2C, `audio_afe` llamaba a `fetch_with_delay(...,20 ms)` mientras el AFE
estaba activo aunque no hubiese un feed nuevo. La captura y `afe_ingress`
continuaban por separado. Un feed medido de 70,8 ms excedía ese intervalo; los
resets y controles también podían dejar el ring sin salida. El aviso vendor
significa que la espera de fetch terminó sin salida, no demuestra una pérdida
MMR. La correspondencia entre cada aviso histórico y cada transición concreta
no se puede reconstruir con las trazas antiguas.

Se inspeccionó el interfaz local de ESP-SR 2.4.7 (`esp_afe_sr_iface.h`). Ofrece
feed, tamaños de bloque, fetch con espera y reset; no expone una consulta pública
fiable del número de salidas pendientes. El porcentaje de ring libre de un
resultado no permite consultar disponibilidad antes del siguiente fetch.
No se modifica ESP-SR ni se desactivan sus logs.

La nueva opción `CONFIG_SPUC_AFE_FETCH_GATE` usa `FetchGate`, protegido por la
misma sección crítica breve del ingreso. Antes de entrar en feed se concede
una indicación de trabajo y se notifica a `audio_afe`; al terminar se vuelve a
notificar. Sin indicaciones ni feed en curso, fetch espera una notificación,
con revisión cada 20 ms de controles y terminación. No llama al vendor en ese
estado vacío. Las notificaciones pueden agruparse: las indicaciones persistentes
bajo el lock evitan depender de contar cada despertar.

Las indicaciones son una estimación por geometría feed/fetch, limitada a cuatro;
no son una garantía de disponibilidad del ring privado. Mientras un feed está
en curso, fetch puede seguir drenándolo aunque se hayan agotado las indicaciones
o se haya desactivado la sesión. Esto evita un interbloqueo si el feed espera
espacio de salida. Ninguna llamada SDK, espera ni log se ejecuta bajo ese lock.

Para una llamada justificada al vendor, la espera máxima es 100 ms: cubre los
70,8 ms observados, un tick de 10 ms y margen de despacho. Sólo cambia la espera
de salida AFE de esta variante; no cambia timeouts I²S, tamaños de buffers,
prioridades, afinidades ni parámetros acústicos. Una espera más larga que ese
presupuesto sigue devolviendo un fallo real, visible en el vendor y en
`fetch_waits`. Las pruebas incluyen feed de 125 ms, superior al presupuesto.
No se afirma que desaparezca todo aviso de warm-up o de un fallo auténtico.

Reset sigue perteneciendo a fetch y usa try_lock del mutex de feed. Si feed está
en curso no espera ese mutex: continúa drenando. Al obtenerlo, limpia PCM y ring
vendor y retira indicaciones antiguas. La generación y `reset_pending` rechazan
el resultado anterior a cancelación; no cambia la cola MMR ni su política.
En terminación, fetch permanece disponible hasta que ingreso confirma su salida;
luego se aparca y el propietario elimina la tarea antes de liberar el AFE.
La salida depende de que el SDK cumpla su contrato de espera acotada; una
avería vendor que bloquee feed para siempre queda fuera de lo demostrable en host.

## Instrumentación TX y transiciones RX

`CONFIG_SPUC_TX_TRACE` habilita un modelo estático con 128 eventos, contadores
por ventana y timestamps monotónicos de `esp_timer_get_time()`. Cada evento
incluye generación de reproducción, estado, valor y auxiliar. No hay asignación
por evento. La generación de entrada se registra separadamente al reset de sesión.

No se imprime desde ISR, captura, Opus, feed ni salida. El informe existente del
códec, cada cinco segundos desde el timer de baja prioridad, toma una instantánea
breve y publica agregados y como máximo 16 eventos. El buffer conserva los últimos
128 y cuenta explícitamente las sobrescrituras; no es una traza exhaustiva.
Los eventos ordinarios se limitan a las primeras 16 muestras por tipo/generación.
Cambios de estado, generación, captura y anomalías RX permanecen elegibles;
una ráfaga puede sobrescribir evidencia antigua sin crecer la memoria.
Los agregados sí incluyen todas las observaciones de la ventana.

| k | Significado de v / aux |
| --- | --- |
| 0 Receive | Bytes de paquete / profundidad previa de cola decode |
| 1 Decode | Duración de `esp_opus_dec_decode`, µs |
| 2 PcmEnqueue | Profundidad PCM después de encolar |
| 3 PcmPop | Profundidad PCM después de retirar |
| 4 Write | Duración de llamada I²S TX, µs / bytes escritos |
| 5 Generation | Nueva generación de reproducción |
| 6 State | DeviceState numérico |
| 7 RxDrop | Secuencia RX que produjo descarte en el anillo |
| 8 RxGap | Secuencia recibida / secuencia esperada anterior |
| 9 RxStall | Intervalo entre entradas a Read superior a 20 ms, µs |
| 10 Output | Muestras PCM entregadas al códec / generación de la tarea |
| 11 DmaZeroIdle | Descriptor todo cero, fuera de una llamada OutputData |
| 12 DmaZeroBusy | Descriptor todo cero durante OutputData |
| 13 DmaNonzero | Descriptor con algún valor no cero |
| 14 FirstPcm | Primera recepción hasta primera entrega PCM al códec, µs |
| 15 WriteInterval | Intervalo entre finales de llamadas I²S, µs |
| 16 Capture | Activación/desactivación RX real, valor booleano |
| 17 OutputEnable | Estado lógico de salida, valor booleano |
| 18 InputGeneration | Generación de control AFE tras ResetInputSession |

Cada agregado informa `n`, `sum`, `min`, `max`; las profundidades no son tiempos.
`RxDrop` y `RxGap` se añaden junto al incremento real del contador, sin alterar
su significado. Un `RxStall` no demuestra una pérdida: permite correlacionarla
con estados, resets y pausas del consumidor. No se reclasifican los dos descartes
2C como intencionados ni se modifica el reinicio de RX.

Limitaciones: Receive se toma en la entrada de AudioService bajo su mutex, no en
la llegada física UDP/MQTT. Incluye todo audio recibido, también música, sin
alterar transportes. FirstPcm mide entrega al códec, no el primer sonido analógico;
no incluye la demora posterior en DMA. La generación de un callback DMA es la
vigente al observarlo, no una etiqueta incrustada en cada descriptor. Un cero
puede ser silencio del contenido o auto-clear del driver. Busy sólo indica una
llamada OutputData en curso: no demuestra por sí solo que falte audio útil.
Los timestamps de eventos concurrentes deben ordenarse para correlacionarlos;
el orden de inserción se decide al adquirir el lock.

## Archivos y compatibilidad

- `main/audio/afe_fetch_gate.h`: indicaciones acotadas y estado feed en curso.
- `main/audio/engines/afe_audio_engine.{h,cc}`: espera, avisos feed/fetch, reset y
  salida ordenada; registro de generación de entrada.
- `main/audio/stream_trace_model.h` y `stream_trace.h`: modelo host y adaptación
  FreeRTOS/ISR, separados de las trazas pesadas 2B.2.
- `main/audio/audio_service.cc`: recepción, decode, colas PCM, entrega y cancelación.
- `main/application.cc`: observación de transiciones ya aceptadas.
- Códec de la placa SPuC y `stream_trace_report.cc`: I²S, DMA, RX y publicación.
- `main/Kconfig.projbuild` y `config.json` de SPuC: dos opciones por defecto
  desactivadas y variante independiente `spuc-s3-n16r8-dualmic-st7789-2d`.
- `scripts/tests/test_phase2d.py` y selección de variantes: regresiones.

El formato M0,M1,R, 16 kHz, referencia, AEC/SE/VAD/WakeNet y cola MMR 2C permanecen.
Tareas, stacks, prioridades y afinidades no cambian. La pantalla conserva modo 3,
1 MHz y arranque directo, con diagnósticos LCD y de filas desactivados.
Los caminos anteriores se conservan cuando las opciones nuevas están desactivadas.
No se modifica código de protocolos, MCP, credenciales, vendor ni otras placas.

## Pruebas y compilaciones

Los tests extraen métodos de producción, además de ejercitar los modelos puros:
feed lento de 70/125 ms con backpressure que exige fetch para terminar, fetch
vacío, despertar, reset con feed en curso, desactivación, generaciones y salida
ordenada. Se conservan las regresiones 2C de captura durante bloqueo de 70,8 ms,
saturación, edad, orden MMR y cancelación TTS. El registrador prueba primera
entrega PCM, reinicio de generación, cola vacía/recuperación, clasificación de
ceros, concurrencia bajo lock, capacidad y sobrescrituras. Estos shims no sustituyen
ESP-SR ni prueban su temporización en hardware.

ESP-IDF empleado: 6.0.3, instalación local `release-v6.0` (no se migra el SDK).
Compilación S3 canónica:

```sh
source $IDF_PATH/export.sh
python scripts/build.py custom/spuc-s3-n16r8-dualmic-st7789 \
  --name spuc-s3-n16r8-dualmic-st7789-2d --language es-ES \
  --wake-word wn9_alexa --build-options-json '{"aec_mode":"device"}'
```

C3 xmini y P4 function-ev-board se compilan con `idf.py build` en las copias
`tmp/validation-c3` y `tmp/validation-p4`, con fuentes comunes finales sincronizadas.
El worktree principal Waveshare no se utiliza para compilar.

Los primeros intentos host encontraron ausente el entorno temporal de C/C++ de
fases anteriores. Se descargaron y extrajeron herramientas/cabeceras en `/tmp`,
sin instalar paquetes del sistema; un intento inicial completo falló porque
faltaba también el wrapper C. La primera compilación S3 encontró que el publicador
se compilaba sin sdkconfig visible; se hizo autocontenida la cabecera de trazas cargando sdkconfig en ESP_PLATFORM (el primer intento de ordenar includes todavía falló). Se conservan
los logs de esos intentos, que no se presentan como validaciones correctas.

| Verificación | Resultado / evidencia privada |
| --- | --- |
| Suite host completa | 195 pruebas, 0 fallos/errores, 5 omisiones; `host-complete.log`, 88,393 s |
| Concurrencia tras ajustar cierre sin ingress creado | 3 pruebas correctas; `host-final-concurrency.log`, 5,486 s |
| S3 final | Correcto; `build-s3-final-verified.log`, después de retomar con `idf.py build` |
| C3 / P4 finales | Correctos; `build-c3-final-verified.log`, `build-p4-final-verified.log` |
| Compiladores C/C++ | Sin warnings C/C++ en las tres compilaciones finales |
| Formato | Nuevos archivos y códec comprobados con clang-format; cambios comunes formateados por regiones |
| Whitespace | `git diff --check` correcto |
| Imagen | ESP32-S3, 16 MB, checksum/hash de validación correctos; `image-info-final.txt` |
| Particiones compiladas, assets y lock | Idénticos a los archivados de 2C |
| Fuentes comunes C3/P4 | Hashes/contenido idénticos a los finales del worktree |
| Placa | Un único símbolo `create_board()`; diagnósticos LCD/filas desactivados |
| Waveshare | Cuatro hashes protegidos coincidentes con la referencia previa |

Las cinco omisiones son dependencias host opcionales: cJSON/mbedTLS, cJSON,
OpenSSL y dos casos de assets que requieren numpy/Pillow/packaging. Las regresiones
nuevas se ejecutaron con C++23, warnings como errores y UBSan. La suite completa
precede al último ajuste de cierre cuando no se creó ingress; después se volvieron
a ejecutar sus tres pruebas y a compilar S3/C3/P4. No se atribuyen al SDK las
propiedades temporales del backend simulado.

ESP-SR conserva notas Kconfig preexistentes sobre `default False`, y CMake detecta
herramientas opcionales host ausentes. No impidieron las compilaciones finales.
Un intento C3 previo se interrumpió al descubrir que la copia de fuentes se lanzó
desde un directorio incorrecto; las compilaciones verificadas posteriores usan
las copias sincronizadas y no dependen de aquel intento.

### Artefactos y recursos

Directorio final: `tmp/phase2d-evidence/diagnostic-artifacts/`.
Aplicación: `build/xiaozhi.bin`, **2.607.072 bytes**, offset compilado **0x20000**,
partición ota_0 de **0x3f0000** bytes (1.521.696 bytes libres).
SHA-256:

```text
8bd6b73f8326dc972c0374cd7e6debb8c100b919d5969490abdb0bbef3bd7d5c
```

`sha256.json` identifica cada artefacto y `../manifest.json` vincula fuentes,
variante, SDK y comprobaciones. Se conservan binario, ELF, mapa, configuración,
tabla de particiones y auxiliares; no se entrega una imagen combinada nueva:
la que pudiese permanecer en build no fue regenerada por el último `idf.py build`.
La futura autorización deberá referirse al binario archivado, no a build genérico.

Frente a 2C, la aplicación crece **6.064 bytes**. El mapa informa DIRAM estática
usada **156.641 bytes**, frente a 152.513 de 2C: **+4.128 bytes**. Los símbolos
reservan 3.656 bytes para Model, 456 para la instantánea de estadísticas y 8 para
el lock: 4.120 bytes. No hay cola PCM adicional, asignaciones por bloque ni nuevas
tareas; se conservan los stacks y afinidades 2C. El contador/cola MMR conserva su
capacidad y política. `size-s3.json` y `trace-symbols-final.txt` respaldan estas
cifras. El recorrido adicional de hasta 320 PCM16 por callback TX clasifica ceros;
la sobrecarga real de CPU y el margen de stack/heap en ejecución están pendientes
de medición física, no se infieren de compilar.


## Medición física posterior, aún no ejecutada

La instalación requiere autorización independiente para el hash final y una sola
escritura de aplicación. Revalidar ESP32-S3/MAC/USB/puerto libre, respaldo original,
tabla real y SHA-256; comprobar aplicación en 0x20000 y particiones coincidentes.
Preservar NVS, Wi-Fi, vínculo, OTA, bootloader y assets. No usar imagen combinada
ni erase-flash. No se ha ejecutado ninguna parte de ese procedimiento en 2D.

Capturar desde boot y confirmar 16 MB/8 MB PSRAM, geometría AFE MMR y Alexa,
`afe_ingress`, pantalla directa y ausencia de excepciones. Después medir ventanas
idle, Alexa+hora, respuesta larga, música e interrupción de TTS. Solicitar al usuario
frase y momento de cada microcorte; al interrumpir, pedir una respuesta nueva y
confirmar explícitamente que no reaparece voz anterior. Duración comparable o
superior a los 416 s de 2C, sin calibración acústica ni ajustes de parámetros.

Comparar avisos vendor y fetch_waits por segundo y por transición. No exigir cero
avisos sin analizar warm-up/fallos; comprobar que no hay fetch periódico sin feed.
MMR debe seguir sin drop/expired/gaps en las mismas pruebas; ante pérdidas
sostenidas, watchdog o memoria detenerse. Correlacionar cada RX drop/gap con
RxStall, Capture, InputGeneration y State, manteniéndolo como pérdida real.

Para TX ordenar eventos monotónicos; comparar Receive, Decode, PcmEnqueue/Pop,
Output, Write/WriteInterval y FirstPcm al inicio de cada generación. Una caída
PCM junto con ausencia de recepción apunta a disponibilidad upstream; decode
largo o retraso entre colas y Write sugiere trabajo local. DMA cero sólo respalda
una hipótesis de underrun si coincide con falta de PCM útil y un corte audible,
excluyendo silencio deliberado y transiciones. Los primeros 16 eventos no cubren
respuestas completas; las ventanas agregadas y sobrescrituras delimitan la evidencia.
No se declara eliminado el microcorte ni aceptada físicamente 2D con una compilación.
