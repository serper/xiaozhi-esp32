# Fase 2K.1 — Investigación offline: descartes MMR en el cierre y cortes durante la reproducción

**Alcance:** solo lectura de código, logs y desensamblado, más un arnés de host. No se ha tocado el
dispositivo, la UART ni la flash; no se ha modificado código de firmware ni hecho rollback. 2K.1
sigue instalada.

**Evidencias:**

- `tmp/phase2k1-close/` (con `sha256.json`):
  - arnés `close_driver.cc` y `run.py`;
  - `results.jsonl`;
  - `stream-windows.txt` y `mmr-events.txt`;
  - los scripts de análisis.
- Logs de campo: `tmp/phase2k1-physical/capture-2k1/`, más 2J.1, 2I-b, 2I-i y B como referencias.

Los dos diagnósticos se mantienen separados (§A y §B).

---

## A. Descartes MMR en el cierre de sesión

### A.1 Cronología física de los tres cierres por *goodbye* del servidor (2K.1)

| Tiempo del dispositivo (ms) | Cierre 1 (drop +18) | Cierre 2 (sin drop) | Cierre 3 (drop +17) |
|---|---|---|---|
| `listening → speaking` (ResetDecoder; cancel+1) | 682 558 | 817 988 | 1 267 888 |
| `speaking → listening` | 686 188 | 825 238 | 1 271 918 |
| `Received goodbye` (tarea MQTT) | 686 198 | 825 258 | 1 271 938 |
| `Closing audio channel` + `Set ps type 2` (tarea principal) | 686 218 | 825 268 | 1 271 968 |
| `listening → idle` | **686 498 (+280)** | **825 268 (+0)** | **1 272 278 (+310)** |
| Línea MMR anterior / posterior | 682 398 / 687 398 | 817 268 / 827 398 | 1 267 288 / 1 277 408 |
| Δ en ese intervalo | drop +18, `max` 12, flushed +14, rejected +4, cancel +1 | drop 0, flushed +3, rejected +3, cancel +1 | drop +17, `max` 12, flushed +16, rejected +4, cancel +1 |
| Pico de decode Opus en la ventana | **93,6 ms** | 10,3 ms | 9,7 ms |

En los 9 cierres de B, 2I y 2J.1, el paso de `Closing audio channel` a Idle tardó **0–110 ms**, y
MMR drop fue siempre 0.

**Límite temporal.** El contador MMR se imprime cada 5 s, así que el descarte solo queda acotado
al intervalo entre líneas, que contiene la entrada en speaking, el goodbye y el paso a Idle.
Situarlo en los 280–310 ms previos a Idle es la lectura más probable, porque se apoya en un dato
independiente: `flushed` +14/+16, es decir, el reset de sesión encontró la cola llena (12). Pero
eso es una **inferencia, no una medida**.

### A.2 Tareas y dependencias (por código; detalle en el mapa del subagente)

```
                    núcleo 0                                    sin afinidad / núcleo 1
 main (prio 10) ──Schedule──> CloseAudioChannel ──> SetPowerSaveLevel(esp_wifi_set_ps)
   │                         └─ Schedule(idle): SetChatMessage [lock LVGL ≤30 s] → SetDeviceState(Idle)
   │                            HandleStateChangedEvent(Idle): SetStatus/Clear/SetEmotion [lock LVGL]
   │                            → EnableVoiceProcessing(false) → UpdateActiveState → ResetInputSession
   │                            → EnableWakeWordDetection(true) → UpdateActiveState (+kFetchWake)
 audio_input (prio 8) ── Feed() → Queue::Push (12 bloques = 120 ms; si está llena descarta el más viejo)
 afe_ingress (prio 3) ── Pop → while(reset_pending_||afe_control_dirty_) vTaskDelay(1)
                          → FeedSynchronous [input_buffer_mutex_] → afe.feed (AEC+SE)
                                                    audio_afe ProcessingTask (prio 3, sin afinidad)
                                                     ApplyPendingReset / ApplyAfeControls [try_lock
                                                     input_buffer_mutex_; llamadas vendor]
                                                     fetch (VAD/WakeNet) → HandleVoiceResult
                                                     → PushTaskToEncodeQueue [audio_queue_mutex_]
                                                    taskLVGL (prio 1, núcleo 1): render + flush SPI
                                                     a 1 MHz (DMA); bucle activo while(flushing)
                                                     con el lock LVGL tomado
```

