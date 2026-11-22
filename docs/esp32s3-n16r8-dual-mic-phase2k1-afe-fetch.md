# Fase 2K.1 — Créditos tras un feed aceptado (AFE síncrono de ESP-SR 2.4.7)

Placa: SPuC ESP32-S3 N16R8 dual INMP441 + ST7789. Variante
`spuc-s3-n16r8-dualmic-st7789-2k-fetch-credits`: la misma de 2K, es decir, 2J.1 +
`CONFIG_SPUC_AFE_FETCH_CREDITS=y`.

Todo el trabajo es offline: no se ha accedido al ESP32-S3, la UART, la flash, la NVS ni la red
del dispositivo, y no se ha instalado nada. El dispositivo sigue con 2J.1.

Antecedentes:

- 2K: `docs/esp32s3-n16r8-dual-mic-phase2k-afe-fetch.md`.
- Comparativa con SPuCAssistant y desensamblado:
  `docs/esp32s3-n16r8-dual-mic-phase2k-spucassistant-comparativa.md`.

## 1. Motivo

En ESP-SR 2.4.7 (`esp_afe_sr_2mic`), el AFE es síncrono:

- `feed()` ejecuta AEC+SE en la tarea que lo llama y escribe el bloque en el ring **antes de
  volver**. Si el ring no tiene sitio, devuelve 0 y el bloque se pierde.
- `fetch()` lee ese mismo ring y ejecuta VAD/WakeNet en la tarea que lo llama.
- Un fetch fallido devuelve `ret_value = -1`, pero con `data_size` ya fijado.
- La librería no crea tareas ni usa notificaciones.

