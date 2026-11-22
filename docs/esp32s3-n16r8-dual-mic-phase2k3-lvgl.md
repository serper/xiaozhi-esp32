# Fase 2K.3 — la tarea principal ya no espera al lock LVGL (offline)

Estado: candidata preparada y validada solo en host y compilación. No se ha instalado nada ni se
ha accedido al dispositivo, que sigue con 2K.2-diag (`623f267e…`). Todo el trabajo está sin
commit en la rama `dev/esp32s3-n16r8-dual-inmp441-aec`.

## 1. Problema de partida (2K.2-diag, físico)

En el cierre a los 1298,5 s, la tarea principal (prio 10) entró en
`HandleStateChangedEvent(Idle)` y esperó **310 ms** el lock LVGL (de 1298,500 a 1298,810). Durante
ese tiempo `ProcessingTask` no se ejecutó, y volvió en el mismo milisegundo en que se liberó el
lock. El resultado fue rlat/clat de 322 ms, una espera de ingesta de 306 ms y 18 drops del MMR. Los
cierres sin espera LVGL duraron 85–93 ms y no tuvieron drops. El tick de 1 Hz (`UpdateStatusBar`)
también esperó LVGL entre 50 y 212 ms durante la reproducción.

El acoplamiento entre la espera del main y la parada de `ProcessingTask` está **observado**. Su
mecanismo (herencia de prioridad o ceder CPU en el core 0) **no está demostrado**.

## 2. Cambio (solo con `CONFIG_SPUC_MAIN_LVGL_NONBLOCKING=y`)

| Pieza | Comportamiento 2K.3 |
|---|---|
| `HandleStateChangedEvent()` | Ejecuta primero el trabajo de audio de cada estado, en el orden relativo original: `EnableVoiceProcessing`, `EnableWakeWordDetection`, `StartListeningAudio` / `ConfigureWakeWordForListening`, `ResetDecoder`, y el LED. Después marca `state_visual_pending_` y llama a `TryApplyStateVisuals(10 ms)`. |
| `ApplyStateVisuals(state)` | Contiene exactamente las llamadas de pantalla que hacía el handler original en cada estado: estado, emoción, `ClearChatMessages`, `SetChatMessage("system","")`, y se respeta `last_error_message_`. Se ejecuta con el lock tomado. |
| `TryApplyStateVisuals(t)` | Toma el lock con `DisplayTryLockGuard(display, t)`. Si falla, deja los flags levantados (coalescidos: solo vale el estado más reciente, sin cola) y cuenta `vdef`. Si lo consigue, aplica primero el borrado del mensaje de sistema y luego los visuales del estado **actual**, y registra `vrec`. |
| `HandleClockTick()` | Primero `TryApplyStateVisuals(1)` y luego `UpdateStatusBar()` bajo `DisplayTryLockGuard(display, 1)`. Si el lock está ocupado, omite ese segundo (`tskip`). No acumula ni reintenta en bucle: el siguiente tick redibuja los valores vigentes. |
| `OnAudioChannelClosed` | Ahora llama a `FinishAudioChannelClosed()`, que marca `clear_system_chat_pending_` y llama a `SetDeviceState(Idle)` primero. Si el estado no cambia o la transición se rechaza, intenta los visuales directamente, porque `TransitionTo` del mismo estado no notifica. |
| `ShowStartupWakeWordHint` | Espera mientras queden visuales pendientes, para que un `ClearChatMessages` diferido no borre la pista. Se reintenta en cada vuelta del bucle. |
| `DisplayTryLockGuard` (`display.h`) | Lock acotado y recursivo. Fuerza un timeout mínimo de 1 ms, porque `lvgl_port_lock(0)` significa esperar para siempre. 1 ms equivale a 0 ticks a 100 Hz, es decir, un intento puro. |
| Kconfig | `SPUC_MAIN_LVGL_NONBLOCKING` (solo con esta placa, default `n`) y `SPUC_MAIN_LVGL_TRANSITION_TIMEOUT_MS` (1–100, default 10, un tick). |
| Diagnóstico D2K2 | Se conserva entero. Con el flag activo añade `vdef`, `tskip` y `vrec` en la línea `main`. Con el flag apagado, la disposición de `diag2k2::g` queda idéntica a 2K.2-diag. |

Sin cambios en prioridades, afinidades, SPI, DMA, LVGL (`flush_wait_cb` no se toca), Opus, UDP,
AFE, tamaños de cola ni Fetch Credits. Ningún trabajo de audio se ejecuta con el lock LVGL tomado.
Lo comprueban un test de contrato y el contador `audio_under_lvgl` del harness. Ninguna tarea nueva
llama a LVGL: todo ocurre en la tarea principal, igual que antes.

El handler original, el bloque del tick y la lambda de cierre (2K.2-diag y sin diag) se conservan
literalmente bajo `#elif` / `#else`. La variante nueva es
`spuc-s3-n16r8-dualmic-st7789-2k3-lvgl`: las opciones de `-2k2-diag` más
`CONFIG_SPUC_MAIN_LVGL_NONBLOCKING=y`. No se ha aplicado a C3, P4 ni a otras placas.