**Puntos de espera relevantes:**

1. La ingesta solo puede retener la cola sin vaciarla en su bucle de espera de flags, o bloqueada
   dentro de `feed()` o de `input_buffer_mutex_`.
2. Esos flags solo los limpia `ProcessingTask`.
3. La tarea principal se bloquea (no gira) en el lock de LVGL. Eso explica el retraso de Idle,
   pero **no** quita CPU a la ingesta.
4. `CancelOutput()` del codec solo señaliza (no hay I2S ni esperas), y `ResetDecoder()` retiene
   `audio_queue_mutex_` muy poco tiempo.
5. `session_close.h` no participa en un goodbye normal.

**Prioridades:** la ingesta (3) está por debajo de `audio_input` (8) y de la principal (10) en el
núcleo 0. Como en los intervalos con descarte el contador RX `drop` sigue en 0, `audio_input`
siguió ejecutándose. Por eso **se descarta una saturación del núcleo 0 a prioridad ≥ 8**. La
ingesta estaba esperando, o la desplazaron tareas de prioridad 4–7, no medidas.

**Bits de evento de 2K.1:** los flags se escriben *antes* de `WakeProcessing()` y el bit persiste
hasta que se consume, así que no se pierde ningún despertar. Si `ApplyAfeControls` o
`ApplyPendingReset` no consiguen el `try_lock`, vuelven a armar el flag y la espera pasa a 10 ms.
No encontré ninguna ruta en la que un cambio de control quede pendiente más de ~10 ms por culpa de
los créditos.

### A.3 Arnés de producción

El arnés compila los métodos reales del worktree: `Feed`, `IngressTask`, `FeedSynchronous`,
`ProcessingTask`, `ResetInputSession`, `ApplyPendingReset`, `ApplyAfeControls`,
`EnableVoiceProcessing`, `EnableWakeWordDetection`, `UpdateActiveState` y `UpdateAecState`.
Los combina con el AFE síncrono simulado, con retardos inyectables en `enable_wakenet`,
`enable_aec`, `reset_buffer`, `feed` y el consumidor.

- Escenario base: listening en realtime (procesado de voz activo, palabra de activación apagada)
  con streaming, y después la secuencia de Idle de producción, ejecutada por un hilo que hace de
  tarea principal.
- Cada combinación de escenario y modo se ejecutó 3 veces.
- `wait` es la racha máxima de la ingesta en su bucle de espera.

| Escenario | Legacy: drop / max / wait ms | Créditos: drop / max / wait ms |
|---|---|---|
| cierre normal | 0 / 1 / 10 | 0 / 1 / **0** |
| 300 ms de AFE inactivo entre las dos llamadas | 0 / 1 / 0 | 0 / 1 / 0 |
| 300 ms de bloqueo de la principal antes de Idle (LVGL) | 0 / 1 / 10 | 0 / 1 / 0 |
| `enable_wakenet` +300 ms | 39–40 / 12 / 708 | **16** / 12 / 720 |
| `enable_aec` +300 ms | 37–41 / 12 / 708 | **16** / 12 / 81–721 |
| `reset_buffer` +300 ms | 17–19 / 12 / 294–313 | **17** / 12 / 293 |
| consumidor (`HandleVoiceResult`) +300 ms | 16 / 12 / 283 | **16** / 12 / 283 |
| `feed()` +300 ms | 39–40 / 12 / 688 | **18** / 12 / 101–690 |
| 5 ciclos de activación y desactivación | 0 / 1 / 10 | 0 / 1 / 0 |
| ráfaga de `UpdateAecState` (30 × 5 ms) | **25–28** / 12 / 1193 | **0** / 1 / 0 |

**Lectura:**

