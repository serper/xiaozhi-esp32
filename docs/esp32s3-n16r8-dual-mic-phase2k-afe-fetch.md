# Fase 2K — Eliminar el sondeo improductivo del AFE (fetch guiado por créditos)

> **Actualización 2K.1.** Este informe describe la primera versión de 2K, que queda sustituida.
> El desensamblado de ESP-SR 2.4.7 demuestra que el AFE 2mic es síncrono (`feed()` deja los
> datos legibles antes de volver o devuelve 0 si su ring está lleno) y que la librería no usa
> notificaciones de tarea. Por tanto, el anuncio de créditos antes del feed, la reconciliación
> tras 2 timeouts, las sondas y el timeout de 100 ms se han sustituido por créditos tras un feed
> aceptado, la invalidación de los créditos de la llamada fallida y un timeout de 20 ms. Quedan
> obsoletos el riesgo de "AFE lento" y el de "reset de hasta 100 ms" (§5), así como la sospecha
> de colisión de notificaciones (§3). Ver `docs/esp32s3-n16r8-dual-mic-phase2k1-afe-fetch.md` y
> `docs/esp32s3-n16r8-dual-mic-phase2k-spucassistant-comparativa.md`. El candidato vigente es
> 2K.1 (`6aae9061…`); el artefacto 2K (`7a63a5fd…`) se conserva solo como histórico.


Placa: SPuC ESP32-S3 N16R8 dual INMP441 + ST7789 (`main/boards/custom/spuc-s3-n16r8-dualmic-st7789`).
Base: 2J.1 (instalada, `fa2d63f9…`). Trabajo 100 % offline: sin acceso a ESP32-S3, UART, flash ni
NVS. No se ha instalado nada; instalar 2K requiere una autorización nueva y separada.

## 1. Síntoma y causa

Los logs muestran miles de `W (...) AFE: Ringbuffer of AFE is empty, Please use feed() to write data`.

Comportamiento del vendor (ESP-SR 2.4.7, `libesp_audio_front_end.a`, miembro
`esp_afe_sr_2mic.c.obj`, desensamblado; es código cerrado, así que esto se infiere del binario,
no de documentación):

- `afe_fetch_with_delay(afe, ticks)` toma un `fetch_lock` interno (portMAX_DELAY) y lee un chunk de
  fetch del ring de salida con espera de hasta `ticks`.
- Si la lectura queda corta: `ret_value = ESP_FAIL`, **imprime el warning en cada llamada** y
  devuelve un resultado no NULL. Devuelve NULL solo si el AFE es inválido o el fetch no está
  habilitado, y entonces retorna al instante.
- `afe_fetch()` equivale a `fetch_with_delay(200 ticks)`. Existe además
  `Ringbuffer of AFE(FEED) is full … data loss or overwriting`, que es el riesgo opuesto
  (consumir demasiado poco).

No es un busy-loop: cada llamada bloquea hasta el timeout y después avisa. La causa es
estructural:

| Parámetro | Valor |
|---|---|
| feed | 1024 frames × 3 canales = 64 ms |
| fetch | 512 frames × 1 = 32 ms |
| resultados por feed | 2, llegan en ráfaga tras procesar el feed |
| timeout en 2J.1 (`ASYNC_CAPTURE`, sin gate) | `pdMS_TO_TICKS(20)` = 2 ticks |

Como el timeout de 20 ms es menor que el periodo de feed de 64 ms, cada ciclo produce unas 2
llamadas sin datos, también cuando todo funciona bien. En Idle y Listening, con el AFE activo y
sin feeds (o tras cortarse la captura), son unas 50 llamadas/s, todas con warning.

## 2. Coste: medido frente a inferido

Medido en logs reales:

| Fuente | Duración | Líneas AFE | Tasa | Bytes UART |
|---|---|---|---|---|
| 2I | 568 s | 19 023 | 33,5/s (idle 31,1; listening 38,9; speaking 42,6; wifi_configuring 0) | 1 462 045 de 1 600 112 (91 %) |
| 2J.1, música | 217 s | 5 498 | 25,3/s | — |

- 77 B por línea.
- El contador `fetch_waits` (línea MMR) sube con cada fetch sin datos: 14 205 a los 416 s en 2I,
  coherente con el número de warnings.

Inferido, **no medido**:

- UART0 a 115 200 baud da unos 11,5 kB/s. Los warnings ocupan ≈ 2,4–3,3 kB/s, es decir ≈ 21–29 %
  de la capacidad de la línea.
