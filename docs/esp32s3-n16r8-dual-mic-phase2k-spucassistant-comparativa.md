# Fase 2K — Comparativa con SPuCAssistant (`esp_sr_afe.c`) y recomendación

Este informe es previo a cualquier cambio en 2K: no se ha modificado código de 2K, no se ha
compilado nada nuevo ni se ha accedido a ESP32, UART, flash o NVS.

SPuCAssistant se ha consultado solo en lectura. Antes y después: `master`, `20926ee9…`,
`git status` vacío. No se ha hecho fetch ni pull, ni se ha cambiado de rama o escrito en el repo.

Evidencias del vendor en `tmp/phase2k-evidence/vendor/`:

- desensamblado de `afe_feed` y `afe_fetch_with_delay` de `esp_afe_sr_2mic.c.obj`, con sus
  relocaciones;
- recuento de referencias a la creación y notificación de tareas en todas las librerías de
  ESP-SR 2.4.7 para S3;
- SHA-256 de la librería.

## 1. Mecanismo de SPuCAssistant

El código está en `components/esp_sr_afe/esp_sr_afe.c` y usa ESP-SR 2.4.0 con
`AFE_TYPE_SR` y `AFE_MODE_LOW_COST`, formato `MMR`, `afe_ringbuf_size=32`.

**Estructura de tareas.** Hay una sola tarea `esp_sr_afe` (prioridad 14, núcleo 1) que hace feed
**y** fetch, de forma secuencial. Los hooks de captura y de referencia solo escriben en rings
propios y despiertan esa tarea con `xTaskNotifyGive`.

**Geometría.**

- Si fetch > feed: `s_feeds_per_fetch = ceil(fetch/feed)`.
- Si feed > fetch: `s_fetches_per_feed = ceil(feed/fetch)`.
- Si no, ambos valen 1.
- No se exige un ratio exacto.

**Ciclo de la tarea.**

1. Lee un chunk de mic y de referencia (la referencia se rellena con ceros si falta).
2. Llama a `feed()`. Si devuelve `<= 0`, cuenta `fetch_errors`, emite un log limitado a 1 de cada
   500 y sale del ciclo. Es decir, **solo cuenta el chunk si feed fue correcto**.
3. Incrementa `s_feed_chunks_since_fetch`.
4. Si no ha llegado a `required` (`ESP_SR_AFE_FETCH_PRIME_CHUNKS = 4` mientras
   `s_fetch_has_output == false`; después, `s_feeds_per_fetch`), sigue alimentando sin hacer fetch.
5. Hace `s_fetches_per_feed` llamadas a `fetch_with_delay(…, 0 ticks)`.
6. Considera éxito `result && result->data && data_size > 0`: copia la salida a su ring y marca
   `s_fetch_has_output = true`.
7. Si un fetch falla, cuenta `fetch_errors`, emite un log limitado a 1/500 ("AFE fetch not ready")
   y hace `break`, abandonando el resto de fetches de ese feed.
8. Pone `s_feed_chunks_since_fetch = 0`.

**Espera.** En cada vuelta hace `taskYIELD()`, y `vTaskDelay(1)` una de cada 4 vueltas. Si no
procesó nada, llama a `ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1))`. Con `FREERTOS_HZ=100`,
`pdMS_TO_TICKS(1) = 0`, así que esa llamada **no bloquea**. El resultado es un sondeo activo de
unas 100 vueltas por segundo como mínimo, más yields a prioridad 14.

**Reset y pausa.**

- La pausa vacía solo los rings propios.
- Nunca se llama a `reset_buffer()` del AFE.
- `s_fetch_has_output` solo se reinicia al parar la tarea. `esp_sr_afe_reset_runtime_state()`
  existe pero no se llama desde ningún sitio.
- No hay generaciones ni cancelación de frames obsoletos.

**Warnings del vendor.** No se silencian: `esp_log_level_set("AFE", ESP_LOG_INFO)` sigue
dejando pasar los W.

No hay logs de ejecución de SPuCAssistant en el repo, así que su geometría real
(`feeds_per_fetch` y `fetches_per_feed`) no se puede confirmar.

## 2. Hallazgo clave: el AFE 2mic de ESP-SR 2.4.7 es síncrono

Del desensamblado (Xiaozhi usa `MMR`, módulo `esp_afe_sr_2mic`):

**`afe_feed()`.**

- Toma el lock de feed.
- Ejecuta en el **llamante** `afe_parse_input`, `aec_process` / `aec_linear_process` /
  `aec_nlp_process` y `esp_bss_*_process` (SE).
- Mira `sr_rb_bytes_available`:
  - Si no cabe el chunk: W `Ringbuffer of AFE(FEED) is full…`, `vTaskDelay(1)` y **devuelve 0**.
    El chunk se pierde; feed **nunca espera a que alguien haga fetch**.
  - Si cabe: `sr_rb_write(…, 1 tick)` y devuelve los bytes escritos.
- Libera el lock.
- Con argumentos NULL, o si el AFE no está inicializado, devuelve 0.