1. La política de créditos **no provoca descartes por sí misma**: un cierre normal, la AFE
   inactiva o una principal bloqueada no producen ninguno.
2. Un bloqueo de unos 300 ms en el camino de `ProcessingTask` (llamadas del vendor, reset o
   consumidor) o en el `feed()` reproduce **exactamente la magnitud de campo** con créditos
   (16–18), y en legacy da **igual o más** (16–41).
3. Ante una ráfaga de controles, los créditos son **más robustos** que legacy.

Límite: el host no modela prioridades de FreeRTOS, ni la afinidad de núcleo, ni el coste real del
vendor. No puede reproducir una starvation; solo bloqueos.

### A.4 Conclusión sobre la causa

- **Demostrado:**
  - El síntoma equivale a que la ingesta no vacíe la cola durante unos 300 ms.
  - El mecanismo de espera de la ingesta, dependiente de `ProcessingTask`, convierte cualquier
    bloqueo de ese orden en 16–18 bloques perdidos.
  - Los créditos no son la causa, ni hacen el sistema más vulnerable que legacy.
- **Impacto funcional:** los bloques perdidos son audio de micrófono del final de la sesión, que
  el reset de Idle iba a descartar de todas formas (`flushed` +14/+16 en el mismo intervalo). Con
  el canal ya cerrado, no se habría enviado. El impacto es **nulo** en este caso concreto.
- **No demostrado:** qué bloqueó unos 300 ms. Hipótesis, de mayor a menor evidencia:
  1. **Un bloqueo de `ProcessingTask` en la transición a listening/Idle**, mientras la tarea
     principal espera el lock de LVGL. Encaja con el `flushed`, con la reproducción en host y con
     la simultaneidad. Lo que bloquearía ProcessingTask podrían ser las llamadas
     `disable_wakenet`/`enable_aec` del vendor, que no están medidas en hardware. Contra esta
     hipótesis: en 2J.1 el mismo bloqueo habría producido incluso más descartes, y no se vio.
  2. **Contención de CPU puntual a prioridad 4–7 o en el núcleo 1** (Wi-Fi/lwIP tras
     `esp_wifi_set_ps`, salida de audio, MQTT) que retrase a la ingesta y a ProcessingTask. El
     pico de decode de 93 ms del cierre 1 muestra que hubo starvation de tareas de prioridad baja
     en esa ventana, pero no en el cierre 3.
  3. **Una coincidencia con la carga del LCD** (render de LVGL a 1 MHz). Explica el retraso de la
     tarea principal, pero por código no frena a la ingesta (LVGL tiene prioridad 1 en el núcleo
     1). Solo podría hacerlo de forma indirecta, a través de otra tarea.

## B. Cortes audibles durante la reproducción

**Nota:** los timestamps citados (107,638 / 107,688 / 137,118 s y WriteInterval de 559 / 116 /
137 ms) **no están en las capturas que tengo**; el único `wrong sequence` de mi captura de 2K.1 es
a 1 184,598 s. El análisis siguiente es de código, más la correlación hecha sobre mis capturas.
Para correlacionar tus eventos necesito el log.

### B.1 Cola de encode

| Aspecto | Detalle |
|---|---|
| Productor | `ProcessingTask` del AFE: `HandleVoiceResult` → `output_callback_` → `PushTaskToEncodeQueue` (audio_service.cc:96 y 892), una trama de 60 ms (960 muestras) |
| Consumidor | `OpusCodecTask` (prioridad 2, sin afinidad), la **misma tarea que decodifica la reproducción**. En cada vuelta decodifica primero y codifica después. |
| Capacidad | `MAX_ENCODE_TASKS_IN_QUEUE = 2`, es decir 120 ms |
| Descarte | Si hay ≥ 2 tramas pendientes, se descarta la más antigua y se incrementa `encode_drop_count`; el log está limitado a 1/s. No bloquea, de forma deliberada, para no frenar al AFE. |
| Alcance | **Solo afecta a la captura saliente** (micrófono → servidor). La reproducción no pasa por esta cola. |
| Qué indica | `OpusCodecTask` lleva más de 120 ms sin codificar, sea porque está decodificando o porque se quedó sin CPU. Es un **síntoma compartido** con la reproducción, porque esa misma tarea alimenta la salida. |