### Análisis por estado

- **Idle/Unknown:** la voz se apaga y el WakeNet se activa antes de tocar la pantalla. El reset y
  los controles del AFE ya no esperan a LVGL.
- **Listening:** `StartListeningAudio` (o la espera por drenaje en modo auto) y la configuración
  del WakeNet se ejecutan antes de dibujar «Escuchando».
- **Speaking/Notifying:** voz apagada, WakeNet del AFE y `ResetDecoder` antes de dibujar «Hablando».
- **Connecting/WifiConfiguring:** se mantienen sus llamadas originales, en el mismo orden.
- **Invalidación de resultados y generación de sesión:** no se tocan. Las ejecuta `AudioService` al
  recibir los mismos controles, en el mismo orden.

## 3. Validación en host con código de producción

`scripts/tests/test_lvgl_2k3.py` compila el `application.cc` real con
`scripts/tests/fixtures/app_lvgl_main.cc`. Combina el `AfeAudioEngine` real (Fetch Credits) con
fakes de Display (con `recursive_timed_mutex` y un hilo que retiene LVGL), Board, StateMachine y un
coste de feed de 55 ms, parecido al de campo. Cada escenario se ejecuta con el flag OFF y ON.

**Modelo `pi=1`:** mientras el main espera el lock, `ProcessingTask` no avanza. Es un **modelo** de
la observación física de 2K.2-diag, no una demostración del mecanismo. Con `pi=0` (sin
acoplamiento), el host no muestra diferencias de audio entre OFF y ON. Ese test de honestidad
también pasa.

| Escenario (pi=1) | OFF: espera main / rlat / ingesta / drops MMR | ON: espera main / rlat / ingesta / drops | ON: vdef / tskip / vrec |
|---|---|---|---|
| LVGL libre | 0 / 37 ms / 10 ms / 0 | 0 / 37 ms / 10 ms / 0 | 0 / 0 / – |
| hold 80 ms | 80 ms / 81 ms / 51 ms / 0 | 10 ms / 37 ms / 10 ms / 0 | 1 / 0 / 0,47 s |
| hold 310 ms (como en campo) | 310 ms / 311 ms / 283 ms / **18** | 10 ms / 37 ms / 10 ms / **0** | 1 / 0 / 0,70 s |
| hold 1200 ms (> timeout) | 1200 ms / 1201 ms / 1165 ms / 106 | 10 ms / 36 ms / 10 ms / 0 | 1 / 0 / 1,59 s |
| cierre + tick simultáneos | 310 ms / 312 ms / 283 ms / 17 | 10 ms / 37 ms / 10 ms / 0 | 1 / 1 / 0,70 s |
| reset AFE pendiente en Idle | 310 ms / 312 ms / 222 ms / 17 | 10 ms / 97 ms / 10 ms / 0 | 1 / 0 / 0,70 s |
| 5× Listening/Speaking/Idle (hold 150) | 150 ms / 151 ms / 142 ms / 9 | 10 ms / 37 ms / 10 ms / 0 | 5 / 0 / 0,54 s |
| fallos de lock en varios ticks (3,5 s) | 3500 ms / 3502 ms / 3473 ms / 336 | 10 ms / 37 ms / 10 ms / 0 | 4 / 3 / 3,89 s |
| hold 310, pi=0 (sin acoplamiento) | 310 ms / 36 ms / 10 ms / 0 | 10 ms / 37 ms / 10 ms / 0 | 1 / 0 / 0,70 s |

En todos los escenarios y en ambos modos:

- pantalla final standby / neutral / chat vacío;
- `dup_status` 0, sin estados repetidos ni visuales duplicados;
- `audio_under_lvgl` 0 y `lock_violations` 0;
- `old_epoch_processed` 0 y `order_errors` 0, con generación y sesión íntegras;
- `vendor_warnings` 0 y `c_invalidated` 0, así que Fetch Credits no se ve afectado;
- sin deadlocks: todos los hilos terminan.

Con el lock ocupado, OFF hace una actualización de barra por cada tick que llega a esperar (4 en
`ticksfail`). ON omite y no acumula (1 barra y 3 `tskip`). La profundidad máxima del MMR baja de
12 a 5, salvo con el reset pendiente, donde queda en 9. Log completo:
`tmp/phase2k3-evidence/host-lvgl-2k3.log`.

Resultados:

- Suite host completa: **299 tests OK, 5 skipped** (`tmp/phase2k3-evidence/host-full.log`).
- `test_lvgl_2k3`: 10 de 10.
- `test_afe_fetch_credits`: 20 de 20.
- `test_diag_2k2`: 7 de 7. Se amplió su regex de contrato para aceptar `#elif CONFIG_SPUC_DIAG_2K2`.

## 4. Compilación y comparación

