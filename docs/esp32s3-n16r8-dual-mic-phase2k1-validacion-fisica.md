# Fase 2K.1 — Instalación y validación física (2J.1 frente a 2K.1)

**Fecha:** 2026-11-20, de 00:49 a 01:23 UTC.

**Dispositivo:** ESP32-S3 (QFN56) v0.2, MAC `<MAC_ESP32>`, USB `1a86:55d3` con número de serie
`<USB_SERIAL>` en `/dev/ttyACM0`. Flash de 16 MB y PSRAM de 8 MB.

**Estado final:** queda instalada 2K.1. No se ha hecho rollback.

**Evidencias:** `tmp/phase2k1-physical/`, con `sha256.json` (49 ficheros) que contiene:

- `reference-2j1/` y `capture-2k1/`: logs UART íntegros (`.raw` y `.log`), `events.jsonl`,
  `summary.json` y `analysis.json`;
- `installation/`: preflight, comandos, lecturas de flash y verificaciones;
- `observations.jsonl`: observaciones humanas con hora UTC;
- `mmr-events.txt`, `analyze.py` y `mmr_events.py`.

## 1. Preflight (todas las comprobaciones pasaron antes de escribir)

| Comprobación | Resultado |
|---|---|
| Artefacto | `tmp/phase2k1-evidence/artifacts/build/xiaozhi.bin`, 2 614 384 B, SHA-256 `6aae9061c5d4df9a81e2963f0d49adabfe6e7d12c07009015a3bf511a69e6feb`. Todo el `sha256.json` del archivo verificado; sdkconfig con `CONFIG_SPUC_AFE_FETCH_CREDITS=y`. No se recompiló. |
| Recuperación 2J.1 | `fa2d63f9…`, 2 613 008 B, íntegro |
| Identidad | `udevadm`: VID:PID y número de serie correctos. `esptool flash-id`: ESP32-S3 v0.2, MAC, 16 MB, PSRAM 8 MB |
| Puerto | `fuser`: libre antes y después |
| App instalada | `verify-flash 0x20000` con 2J.1: digest correcto. Además, el arranque de referencia informaba del ELF `b299fe3d5…` y de la compilación `Nov 19 20:00:04` (los de 2J.1). |
| Particiones | La tabla física es idéntica a la compilada: `ota_0` en `0x20000` con 0x3f0000 B, mayor que el binario; sin partición factory |
| Arranque | otadata: entrada 0 con seq=1 y CRC válido, entrada 1 vacía. Partición activa: `ota_0` |
| Hashes previos | Región `0x0–0x9000` (bootloader y tabla): `0823a841eff3638c…`. Región `0x9000–0x10000` (NVS, otadata, phy_init): `5b37688d837b58f2…` |

## 2. Instalación

- Una sola escritura, `write-flash 0x20000`: 2 614 384 B en 22 s, con "Hash of data verified".
- `verify-flash` independiente: digest correcto.
- Relectura completa de la partición: SHA-256 `6aae9061…`.
- Las regiones de arranque y persistentes son **idénticas byte a byte** antes y después.
- No se borró nada, no se tocaron bootloader, tabla, otadata, assets ni NVS, y no hubo reintentos.
- Registro `WRITE_ATTEMPTED` / `FLASH_VERIFIED` creado.

## 3. Resets observados

Al abrir el puerto, en las dos capturas, el chip arrancó 0,2 s después con
`rst:0x1 (POWERON), boot:0x8 (SPI_FAST_FLASH_BOOT)`:

- No había datos previos ni backtrace, y no es una causa de software, watchdog ni pánico.
- Se atribuye a la transición de las líneas DTR/RTS que hace el kernel al abrir el CDC-ACM, antes
  de que pyserial las fije a False. Es decir, un reset por EN.
- En la captura de 2K.1 ese reset sirvió de arranque tras la instalación, así que **no se usó el
  reset planificado**.
- Durante la ventana vigilada no hubo **ningún** reinicio adicional (boots=1 en ambas capturas).
- El cierre fue ordenado (`close_attempt` → `closed`).

## 4. Resultados medidos

| Métrica | 2J.1 (referencia, 300 s, solo Idle) | 2K.1 (1 531 s: Idle, sesiones, música) |
|---|---|---|
| `Ringbuffer of AFE is empty` | **9 940** (34,7/s en Idle) | **0** |
| Peso de ese warning en la UART en Idle | 95,8 % | 0 % |
| UART total (B/s) | 2 651 (Idle 2 745) | 171 (Idle 94) |
| `AFE(FEED) is full` | 0 | 0 |
| Warning propio "AFE fetch without data" | — | 0 |
| Fatales (WDT, LoadProhibited, pánico, assert) | 0 | 0 |
| Líneas `E (` | 0 | 0 |
| `AFE fetch:` al final | — | feeds=23591, attempts=results=47146, timeouts=errors=invalidated=rejects=0, stale=25 |
| MMR drop / expired / gaps | 0 / 0 / 0 | **35** / 0 / 0 (dos eventos, ver §6) |
| RX drop / gap | 0 / 0 | 3 / 2 (patrón preexistente, ver §6) |
| `Encode queue is full` | 0 (sin sesiones) | 7 en 10 turnos `speaking` (2J.1 anterior: 5 en 8, y 1 en 2) |