En campo:

- 2K.1: 7 eventos en 10 turnos speaking.
- 2J.1: 5 en 8, y 1 en 2.
- B / 2I-b: 3 y 2.

**Es preexistente** y aparece durante conversación realtime sostenida, no en las transiciones de
estado.

### B.2 StreamTrace `k=15`

`k=15` = `WriteInterval` (stream_trace_model.h): **µs** entre el final de dos escrituras I2S de
reproducción consecutivas (`DualMicI2sAudioCodec::WriteGeneration` → `Record(Write)`) dentro de la
misma generación. `SetGeneration` reinicia `last_write_`.

- Un valor alto significa que el códec no recibió PCM durante ese tiempo.
- Puede ser un underrun local (decode o salida retrasados) o una pausa natural del servidor entre
  frases o antes de una pista.
- **No distingue por sí solo** entre ambos casos. Hay que cruzarlo con la llegada de paquetes
  (`k=0`, Receive) y con la duración del decode (`k=1`).

En 2K.1 hubo máximos de 110–129 ms en conversación, 244 ms y 1,2 s al empezar la música. En 2J.1,
102–312 ms. Rango similar.

### B.3 Secuencias UDP

Ruta: `udp_receive` (prioridad 1, sin afinidad) → `channel_mutex_` → comprobación de secuencia
(mqtt_protocol.cc:384-395).

| Caso | Qué hace |
|---|---|
| `seq ≤ last` | Descarta y registra `duplicate/old` |
| `seq > last+1` | **Acepta** y registra `wrong sequence: X, expected: Y` |

El segundo caso significa que faltan X−Y paquetes, porque se perdieron o se reordenaron.

- Si un paquete reordenado llega tarde, se descarta como `duplicate/old`. En mis capturas hay 0,
  así que no hay evidencia de reordenación.
- El decoder usa `frame_recover = NONE` (sin PLC ni FEC), así que **cada paquete que falta son
  60 ms de audio que no existen**. Al decodificar el siguiente, el contenido salta, lo que puede
  sonar como un chasquido o un microcorte, aunque la cola de reproducción no llegue a vaciarse.

**Respuesta a "¿pueden provocar cortes directamente?": sí**, unos 60 ms por paquete perdido.

Otros descartes que no dejan rastro en el log, ya documentados en el informe RX de 2I:

- mbox del socket de 6 datagramas lleno: descarte silencioso de lwIP;
- `PushPacketToDecodeQueue(…, wait = false)` con la cola de decode llena (20 paquetes, 1,2 s):
  descarte **silencioso**;
- paquete fuera de `speaking`, o de otra generación de canal.

### B.4 Recursos compartidos (posible causa común)

| Recurso | Encode queue full | `wrong sequence` | Corte audible |
|---|---|---|---|
| `OpusCodecTask` (prio 2) | consumidor | — | decode y alimentación de la salida |
| `udp_receive` (prio 1) | — | si no corre ≥ 0,36 s, el mbox de 6 se desborda | ningún paquete que decodificar |
| `audio_queue_mutex_` | push y pop | push a decode | pop de reproducción |
| CPU a prioridad ≤ 2 | encode con retraso | `udp_receive` sin CPU | decode con retraso |

`udp_receive` y LVGL tienen ambas prioridad 1, y LVGL gira en `while(flushing)` durante cada
strip de SPI a 1 MHz (≈ 77 ms por cada 9,6 KB) **mientras se actualizan los subtítulos**, que es
justo durante speaking.

### B.5 Hipótesis ordenadas por evidencia