**`afe_fetch_with_delay()`.**

- Con AFE NULL: log y devuelve NULL.
- Con el fetch deshabilitado: log, `ret_value=-1`, `vTaskDelay(3)` y **NULL**. Esa espera de 30 ms
  ya está dentro del vendor, así que esta ruta no puede generar un hot loop.
- En los demás casos:
  1. Toma el lock de fetch, que es distinto del de feed.
  2. Fija `data_size = fetch_chunk × 2` y `ret_value = 0` **antes de leer**.
  3. Pone `ringbuff_free_pct` con `sr_rb_percent_available`.
  4. Hace `sr_rb_read(…, ticks)`.
  5. Si la lectura queda corta: `ret_value = -1`, W `Ringbuffer of AFE is empty…`, y devuelve el
     resultado **no NULL y con `data_size > 0`**.
  6. Si la lectura completa: ejecuta en el llamante `afe_parse_data`, `afe_vad_run_multi_mic`,
     `afe_wn_run_multi_mic` y `afe_fetch_out`.

**Sin tareas ni notificaciones.** Ninguna de las 11 librerías de ESP-SR 2.4.7 para S3 referencia
`xTaskCreate*`, `xTaskGenericNotify*` ni `ulTaskGenericNotifyTake`.

Consecuencias:

1. **Entre feed y fetch no hay tarea interna ni latencia de pipeline.** Los datos que escribe
   `feed()` son legibles en cuanto feed retorna: 1024 frames escritos equivalen a exactamente 2
   fetch de 512. Esto explica el síntoma de 2J.1: tras cada feed salen 2 resultados al instante, y
   las siguientes llamadas de 20 ms esperan vacías hasta el feed siguiente (64 ms, menos el tiempo
   de AEC+SE). Eso da unos 2 warnings por feed, coherente con los 33,5/s medidos y unos 15,6 feeds/s.
2. **La justificación de 2K para anunciar créditos antes del feed era errónea.** La idea de que un
   feed pudiera bloquearse esperando a que se vaciara el ring no se cumple: feed nunca espera al
   fetch.
3. **El riesgo de un "AFE lento" (resultados > 100 ms tras el feed) no existe con este vendor.** Lo
   que cuesta tiempo es la propia llamada a feed (AEC+SE en `IngressTask`), no un retardo posterior.
4. **Queda refutada la sospecha de colisión de notificaciones con el vendor**, que había motivado
   rechazar las notificaciones de FetchGate.
5. **La comprobación `data_size > 0` de SPuCAssistant no detecta fallos en 2.4.7**, porque un fetch
   fallido llega con `data_size` ya fijado. Si 2.4.0 se comporta igual (no verificable: no hay
   binario 2.4.0 en local), SPuCAssistant trataría un fetch vacío como un frame válido con datos
   obsoletos. Xiaozhi y 2K comprueban `ret_value == ESP_FAIL`, que es lo correcto.

Límite: esto procede del binario cerrado de ESP-SR 2.4.7, no de documentación, y no se ha
observado en el dispositivo.

## 3. Diferencias de arquitectura que impiden copiar el mecanismo

| Aspecto | SPuCAssistant | Xiaozhi 2J.1/2K |
|---|---|---|
| Feed / fetch | misma tarea, secuencial | `IngressTask` (feed, AEC+SE) y `ProcessingTask` (fetch, VAD/WakeNet), en paralelo |
| Fetch | 0 ticks, nunca bloquea | bloquea con timeout |
| Despertar | notificación + yield + `vTaskDelay(1)` (sondeo) | event group (`kAfeActive`, `kFetchWake`) |
| Reset AFE | nunca | `reset_buffer()` en `ProcessingTask` + generaciones + MMR |
| Validación de fetch | `data_size > 0` (no detecta fallos en 2.4.7) | `ret_value` |
| Ratio | `ceil`, no exacto | 2K: exacto o vuelta al sondeo legacy |

En SPuCAssistant el contador `s_feed_chunks_since_fetch` es exacto por construcción: el mismo hilo
alimenta y lee. En Xiaozhi esa relación hay que transportarla entre dos tareas, que es justo lo
que hacen los créditos.

## 4. Respuestas

### 4.1 ¿Contar los créditos después de confirmar un `feed()` correcto? **Sí.**

Hacerlo después de `feed() > 0` (y por los bytes realmente aceptados, si se quiere ser estricto)
es lo que corresponde a un ring síncrono:

- El crédito pasa a significar "hay exactamente un chunk legible", no "se espera un chunk".
- Un feed rechazado (ring lleno o no inicializado) no crea créditos. Con el anuncio previo actual,
  generaría 2 créditos sin datos y, con ellos, 2 timeouts y warnings.
- `ProcessingTask` deja de bloquearse en `fetch` mientras dura el AEC+SE del feed. Hoy se queda
  hasta 100 ms en `fetch_lock` durante ese tiempo, lo que retrasa resets y controles.