Sobre la relación `results ≈ 2 × feeds`: 2 × 23591 = 47182 y results = 47146. La diferencia de 36
corresponde a créditos borrados por los resets de sesión (`reset_buffer` junto con `Reset()`) en
los cambios de estado. No hubo ningún fetch sin datos: attempts = results y timeouts = 0.

Funcionamiento: arranque correcto, Wi-Fi `<SSID_HOME>` (Got IP a los 9,8 s), MQTT conectado e Idle a
los 13,8 s. El botón BOOT de 5 s aparece configurado en el log (`SpucBootBtn`), pero no se probó,
tal como se pidió.

## 5. Pruebas acústicas (observación humana, con hora UTC en `observations.jsonl`)

1. **Arranque:** normal; la interfaz gráfica se ve bien; el LED del puerto serie está apagado (no
   hay tráfico de warnings).
2. **Palabra de activación:** "Alexa" detectada (580,9 s); entra en escucha en ≈ 0,5 s.
3. **Preguntas breves:** la hora y el tiempo en Barcelona, transcritas y respondidas bien.
4. **Respuesta larga** (física cuántica, ≈ 40 s): correcta, sin cortes.
5. **Música relajante** (unos 3 min): "un par de chasquidos en todo el tiempo; en general ha
   sonado muy bien".
6. **Interrupción y cierre:** mientras sonaba la música dijo "Adiós". El asistente lo entendió, se
   despidió y cerró la sesión, y volvió a Idle (1272,3 s), estable hasta el final de la captura.

El usuario confirma que, tras una sola palabra de activación, puede hablar mientras el asistente
habla o suena música: lo entiende y se interrumpe. Esto indica que la captura y el AEC funcionan
durante la reproducción.

## 6. Incidencias

**MMR drop +18 (687,4 s) y +17 (1277,4 s).** Es nuevo frente a todas las capturas anteriores
(2J.1 ×2, 2I-b, 2I-i y B), en las que MMR drop se mantuvo siempre en 0.

- Ambos eventos ocurren en el cierre de sesión que ordena el servidor tras una despedida.
- En los dos casos la cola se llenó (`max=12`), lo que significa que la ingesta estuvo unos
  ≈ 300 ms sin vaciarla.
- En esos mismos dos cierres, el paso de `Closing audio channel` a `listening → idle` tardó
  **280 ms y 310 ms**. En el tercer cierre de 2K.1 tardó 0 ms y no hubo descartes.
- En las capturas anteriores ese paso tardó entre 0 y 110 ms (9 cierres).

La tarea principal (prioridad 10, núcleo 0) ejecuta el paso a Idle, y la de ingesta (prioridad 3,
núcleo 0) vacía la cola. Que ambas se retrasen a la vez apunta a un bloqueo de unos 300 ms en el
núcleo 0 durante el cierre.

**Causa: no demostrada.** Esta build no lleva trazas de scheduling. Las hipótesis pendientes de
análisis son:

- una interacción de la nueva espera por eventos con el reset y los controles del AFE en ese
  cambio de estado;
- un trabajo largo en la tarea principal o en el núcleo 0 (por ejemplo LVGL/LCD, o el cambio de
  ahorro de energía del Wi-Fi), que antes quedaba enmascarado.

Impacto observado: se pierden ≈ 170–180 ms de micrófono justo al cerrar la sesión, cuando ya no
se captura voz útil. No se ha observado efecto audible ni funcional.

**RX drop/gap de +1 o +2 en cambios de estado** (3 eventos). El mismo patrón aparece en 2J.1, 2I
y B, así que es preexistente.

**`Encode queue is full`** (7 en 10 turnos) y **un `wrong sequence` en MQTT**: con una proporción
similar a la de 2J.1. Preexistentes; no se relacionan con el AFE.

## 7. Conclusiones

**Demostrado (medido):**

- 2K.1 elimina por completo el warning `Ringbuffer of AFE is empty` (de 34,7/s a 0) en todos los
  estados, incluida la música.
- La UART en Idle baja un 96,6 % (de 2 745 a 94 B/s).
- La contabilidad es exacta: ningún fetch improductivo, ningún timeout, invalidación ni feed
  rechazado, y ningún `FEED full`.
- Arranque, Wi-Fi, MQTT, Idle y LCD funcionan, y no hay fatales ni reinicios en 25 min.

**Percepción humana (no medida):**

- La palabra de activación, las respuestas y la interrupción con música funcionan bien.
- La música suena bien, con "un par de chasquidos". No existe una valoración acústica equivalente
  de 2J.1 con música (su sesión física se centró en BOOT), así que **no está demostrado** si los
  chasquidos son nuevos o anteriores.

**No demostrado / pendiente:**

- La causa del bloqueo de ≈ 300 ms en el cierre de sesión y de su MMR drop. Es una regresión
  plausible de 2K.1, pero no confirmada.
- El efecto en CPU: no medido.
- La comparación acústica A/B controlada frente a 2J.1.
- El portal BOOT y la OTA en 2K.1 (no probados por indicación).

**Recomendación:** mantener 2K.1 como candidata, pero no darla por validada hasta explicar el
evento MMR del cierre de sesión. El siguiente paso propuesto es offline:

- reproducir en host la secuencia de cierre por goodbye (dos `UpdateActiveState` seguidos con el
  AFE activo) sobre el driver de producción;
- revisar qué ejecuta la tarea principal entre `Closing audio channel` y `SetDeviceState(Idle)`.

Si hace falta, se prepararía una build de diagnóstico con trazas de scheduling, que requeriría
una autorización nueva.