- CPU: formatear y copiar cada línea costaría ≈ 0,3–0,5 % de un núcleo. En el peor caso, si cada
  byte espera al FIFO de la UART, el techo teórico es ≈ 22 %.
- Contención del mutex de log: posible, no demostrada.

No se confunden líneas UART con CPU medida: no existe medida de CPU de esta causa.

## 3. Comparación con FetchGate (2D / variante A)

La variante A (FetchGate: créditos `ceil(feed/fetch)` = 2 por feed, tope 4, timeout 100 ms) corrió
597 s en hardware con 0 warnings AFE y `fetch_waits=0`
(`docs/esp32s3-n16r8-dual-mic-phase2e-a-validacion.md`). Su resultado prueba que el principio
funciona.

En 2D, en cambio, la combinación gate + traza TX + otro SKU dio cortes extremos, y la interacción
nunca se aisló. Por eso no reutilizo FetchGate tal cual:

- Usa `xTaskNotifyGive`/`ulTaskNotifyTake` sobre `processing_task_`. El AFE del vendor también
  referencia TaskNotify; no está probado que colisionen, pero no puede descartarse.
- `Take()` devuelve `inflight_`, lo que permite hacer fetch sin créditos.
- El tope de 4 puede perder expectativa.
- No reconcilia tras timeouts: un crédito atascado produce unos 10 warnings/s.
- Cambia el protocolo de drenaje y de apagado de las tareas.
- Está confundido con la traza TX y con el SKU.

## 4. Diseño elegido: fetch guiado por créditos (`CONFIG_SPUC_AFE_FETCH_CREDITS`)

El flag está en `n` por defecto y es independiente de `SPUC_AFE_FETCH_GATE`. Depende de
`SPUC_ASYNC_CAPTURE` y de la placa, y excluye las variantes de diagnóstico de latencia y de
scheduling.

- **Modelo** en `main/audio/afe_fetch_credits.h` (`audio_ingress::FetchCredits`): no usa SDK ni
  bloquea, y siempre se llama bajo `ingress_lock_`.
- **Feeder** (`FeedSynchronous`): anuncia los resultados con `OnFeed()` (+2, tope 64 ≈ 2 s)
  **antes** de `afe->feed()`, y después levanta el bit `kFetchWake` (1<<3) del event group. No se
  usan notificaciones de tarea.
- **ProcessingTask**:
  - Con créditos > 0, hace `fetch_with_delay(100 ms)`.
  - Con 0 créditos, no llama al AFE: espera `kFetchWake` con un tope de 100 ms (housekeeping), o de
    10 ms si hay un reset o un control pendiente.
  - `ApplyPendingReset` y `ApplyAfeControls` se siguen ejecutando arriba del bucle, igual que antes.
- **Despertadores**: feed, `ResetInputSession`, `UpdateActiveState`, `UpdateAecState` y el gap de
  `IngressTask`.
- **Resultados**:

  | Resultado | Efecto |
  |---|---|
  | Data | −1 crédito |
  | Timeout (1.º) | se conserva el crédito; el AFE lento se espera |
  | 2 timeouts seguidos | se descartan los créditos pendientes al inicio de la llamada; se devuelven una sola vez como sonda en el siguiente feed (cura un AFE tardío pero vivo) |
  | NULL (error real) | se descartan todos los créditos; evita el hot-loop |
  | Frame obsoleto (reset/generación) | contador `stale` |

  `Reset()` se llama tras `reset_buffer()`.
- **Ratio**: el modo créditos se usa solo si feed % fetch == 0; en otro caso se mantiene el sondeo
  legacy.
- **Locks**: no se mantiene ningún lock durante esperas, llamadas al SDK ni logs. El mutex de
  audio no se toma en las esperas.
- **Diagnóstico**: `AudioIngressDiagnostics` añade `fetch_feeds/attempts/results/timeouts/errors/
  stale/reconciles/probes/warnings`, solo bajo el flag. La nueva línea
  `AFE fetch: feeds= attempts= results= timeouts= errors= stale= reconciles= probes= warns=`
  sale cada 5 s junto a la línea MMR. El aviso propio `AFE fetch without data: …` es excepcional y
  está limitado a 1 cada 5 s. No cambia el nivel global de log ni se silencia el componente.
- **Sin cambios** en tamaños de buffer, tasas, AEC/SE/VAD ni WakeNet.

Alternativas descartadas:

- Solo subir el timeout: aumenta la latencia de reset y de control, y sigue avisando cuando paran
  los feeds.
- Sondas con timeout 0: el vendor avisa igual.
- `ringbuff_free_pct`: su semántica no está clara.
- Tope de 4 créditos: deja un retraso permanente.
- Silenciar el log.