Sigue siendo seguro frente a reset: `FeedSynchronous` mantiene `input_buffer_mutex_` durante feed
y la suma de créditos, y `ApplyPendingReset` usa `try_lock` sobre ese mutex. Por eso
`reset_buffer()` y `credits.Reset()` nunca se intercalan entre la escritura y el crédito.

Es la idea de SPuCAssistant (contar solo un feed correcto), adaptada a dos tareas.

### 4.2 ¿Precalentar el AFE? **No.**

`ESP_SR_AFE_FETCH_PRIME_CHUNKS = 4` es necesario en SPuCAssistant porque hace fetch con 0 ticks
desde la misma tarea: acumular unos feeds de margen evita lecturas vacías. Pero:

- Tras el precalentamiento, SPuCAssistant solo lee `fetches_per_feed` por feed y nunca vacía el
  sobrante. Queda un **retraso permanente de unos 3 feeds**, que con la geometría de Xiaozhi son
  ≈ 192 ms añadidos a WakeNet, VAD y la voz enviada al servidor.
- Además, el sobrante acerca el ring al límite: si se llena, `feed()` devuelve 0 y se pierden
  datos.
- Con créditos contados tras el feed y datos legibles al instante, el precalentamiento no aporta
  nada.

Si en hardware aparecieran timeouts al inicio de sesión (contador `timeouts` en la línea
`AFE fetch:`), la medida correcta sería investigar esa causa, no añadir latencia fija.

### 4.3 ¿Simplificar la reconciliación? **Sí.**

La racha de 2 timeouts y la sonda única existen para tolerar un AFE "tardío pero vivo", y ese caso
no existe en 2.4.7. Con contabilidad exacta, un timeout teniendo créditos solo puede significar que
la cuenta se ha descuadrado: un `reset_buffer()` no reflejado, un ratio mal supuesto o un feed que
devuelve un tamaño parcial. No van a llegar datos tarde. Así que basta con:

- `Data` → −1 crédito.
- `Timeout` o `Error` → créditos = 0, contador y warning propio limitado a 1/5 s. Sin racha, sin
  sonda.

Se mantienen el tope (64), `Reset()`, `stale`, los contadores y la exigencia de ratio exacto. La
sonda, en cambio, sería perjudicial: provocaría fetch vacíos, que es justo el warning que se quiere
quitar.

El timeout puede bajar de 100 ms a 20 ms (el valor de 2J.1). Si hay créditos, los datos ya están
en el ring y el fetch vuelve al momento, y un desajuste se detecta con la misma latencia que hoy.
Así se elimina el riesgo de que un reset o control espere hasta 100 ms.

### 4.4 ¿Mantener la espera por eventos? **Sí.**

SPuCAssistant sondea: `ulTaskNotifyTake` con 0 ticks, `taskYIELD` y `vTaskDelay(1)` cada 4
vueltas, unas 100 vueltas/s o más aunque no haya audio. La espera de 2K en `kFetchWake`, con tope
de 100 ms de housekeeping (o 10 ms si hay un reset o control pendiente), no consume nada en reposo
y ya está probada en host.

Ahora se sabe que el vendor no usa notificaciones, así que una notificación de tarea también sería
segura. Aun así, no aporta nada frente al event group actual y obligaría a revisar otros usos.

## 5. Recomendación

Hacer una revisión acotada de 2K, en la misma variante y con el mismo flag, sin cambiar tamaños,
tasas, AEC/SE/VAD ni WakeNet:

1. Llamar a `OnFeed()` y a `WakeProcessing()` **después** de `afe_iface_->feed()`, y solo si
   devuelve un valor > 0. Contar los feeds rechazados (`feed_rejects`).
2. Reconciliación simple: un timeout o error pone los créditos a 0, sin racha ni sonda.
3. Timeout de fetch en modo créditos de 20 ms.
4. Sin precalentamiento.
5. Mantener la espera en `kFetchWake`, el ratio exacto, el tope, `Reset()` tras `reset_buffer()`,
   `stale` y la línea `AFE fetch:`.
6. Tests:
   - Rehacer el AFE simulado para que sea **síncrono**, como el vendor: datos legibles al terminar
     feed, feed con duración de AEC+SE, `feed()` que devuelve 0 con el ring lleno, y fetch fallido
     con `data_size > 0` y `ret_value = -1`.
   - Escenarios de feed rechazado y de desajuste inyectado. Este último sustituye a los
     escenarios "AFE lento" y "AFE muerto".
   - Mantener la comparación con legacy y las comprobaciones de contrato.
7. Volver a compilar S3/C3/P4 y la suite de host, generar un artefacto 2K nuevo (cambiará su hash)
   y corregir el informe 2K: §5 (riesgos de latencia) y §3 (notificaciones del vendor).

Riesgo residual que solo puede confirmarse en hardware: que `feed()` devuelva un tamaño parcial o
que el ratio real no sea 2. Los contadores `results ≈ 2 × feeds` y `timeouts = 0` lo detectarían,
y la reconciliación simple lo corrige sin sondeo.

No he aplicado ninguno de estos cambios; quedan pendientes de tu aprobación.