| Artefacto | SHA-256 | Resultado |
|---|---|---|
| **Candidata S3 2K.3** (`artifacts/build/xiaozhi.bin`, 2 623 664 B) | `f2ffe2be6d55f818d3fd89c266e3cb1c0d613df05a0936e807a356c9104a3a3c` | Build OK. Una recompilación da los mismos bytes salvo metadatos de build. |
| S3 con el flag OFF (`fix-off/`) | `38d80984…` | Frente a 2K.2-diag (`623f267e…`): solo cambian 2 constantes de línea `ESP_ERROR_CHECK` en `ShowStartupWakeWordHint` y los metadatos. Diff de símbolos vacío; sdkconfig idéntico. |
| C3 | `74d885f9…` | Frente a 2K.2 (`fbc3dc5b…`): solo constantes de línea y metadatos. Diff de símbolos vacío; flag ausente. |
| P4 | `130f217e…` | Frente a 2K.2 (`dfd0b933…`): ídem. |

Candidata frente a 2K.2-diag:

- **sdkconfig:** solo añade `CONFIG_SPUC_MAIN_LVGL_NONBLOCKING=y` y
  `CONFIG_SPUC_MAIN_LVGL_TRANSITION_TIMEOUT_MS=10`.
- **Imágenes idénticas:** bootloader, tabla de particiones, `ota_data_initial`, assets,
  `flash_args` y `dependencies.lock`.
- **Tamaños:** `.flash.text` +256 B, `.dram0.data` +80 B, `.dram0.bss` +16 B.
- **Símbolos nuevos:** `ApplyStateVisuals`, `TryApplyStateVisuals`, `HandleClockTick`,
  `FinishAudioChannelClosed`. Además, `diag2k2::g` crece +68 B.
- Evidencias en `tmp/phase2k3-evidence/`: `symbol-diff-vs-2k2.txt`, `section-diff-vs-2k2.txt`,
  `*-bytediff.txt`, `regress/`.

`tmp/phase2k3-evidence/finalize.py` archiva la candidata y comprueba la integridad de G-O, 2I, 2J,
2J.1, 2K, 2K.1, 2K.2-diag, `phase2k1-physical`, `phase2k1-close`, `phase2k2-physical`, Waveshare y
SPuCAssistant (`20926ee`, limpio). Después escribe `artifacts/sha256.json` (17 entradas). Salida:
`verified`.

## 5. Comparación de comportamiento esperada (OFF frente a ON)

| Aspecto | 2K.2-diag (OFF) | 2K.3 (ON) |
|---|---|---|
| Espera del main por LVGL en una transición | Ilimitada (310 ms en campo) | ≤ 1 tick (10 ms) |
| Reset/controles del AFE en Idle | Después de la pantalla | Antes de la pantalla |
| Tick con LVGL ocupado | Espera (50–212 ms en campo) | Lo omite y redibuja en el siguiente |
| Pantalla de la transición | Inmediata | Inmediata si el lock está libre; si no, hasta ~1 tick después (0,5–0,7 s típico) |
| Estados intermedios con LVGL ocupado | Se dibujan todos | Solo el último (sin parpadeo de estados viejos) |
| Audio, Opus, UDP, AFE, prioridades | — | Sin cambios |

## 6. Riesgos residuales y límites

- **Fuera de alcance:** `SetChatMessage` (subtítulos), `SetEmotion` desde mensajes del servidor y
  otras llamadas de pantalla siguen tomando el lock con espera larga desde el main. Pueden volver a
  bloquearlo durante la reproducción.
- `UpdateStatusBar` ahora se ejecuta entero con el lock tomado (es recursivo, así que no hay
  deadlock). Si la barra hace trabajo lento, ese trabajo retiene LVGL un poco más.
- **Retrasos visuales:**
  - la pantalla puede actualizarse hasta ~1 s tarde;
  - una emoción enviada por el servidor justo después de una transición diferida puede quedar
    sobrescrita, como mucho durante 1 s, por la emoción por defecto del estado;
  - con LVGL bloqueado varios segundos, la barra no se refresca mientras dure.
- El beneficio de audio depende de que el acoplamiento observado sea real. Si en campo el bloqueo
  de `ProcessingTask` tuviera otra causa, 2K.3 solo eliminaría la espera del main.
- Validación limitada a host y compilación: **no hay validación física**.

## 7. Plan físico (solo con autorización)

1. Preflight y escritura única de la app (la NVS no se toca; se compara su hash antes y después).
2. Repetir el guion de 2K.2: A reposo, B cierres (≥ 5), C conversación, D música.
3. Criterios de aceptación:
   - `main lvgl` ≤ ~10 ms en las transiciones;
   - `vdef`, `tskip` y `vrec` presentes, con `vrec` < 1,5 s;
   - rlat/clat en los cierres comparables a los de 85–93 ms;
   - 0 drops del MMR en los cierres;
   - huecos de encode > 120 ms ausentes o menos frecuentes;
   - pantalla final correcta y sin warnings del AFE.
4. Rollback: reinstalar 2K.2-diag (`623f267e…`, en `tmp/phase2k2-evidence/artifacts/`).