## 5. Riesgos

- **Underflow / latencia.** El fetch solo espera cuando hay resultados esperados. Un AFE con
  latencia > 100 ms provoca 1 timeout por arranque de sesión (escenario `slow`: 1 warning frente a
  68). La latencia de consumo no empeora: el resultado se toma en cuanto está listo.
- **Backpressure / FEED full.** Si el AFE produjera más resultados que feed/fetch, se consumirían
  tarde. La exigencia de ratio exacto lo evita en teoría; en hardware, vigilar
  `results ≈ 2 × feeds` y la ausencia de `AFE(FEED) is full`.
- **Latencia de reset y control.** Con créditos > 0, un reset o control espera a que vuelva el
  fetch, como mucho 100 ms (antes 20 ms). Mientras, `IngressTask` espera con `vTaskDelay(1)` y la
  cola MMR absorbe 120 ms. Entre resultados (créditos = 0), el despertar es inmediato. En host,
  la latencia de reset y control fue de ≈ 1,2 ms frente a 10–14 ms en legacy, pero el peor caso
  físico (reset justo durante la espera de un AFE lento) está sin medir. Vigilar `expired`/`drop`
  de MMR alrededor de los resets.
- **Deadlock.** `fetch_lock` del vendor queda retenido hasta 100 ms durante la espera, igual que
  antes durante 20 ms. `reset_buffer` y los controles se ejecutan en la misma tarea, así que no
  compiten. El feeder no toma `ingress_lock_` durante `feed()`, y los créditos se anuncian antes
  del feed, de modo que un feed que esperase su drenaje siempre tiene un fetch que lo ayuda.
- **ODR.** `input_metadata.h` usa el flag sin incluir `sdkconfig.h`. Comprobé, preprocesando las
  32 TU de `main/` de la build S3, que todas ven el mismo layout. El riesgo es preexistente
  (`mmr_ingress.h` usa el mismo patrón).

## 6. Validación offline

**Tests de host nuevos** (`scripts/tests/test_afe_fetch_credits.py`, 17 tests):

- Modelo puro en C++ con UBSan: sin intentos cuando no se espera nada, timeout que conserva el
  crédito, reconciliación, sonda única, feed concurrente, NULL, reset, tope y RateLimit.
- Simulación de eventos discretos de legacy frente a créditos en la geometría real (10 s): legacy
  ≥ 1,5 warnings por feed; créditos 0 warnings, ningún resultado perdido y ningún retraso
  adicional. También cubre feed parado, idle, AFE lento y menos resultados que créditos.
- Código de producción real (Feed → IngressTask → FeedSynchronous → ProcessingTask,
  ResetInputSession, ApplyPendingReset, UpdateAecState, GetInputDiagnostics). Se compila dos veces
  (legacy y créditos) con un event group real y un AFE falso que imita el bloqueo y el warning del
  vendor. Además asegura que no hay lock retenido en esperas ni llamadas al SDK, y que ninguna
  notificación va a otra tarea que no sea ingress.

| Escenario | Legacy: warnings vendor / fetch | Créditos: warnings / fetch | Notas créditos |
|---|---|---|---|
| steady (18 feeds) | 68 / 105 | **0 / 36** | 36/36 resultados, latencia máx. 0,2 ms |
| idle 600 ms | 30 / 30 | **0 / 0** | reset 1,2 ms, control 1,1 ms (legacy 14 / 10 ms) |
| feed parado 600 ms | 30 / 30 | **0 / 0** | — |
| AFE lento (150 ms) | 68 | 1 | 36/36 resultados, sin pérdida |
| 1 resultado por feed | 68 | 2 (fin de stream) | sin retraso |
| AFE muerto 1 s | 50 / 50 | 9 / 10 | reconcilia y recupera 18/18 |
| NULL | — | 0 / 18 = feeds | sin hot-loop |
| reset + control en streaming | 64 | 0 | 36/36, sin drops MMR |

**Contratos**:

- Kconfig en `n` por defecto y exclusivo.
- La variante es 2J.1 + exactamente una opción, y ninguna otra variante la activa.
- La línea del codec está bajo el flag.
- Al quitar los bloques del flag, el sondeo legacy de 20 ms queda intacto.

**Suites**: la suite completa de host da **279 tests OK (5 omitidos)**, frente a 262 en 2J.1. Los
tests existentes `test_afe_async` y `test_phase2d`, que compilan el código de producción con el
flag apagado y en modo gate, siguen pasando. Repetí el módulo 2K bajo carga de compilación sin
fallos.