1. **Starvation de las tareas de prioridad baja (`opus_codec` 2, `udp_receive` 1) durante el
   full-duplex realtime.** Durante speaking coinciden AEC+SE en `feed`, VAD/WakeNet en `fetch`,
   encode, decode, remuestreo 24→16 kHz y la actualización del LCD.
   - Evidencia a favor: decodes de 93–129 ms (lo normal es ≈ 10 ms), que solo se explican si la
     tarea se quedó sin CPU a mitad de decode; descartes de encode en conversación sostenida; y
     prioridad 1 compartida con LVGL, que hace espera activa.
   - Esta hipótesis explica a la vez los descartes de encode, los `wrong sequence` (por el mbox
     de 6) y los cortes.
   - Es preexistente: 2J.1 muestra los mismos indicadores en proporción similar.
2. **Pérdida o retención aguas arriba** (red, AP o servidor). Ya argumentada en 2I a partir de
   ráfagas tardías. Explica los `wrong sequence`, pero no los descartes de encode.
3. **Pausas naturales del servidor**, como explicación de algunos WriteInterval altos. No son
   cortes reales. Se discriminan con `k=0`.
4. **Un efecto de 2K.1 en el reparto de CPU.** Es poco probable: 2K.1 *quita* trabajo (unas 35
   líneas de log por segundo y las esperas de 20 ms), y los indicadores tienen la misma
   proporción en 2J.1. No se puede descartar sin medir la CPU.

## C. Instrumentación mínima propuesta (para una prueba posterior; no implementada)

Sería una variante 2K.2-diag en la que **no se cambia ningún comportamiento**. Solo añade
contadores y máximos con su timestamp, que se imprimen en las líneas de diagnóstico periódicas ya
existentes (cada 5 s). No habría logs por evento ni se activaría `SPUC_SCHED_DIAGNOSTICS`.

**Para el cierre:**

1. `IngressTask`: espera máxima en el bucle de flags, con timestamp y causa (reset o control).
2. `ProcessingTask`:
   - duración máxima de `ApplyAfeControls` y de `ApplyPendingReset` (llamadas del vendor);
   - latencia entre `WakeProcessing()` y la recogida en el bucle;
   - duración máxima de `HandleVoiceResult`, que incluye la espera de `audio_queue_mutex_`.
3. Tarea principal: duración de cada `HandleStateChangedEvent` y del lambda de Idle, y espera del
   `DisplayLockGuard` cuando supere 50 ms.

**Para los cortes:**

4. Contador de `PushPacketToDecodeQueue` rechazados, que hoy son silenciosos.
5. Suma de paquetes perdidos según la secuencia (X−Y acumulado).
6. Intervalo máximo entre llegadas UDP.
7. Timestamp del máximo de decode y del máximo de WriteInterval, para poder alinearlos con
   Receive.

**Opcional:**

8. `CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS` con un volcado puntual de CPU por tarea al terminar
   cada sesión. Es más intrusivo y necesitaría una justificación aparte.

**Por qué no basta el host:** el arnés demuestra el mecanismo y descarta los créditos como causa
lógica. Pero no puede reproducir el coste real del vendor, las prioridades de FreeRTOS, la
afinidad de núcleo, el LCD SPI ni el Wi-Fi. Las dos preguntas abiertas son exactamente de ese
tipo: quién bloqueó 300 ms y quién deja sin CPU a la prioridad 1–2.

## D. Recomendación

- **Mantener 2K.1.**
  - Elimina el 100 % de los warnings del AFE.
  - El arnés demuestra que los créditos no causan los descartes del cierre y que, ante los mismos
    bloqueos, son igual de robustos o más que legacy.
  - El impacto de esos descartes en este escenario es nulo (audio que se iba a descartar).
  - Los cortes de reproducción tienen indicadores preexistentes, con la misma proporción en 2J.1.
- **No preparar ahora una 2K.2 de corrección:** no hay ninguna causa demostrada que corregir.
- **Si se autoriza**, preparar la 2K.2-diag de §C con el mismo perfil que 2K.1, y repetir el guion
  físico: dos cierres por despedida y una conversación larga con música.
- Una medida de mitigación candidata, a evaluar con esos datos y no antes, sería subir la
  prioridad o fijar el núcleo de `udp_receive` y `opus_codec`, o reducir el coste del LCD durante
  speaking. Afectaría al reparto global de CPU, así que no debe aplicarse sin medir.