2K anunciaba créditos *antes* del feed, partiendo de un supuesto erróneo ("un feed podría
bloquearse esperando un fetch"). También reconciliaba tras 2 timeouts y devolvía créditos como
sondas, pensando en un AFE "tardío pero vivo" que no existe con este vendor.

## 2. Cambios (autorizados, solo bajo el flag)

1. **Créditos tras un feed aceptado.** En `FeedSynchronous`:
   - Se guarda el resultado: `const int fed = afe_iface_->feed(…)`.
   - Si `fed > 0`, se llama a `OnFeedAccepted()` (+feed/fetch = 2) y después a `WakeProcessing()`.
   - Si no, se llama a `OnFeedRejected()`, que solo cuenta y no crea créditos.
   - El crédito se registra mientras `input_buffer_mutex_` sigue tomado (más abajo, el orden).
2. **Geometría.** `credit_mode_` sigue exigiendo que `feed % fetch == 0` con los tamaños que
   anuncia el AFE real (`get_feed_chunksize` / `get_fetch_chunksize`), y fija 2 créditos por feed
   con 1024/512. Si el ratio no es exacto, se vuelve al sondeo legacy.
3. **Sin reconciliación ni sondas.** El modelo `audio_ingress::FetchCredits` queda en
   `OnFeedAccepted`, `OnFeedRejected`, `BeginFetchIfExpected`, `OnOutcome`, `OnStale` y `Reset`.
   Desaparecen la racha de timeouts, la sonda, `reconciles` y `probes`.
4. **Fetch sin resultado válido.** Si es Timeout (`ret_value == ESP_FAIL`) o Error (NULL), se
   invalidan **los créditos pendientes al iniciar esa llamada**:
   `credits -= min(pendientes_al_inicio, credits)`.
   - Esos créditos eran falsos: el ring estuvo vacío durante toda la espera.
   - Los créditos que añada un feed completado durante la espera se mantienen, porque ese feed
     escribió después.
   - Hay un contador `invalidated` y un warning propio limitado a 1 cada 5 s.
   - El bucle no puede repetirse: sin créditos no se vuelve a llamar a fetch hasta que llegue un
     feed nuevo.
5. **Timeout de 20 ms** (`kCreditFetchTimeoutMs`), el mismo valor que en 2J.1. Con créditos, el
   chunk ya es legible y el fetch vuelve al instante; el timeout solo acota una incoherencia.
6. **Espera por eventos** (`kFetchWake` en el event group, 100 ms de housekeeping o 10 ms si hay
   trabajo pendiente), sin cambios.
7. **Sin precalentamiento.** Los 4 feeds de SPuCAssistant añadirían ≈ 192 ms de retraso permanente.
8. **El éxito se decide por `ret_value`.** Hay un comentario explícito: `data_size` no prueba nada.

Contadores en `AudioIngressDiagnostics` y en la línea `AFE fetch:`, cada 5 s: `feeds`, `rejects`,
`attempts`, `results`, `timeouts`, `errors`, `stale`, `invalidated` y `warns`. Siguen sin
cambiar tamaños de buffer, tasas, AEC/SE/VAD, WakeNet y el nivel de log.

## 3. Orden y concurrencia

**Feed y reset.** `FeedSynchronous` mantiene `input_buffer_mutex_` desde que comprueba la
generación hasta después de registrar el crédito. `ApplyPendingReset()` solo ejecuta
`reset_buffer()` y `credits.Reset()` si consigue ese mutex con `try_lock`, y lo hace en ese
orden. Por tanto un reset ocurre:

- o antes de la escritura del feed: entonces el bloque y su crédito son del estado posterior al
  reset;
- o después del crédito: entonces borra a la vez el bloque y su crédito.

Nunca queda un crédito sin datos, ni datos sin crédito.

**Reset pedido justo tras un feed.** Si `ResetInputSession()` llega cuando el feed acaba de
escribir y aún no ha acreditado, ocurre lo siguiente:

- El crédito se registra igualmente.
- `ProcessingTask` puede leer el chunk mientras `try_lock` falla, pero el chequeo de
  `reset_pending_` y de la generación lo descarta (`stale`).
- En cuanto se libera el mutex, `ApplyPendingReset` vacía el ring y los créditos.
- Los bloques de la generación nueva solo se alimentan después del reset aplicado, porque
  `IngressTask` espera mientras `reset_pending_` está activo y comprueba `IngressCurrent`.

**Feed fallido.** No genera crédito, no despierta al consumidor y no provoca fetch.

**Locks.** Ninguna sección crítica de `ingress_lock_` contiene esperas, llamadas al SDK, logs ni
`vTaskDelay`. El test de contrato lo comprueba, y el driver detecta en tiempo de ejecución si se
espera teniendo el lock. El mutex de audio no se mantiene en las esperas de `ProcessingTask`.

## 4. Validación offline

**AFE simulado síncrono.** En `scripts/tests/fixtures/afe_credit_driver.cc`, modelado sobre el
desensamblado:

- feed con su propio lock y 8 ms de AEC/SE en la tarea que lo llama;
- ring de 8 chunks; con el ring lleno, warning `FEED full`, `vTaskDelay(1)` y retorno 0;
- datos legibles en cuanto feed retorna;
- fetch con su propio lock, que fija `data_size` y `ret_value = 0` antes de leer; si la lectura es
  corta, `ret_value = ESP_FAIL` y `data_size > 0`; con el fetch deshabilitado, `vTaskDelay(3)` y
  NULL;
- `reset_buffer` vacía el ring;
- cada chunk lleva la época de reset y un número de secuencia.

Se compila el código de producción real (Feed → IngressTask → FeedSynchronous → ProcessingTask,
ResetInputSession, ApplyPendingReset, UpdateAecState, GetInputDiagnostics) dos veces: legacy y
créditos.

`scripts/tests/test_afe_fetch_credits.py` tiene 20 tests: modelo C++ con UBSan, simulación de
eventos discretos, producción y contratos. Se ejecutó 3 veces seguidas sin fallos.

Escenarios de producción:

| Escenario | Legacy: warnings vendor / fetch | 2K.1: warnings / fetch | Resultado 2K.1 |
|---|---|---|---|
| steady (18 feeds) | 63 / 100 | **0 / 36** | 36/36 procesados, sin pérdidas |
| idle 600 ms | 30 / 30 | **0 / 0** | reset 1,1 ms, control 1,1 ms (legacy 14 / 10 ms) |
| stop + reanudación (gap) | 25 en la ventana parada | **0 / 0** | 28/28, ambos tramos |
| ring lleno (consumidor parado 400 ms) | 48 | **0** | 3 feeds rechazados sin crédito; 30/30 escritos procesados |
| feed rechazado 400 ms | 20 / 20 | **0 / 0** | `c_rejects` = rechazos del vendor |
| descuadre (1 de cada 5 feeds escribe 1 chunk) | 63 | **3**, uno por descuadre | `invalidated` = 3, 33/33, 1 warning propio |
| fetch NULL | — | 0, con fetch ≤ feeds | sin hot-loop |
| reset + control en streaming | 64 | **0** | 36/36, sin drops MMR |
| reset concurrente con un feed recién completado (10 ciclos) | — | **0** | 0 chunks previos al reset procesados, 0 créditos obsoletos (ningún fetch vacío), 20 escritos = 20 procesados + 20 borrados por reset |

En todos los escenarios:

- `escritos = procesados + stale + borrados por reset + pendientes`, con 0 pendientes;
- `c_feeds` = feeds aceptados y `c_rejects` = feeds rechazados;
- en régimen estable, `fetch = intentos = resultados`;
- secuencia de chunks estrictamente creciente;
- ningún lock retenido durante esperas;
- ninguna notificación a tareas distintas de ingress.

**Suite completa de host:** 282 tests OK (5 omitidos); en 2K eran 279. Los tests existentes
`test_afe_async` y `test_phase2d` (flag apagado y FetchGate) pasan sin cambios.

**Formato.** Se aplicó `clang-format` solo a los hunks modificados. En `afe_audio_engine.cc`
queda únicamente un hunk preexistente de `scheduling_trace` que no es de esta fase.

## 5. Builds y comparación

| Build | SHA-256 de la app | Notas |
|---|---|---|
| S3 flag OFF | `3d1856e8…` | Frente a 2J.1 solo difieren la fecha y hora de compilación de `esp_app_desc`, el SHA del ELF embebido, 2 constantes `__LINE__` de `EncodeWakeWordData` y el hash final. Sin cambios de código. sdkconfig = 2J.1 + el comentario de la opción nueva. |
| **S3 2K.1 (candidato)** | **`6aae9061c5d4df9a81e2963f0d49adabfe6e7d12c07009015a3bf511a69e6feb`** | 2 614 384 B (2K: 2 614 416; 2J.1: 2 613 008). `.flash.text` +1 012 y `.rodata` +352 frente a 2J.1; 37 % libre. sdkconfig idéntico al de 2K (2J.1 + `CONFIG_SPUC_AFE_FETCH_CREDITS=y`). Bootloader, tabla de particiones, ota_data, assets y `dependencies.lock` iguales a 2J.1. Frente a 2K solo cambian `ApplyPendingReset`, `FeedSynchronous`, `ProcessingTask` (0x28e → 0x259 B) e `Initialize`. |
| C3 | `292b5b7b…` | **Idéntico** a 2J.1 |
| P4 | `18629e7b…` | Frente a 2J.1 (`3da89e3e…`) solo difieren el SHA del ELF y las 2 constantes `__LINE__` de `EncodeWakeWordData`. Diff de símbolos vacío. |

Evidencias en `tmp/phase2k1-evidence/`:

- `artifacts/` (binarios, ELF, map, sdkconfig, `sha256.json`);
- `flag-off/` y `regress/`;
- logs de build y de la suite;
- `section-diff-vs-2j1.txt`, `symbol-diff-vs-2j1.txt`, `symbol-diff-vs-2k.txt`;
- `finalize.py`, que verifica G-O, 2I, 2J, 2J.1 y 2K, Waveshare y que SPuCAssistant sigue limpio
  en `master` `20926ee9`.

El `build/` del worktree contiene ahora 2K.1. 2J.1 y 2K siguen archivados.

## 6. Resultados de la suite y de la integridad

- Suite completa: `Ran 282 tests … OK (skipped=5)`, `exit=0` (`tmp/phase2k1-evidence/host-full.log`).
- `tmp/phase2k1-evidence/finalize.py` comprueba:
  - el manifiesto G-O;
  - los artefactos de 2I, 2J, 2J.1 y 2K;
  - los binarios B, G-O, 2I, 2J, 2J.1 (`fa2d63f9…`) y 2K (`7a63a5fd…`);
  - Waveshare;
  - SPuCAssistant limpio, en `master` `20926ee9`;
  - que el sdkconfig solo añade la opción, y que el bootloader, las particiones, los assets y las
    dependencias son los de 2J.1.

  Además genera `artifacts/sha256.json` (15 entradas). Resultado: verificado.

## 7. Riesgos residuales (solo verificables en hardware)

- **Que el ratio real sea 2 y que `feed()` devuelva > 0 solo cuando escribe el bloque entero.** Si
  no se cumple, cada descuadre cuesta 1 fetch vacío y queda contabilizado en `invalidated`, sin
  pérdidas ni bucle. Métrica de control: `results ≈ 2 × feeds`.
- **Ring lleno con el consumidor parado.** Los feeds rechazados pierden audio, igual que en 2J.1,
  pero ya no generan fetch vacíos. Métrica: `rejects` y el warning `FEED full`.
- **El tiempo de AEC+SE dentro de `feed()`** no cambia. La latencia de reset y control vuelve a
  estar acotada por 20 ms como en 2J.1. En host bajó de 10–14 ms a ≈ 1 ms, pero no está medida
  en el dispositivo.
- **CPU y UART:** sin medir. La ganancia inferida es la eliminación de unos 25–43 warnings/s
  (≈ 2–3 kB/s de UART).
- **Lo que el host no valida:** AEC/VAD/WakeNet reales, chasquidos y latencia percibida.

## 8. Plan físico (requiere autorización independiente)

1. Preflight: chip, MAC `<MAC_ESP32>`, `/dev/ttyACM0`. Verificar el SHA-256 `6aae9061…`.
2. Escribir **solo** la app en `0x20000`. No borrar flash ni tocar NVS.
3. A/B frente a 2J.1 con el mismo guion de unos 10 min:
   - Idle 2 min.
   - 3 ciclos de wake word → Listening → Speaking.
   - Música 3 min.
   - Interrupción durante Speaking.
   - BOOT 5 s → portal → reconexión.
4. Métricas:
   - Líneas `Ringbuffer of AFE is empty` por estado. Objetivo: 0 en régimen, frente a 25–43/s.
   - Línea `AFE fetch:` con `results ≈ 2 × feeds`, `attempts = results`,
     `timeouts = errors = invalidated = 0`, y `rejects` y `stale` solo en hechos aislados.
   - Ausencia de `FEED full`.
   - MMR: `drop`, `expired`, `gaps` y `age_max_us`, sobre todo alrededor de resets.
   - RX: `drop` y `gap`.
   - Detección de wake word y tiempo hasta la respuesta.
   - Chasquidos en captura y reproducción; AEC durante la música.
   - Bytes UART/s.
5. Rollback: reinstalar la app 2J.1 (`fa2d63f9…`) en `0x20000`.