**Builds** (ESP-IDF release-v6.0):

| Build | Resultado |
|---|---|
| S3 flag OFF (perfil 2J.1) | `6d1b4d24…`. Difiere de 2J.1 solo en el SHA del ELF embebido, el hash final y 2 constantes `__LINE__` de `EncodeWakeWordData` (+88 líneas). Sin otros cambios de código. |
| S3 flag ON (2K) | `7a63a5fd…` (2 614 416 B, +1 408 B; `.flash.text` +1 088, `.rodata` +320; 37 % libre). sdkconfig = 2J.1 + `CONFIG_SPUC_AFE_FETCH_CREDITS=y` exactamente. Bootloader, tabla de particiones, ota_data, assets y `dependencies.lock` idénticos a 2J.1. Los símbolos cambiados son solo de `AfeAudioEngine::*` y `DualMicI2sAudioCodec::LogDiagnostics`, más +4/+8 B en dos funciones de `McpServer` (probablemente código inline que copia el struct de diagnóstico, ahora más grande; no lo he verificado). |
| C3 | `292b5b7b…`, **idéntico** a 2J.1 |
| P4 | `e4db7db7…`. Difiere de 2J.1 (`3da89e3e…`) solo en las mismas 2 constantes `__LINE__` de `EncodeWakeWordData`. Diff de símbolos vacío. |

**Integridad**: `tmp/phase2k-evidence/finalize.py` verifica el manifiesto G-O, los artefactos de
2I, 2J y 2J.1, los binarios B/G-O/2I/2J/2J.1 y Waveshare (sin cambios).

## 7. Artefacto

Se justifica archivarlo, porque es el candidato para la prueba física A/B:

- Variante: `spuc-s3-n16r8-dualmic-st7789-2k-fetch-credits`, con SKU normal y el helper
  `tmp/phase2k-evidence/build_s3.py` (`K2_FLAG=1`).
- `xiaozhi.bin` SHA-256 `7a63a5fdfdc78af42f6e90dbf0a6a00c151638e95cf7fdff2d48484bd74850d6`
  (2 614 416 B), en `tmp/phase2k-evidence/artifacts/build/`. Índice en
  `tmp/phase2k-evidence/artifacts/sha256.json`.
- `pre-format/` guarda el binario anterior al `clang-format`. Solo cambió el espaciado, así que el
  código es idéntico y únicamente difieren el SHA del ELF embebido y el hash final.
- El `build/` del worktree contiene ahora 2K, no 2J.1. 2J.1 sigue archivado en
  `tmp/phase2j1-evidence/artifacts/`.

## 8. Plan físico (requiere autorización separada)

1. Preflight: chip ESP32-S3 rev v0.2, MAC `<MAC_ESP32>`, `/dev/ttyACM0`. Comprobar el
   SHA-256 del artefacto.
2. Escribir **solo** la app en `0x20000`. No borrar flash ni tocar NVS (Wi-Fi `<SSID_HOME>`, activación).
3. Captura UART completa en dos tandas, A = 2J.1 (ya instalada) y B = 2K, con el mismo guion de
   unos 10 min:
   - Idle 2 min.
   - 3 ciclos de wake word → Listening → Speaking.
   - Música 3 min.
   - Interrupción durante Speaking.
   - Reconexión (BOOT 5 s → portal → timeout o reconexión).
4. Métricas:
   - Número de líneas `Ringbuffer of AFE is empty` por estado. Objetivo: ≈ 0 en régimen, frente a
     25–43/s en 2J.1.
   - Bytes UART/s.
   - Línea `AFE fetch:` con `results ≈ 2 × feeds`, `timeouts` ≈ 0 en régimen y `errors = 0`.
     `reconciles` y `warns` solo como hechos aislados.
   - MMR: `drop`, `expired`, `gaps`, `age_max_us`, sobre todo alrededor de resets e interrupciones.
   - RX: `drop`, `gap` y `timeout`; ausencia de `AFE(FEED) is full`.
   - Wake word: tasa de detección y tiempo hasta la respuesta (cronometrado) frente a A.
   - Audio: chasquidos o cortes en la captura (servidor) y en la reproducción; AEC durante la
     música.
5. Criterio: 2K se acepta si elimina los warnings sin empeorar drop/expired/gaps de MMR, la
   detección o la latencia percibida.
6. Rollback: reinstalar la app 2J.1 (`fa2d63f9…`) en `0x20000`.

La build no valida el hardware: CPU, latencia real del AFE, AEC/VAD/WakeNet en vivo y el peor
caso de reset siguen pendientes de la prueba física.
