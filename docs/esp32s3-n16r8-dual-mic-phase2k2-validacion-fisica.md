# Fase 2K.2-diag — Instalación y validación física

**Fecha:** 2026-11-20, de 12:35 a 13:02 UTC.

**Dispositivo:** ESP32-S3 v0.2, MAC `<MAC_ESP32>`, USB `1a86:55d3` con número de serie
`<USB_SERIAL>` (`/dev/serial/by-id/…<USB_SERIAL>-if00` → `/dev/ttyACM0`).

**Estado final:** queda instalada **2K.2-diag**, sin rollback.

**Evidencias:** `tmp/phase2k2-physical/`, con índice `sha256.json`:

- `installation/`: preflight, comandos y lecturas de flash;
- `capture/`: log UART íntegro `.raw`/`.log`, `events.jsonl`, `summary.json` y `analysis.json`;
- `capture-d2k2.jsonl`: 296 ventanas D2K2;
- `observations.jsonl`, `mmr-events.txt` y los scripts de análisis.

## 1. Preflight e instalación

| Comprobación | Resultado |
|---|---|
| Artefacto | 2 623 312 B, `623f267e…`; índice `sha256.json` verificado; `CONFIG_SPUC_DIAG_2K2=y`; no se recompiló |
| Recuperación | 2K.1 `6aae9061…` y 2J.1 `fa2d63f9…` íntegros |
| Puerto | identificado por by-id/udev (VID:PID y número de serie); libre antes y después (`fuser`) |
| Chip | ESP32-S3 (QFN56) v0.2, MAC, 16 MB, PSRAM 8 MB |
| App instalada | 2K.1: `verify-flash` correcto y relectura independiente `6aae9061…` |
| Particiones | la tabla física coincide con la compilada; `ota_0` en `0x20000`, 0x3f0000 |
| otadata | entrada 0 con seq=1 y CRC válido, entrada 1 vacía: partición activa `ota_0` |
| Hashes previos | arranque `0823a841…`; NVS+otadata+phy `e05657f6…` |
| Escritura | **una sola**, en `0x20000`: 2 623 312 B en 22 s, "Hash of data verified" |
| Verificación | `verify-flash` correcto; relectura `623f267e…` |
| Después | regiones de arranque y persistentes **idénticas** byte a byte |

La región persistente es `e05657f6…`, distinta de la registrada tras la instalación de 2K.1
(`5b37688d…`). El cambio se produjo entre las dos sesiones, con el dispositivo funcionando (el
firmware escribe en NVS en uso normal). Esta instalación no la modificó.

## 2. Captura y arranque

- **Duración:** 1 517 s, con un solo arranque (`boots=1`) y cierre ordenado.
- **Reset al abrir el puerto:** `rst:0x1 (POWERON)` 0,2 s después de abrirlo, igual que en 2K.1. Es
  la transición de DTR/RTS al abrir el CDC-ACM; no hubo ningún reinicio por software.
- **Versión:** 2K.2-diag, compilada `Nov 20 12:14:47`, ELF `3c7470505…`.
- **Red:** Wi-Fi `<SSID_HOME>`, MQTT conectado e Idle a los 15,7 s. El botón BOOT está configurado
  (no se probó).
- **Calibración D2K2:** `op=3205 op_cpu=5680 event=6285 ns`. Está medida con la pila del reportero
  en PSRAM, así que probablemente sobrestima el coste de los contadores reales, que están en RAM
  interna.
- **Informes:** 296, cada 5,04–6,2 s (nunca más de 30 s sin informe). El reportero consumió
  2–10 ‰ de un núcleo (límite: 20).
- **Ninguna incidencia de AFE ni del sistema:** 0 `Ringbuffer of AFE is empty`, 0 `FEED full`,
  0 WDT/panic/assert/`E`, y ningún warning nuevo de la instrumentación.
- **`AFE fetch` final:** feeds=23381, attempts = results = 46692, con timeouts, errors,
  invalidated y rejects a 0.
- **Memoria:** SRAM libre 137–138 KB, mínimo 33 468 B (igual que 2K.1). La PSRAM libre no se puede
  dar: el firmware no la imprime.

## 3. Cronología de las pruebas (tiempos de log del dispositivo)

| Tiempo | Prueba / evento |
|---|---|
| 103–326 s | **A** Idle, 223 s |
| 437 s | Palabra de activación, sesión 1. **MMR drop +2** al abrir la sesión (438,13 s) |
| 495–500 s | "Adiós" → `goodbye` del servidor a 500,4 s → Idle en 90 ms (**cierre 1**) |
| 517–917 s | Sesión 2, de **C**: conversación larga. Los tres "adiós" se respondieron con un texto que acaba en "…END" y **sin `goodbye`**; la sesión siguió abierta |
| 917 s | El servidor cierra por inactividad ("¿Sigues ahí?…") → Idle en 90 ms (**cierre 2**) |
| 1 156–1 298 s | Sesión 3, de **D**: música "远方" de 1 170 a 1 268 s. El usuario marca "ahora" a ≈ 1 272,7 s |
| 1 298,5 s | "Ya está bien" → `goodbye` → Idle (**cierre 3**). **MMR drop +18** |

Hubo tres cierres ordenados por el servidor; dos con despedida y uno por inactividad. El usuario
confirma que en el último el "adiós" sí funcionó.

## 4. Resultados por prueba

### A — Idle (174 ventanas en todo el log)

CPU en ‰ de un núcleo (media, rango):

| Tarea | ‰ |
|---|---|
| `afe_ingress` | **600** (541–625) |
| `audio_afe` | 192 |
| `audio_input` | 26 |
| Tmr Svc | 9 |
| `esp_timer` | 6 |
| `taskLVGL` | 1 |
| `main` | 0 |
| idle núcleo 0 / núcleo 1 | 357 / 796 |

- El `feed()` del vendor (AEC+SE) dura **41 ms de cada 64 ms**. Los 79 feeds de cada ventana fueron
  desalojados (`rt>0`), porque son más largos que un slice.
- Huecos de la ingesta de 50–54 ms y profundidad MMR de 4, que es la consecuencia directa de un feed
  de 41 ms.
- El reportero que ya existía (Tmr Svc, prioridad 1) tarda 56 ms cada 5 s; tras las sesiones,
  150–330 ms.

### B — Cierres de sesión

| | Cierre 1 (500 s) | Cierre 2 (917 s) | **Cierre 3 (1 298 s)** |
|---|---|---|---|
| `Closing audio channel` → Idle | 90 ms | 90 ms | 10 ms |
| `main close` / `cchat` / `udpc` | 85 / 79 / 4 ms | 93 / 84 / 1 ms | 9 / 0,6 / 1,8 ms |
| `main state` (HandleStateChangedEvent) | 1,1 ms | 1,7 ms | **311 ms** |
| `main lvgl` (espera del lock, etiqueta `main`) | 79 ms | 83 ms | **310 ms desde 1 298,500 s** |
| Reset/control pedido → aplicado (`rlat`/`clat`) | 121 ms | 21 ms | **322 ms (1 298,488 → 1 298,810 s)** |
| `rbusy`/`cbusy` (try_lock fallido) | 7/7 | 0 | 10/6, **solo entre 1 298,489 y 1 298,497 s** |
| `ing wait` (motivo) | 58 ms (3) | 1,4 ms (3) | **306 ms (3), desde 1 298,505 s** |
| `ing gap` / profundidad MMR | 81 ms / 10 | 69 ms / 6 | **318 ms / 12** |
| MMR drop | 0 | 0 | **18, de 1 298,633 a 1 298,803 s** |
| `afe ctl` / `rst` / `voice` / `fetch` | 28 µs / 44 µs / 0,4 ms / 8,5 ms | 19 µs / 44 µs / 0,3 ms / 8,7 ms | **28 µs / 43 µs (a 1 298,810) / ≤ 1,9 ms / ≤ 9,3 ms** |
| `ing feed` | 71 ms | 64 ms | 75 ms |
| CPU lvgl / idle1 | 108 / 586 | — | **483 / 223** |

**Cronología del cierre 3**, el que reproduce el fallo:

1. 1 298,488 s: el canal se cierra y se pide el reset y los controles del AFE.
2. 1 298,489–1 298,497 s: `ProcessingTask` intenta aplicarlos 10 veces, pero la ingesta tiene el
   mutex de entrada tomado (un `feed()` de 75 ms).
3. 1 298,500 s: la tarea principal entra en HandleStateChangedEvent(Idle) y **se bloquea 310 ms
   esperando el lock LVGL**. Durante ese tiempo `ProcessingTask` **no vuelve a intentarlo ni hace
   nada**.
4. La ingesta espera (306 ms) y la cola MMR se llena: 18 descartes.
5. 1 298,810 s: en el mismo milisegundo en que la tarea principal obtiene el lock, `ProcessingTask`
   aplica los controles y el reset (operaciones de 28 y 43 µs).

### C — Conversación realtime (62 ventanas con reproducción en todo el log)

CPU en ‰ de un núcleo (media, rango):

| Tarea | ‰ |
|---|---|
| `afe_ingress` | **769** (656–852) |
| `opus_codec` | 244 |
| `taskLVGL` | 263 (0–750) |
| `audio_afe` | 21 |
| `main` | 15 |
| `udp_receive` | 12 |
| idle núcleo 0 / núcleo 1 | **129** (34–248) / 436 (37–764) |

- El feed del vendor sube a 56–75 ms por bloque de 64 ms.
- **Tick de reloj:** espera el lock LVGL ≥ 50 ms en 33 de 62 ventanas (máximo 212 ms), siempre con
  la etiqueta `main` y en la fase del tick.
- **Huecos entre codificaciones (`encg`):** ≥ 120 ms en 42 de 62 ventanas con reproducción (máximo
  330 ms). En las 42 ventanas con LVGL en reposo, el máximo es **79,6 ms**.
- **Espera de cada trama en la cola de encode (`encw`):** como mucho 45 ms. Los 17 `encdrop` ocurren
  solo en ventanas con reproducción.
- **Cortes de reproducción** (detalle en §5).

### D — Música (1 170–1 268 s)

| Silencio de reproducción (`wri`) | Hueco de llegada UDP (`udpg`) | Paquetes perdidos |
|---|---|---|
| 1,29 s desde 1 174,35 s | 1,80 s desde 1 173,83 s | 10 (1 175,9–1 176,0 s) |
| 0,89 s desde 1 241,12 s | 1,82 s desde 1 240,18 s | 18 (1 242,3–1 242,5 s) |
| **1,03 s desde 1 266,99 s** ("ahora" a ≈ 1 272,7 s) | 1,50 s desde 1 266,52 s | 1 (1 269,27 s) |

En toda la música: `dfull`, `dstale` y `dnspk` a 0; decode ≈ 10–12 ms; ráfaga máxima tras un hueco
de 5 paquetes (por debajo del buffer de recepción de 6); `udp_receive` ≤ 18 ‰.

## 5. Conclusiones

### Demostrado (contadores, marcas de tiempo y secuencia)

1. **El fallo del cierre es un bloqueo de `ProcessingTask` de unos 310 ms, ligado a la espera del
   lock LVGL de la tarea principal.** En el cierre 3:
   - `ProcessingTask` dejó de ejecutarse exactamente mientras la tarea principal esperaba el lock
     LVGL (1 298,500–1 298,810 s) y retomó el trabajo en el mismo milisegundo en que la principal
     lo obtuvo;
   - sus propias operaciones eran cortas (≤ 9 ms), así que no estaba ocupada en el AFE;
   - la ingesta esperó el reset y los controles (306 ms) y la cola MMR se desbordó (18 bloques).

   No lo causan los créditos, las llamadas del vendor ni el `feed()`. El retraso de la ingesta no
   es falta de CPU propia: esperaba por los controles.
2. Los cierres 1 y 2 tuvieron esperas del lock LVGL más cortas (79–83 ms) y no produjeron descartes.
   La magnitud del fallo depende de cuánto tiempo esté ocupado LVGL en ese momento.
3. **La espera periódica de 1 Hz es real.** Durante la reproducción, el tick de reloj
   (UpdateStatusBar) espera el lock LVGL 50–212 ms. Los huecos de encode de más de 120 ms y todos los
   `encdrop` aparecen solo cuando LVGL está activo.
4. **Sesión que no se cierra:** el servidor responde a "adiós" con texto que acaba en "END" y no
   envía `goodbye`. El dispositivo no recibió ningún `goodbye` en esos casos.
5. **Cortes por el servidor o la red:**
   - huecos de llegada de 0,3 a 2,1 s, con pérdidas (19 saltos de secuencia y 0 duplicados), que
     dejan la reproducción en silencio 0,4–1,7 s;
   - el servidor termina una respuesta a mitad de frase (830,1 s), sin descartes locales.
6. **Descarte local por estado:** tras una orden de fin del servidor, el audio de la respuesta
   siguiente ("De nada…") llegó sin una nueva orden de inicio. El dispositivo descartó 47 paquetes
   (`dnspk`, 666,9–669,6 s). Es el filtro original de Xiaozhi; el desencadenante es la secuencia de
   mensajes del servidor.
7. **Carga:** durante la reproducción la ingesta AFE ocupa el 77 % del núcleo 0 de media (hasta
   85 %), con un 3–25 % libre.
8. La instrumentación no causó errores, y el coste del reportero fue ≤ 10 ‰.

### Probable (compatible, sin causalidad cerrada)

1. **Mecanismo del bloqueo de `ProcessingTask`:** el lock LVGL es un mutex con **herencia de
   prioridad**.
   - Cuando la tarea principal (prioridad 10) espera por él, `taskLVGL` (prioridad 1, núcleo 1)
     sube a 10 mientras dibuja y espera de forma activa el envío SPI a 1 MHz (≈ 77 ms por franja de
     9,6 KB).
   - Durante ese tiempo dejaría sin CPU en el núcleo 1 a `audio_afe` (3, sin afinidad), además de a
     `opus_codec` y `udp_receive`.
   - Lo apoyan la coincidencia exacta de inicio y fin y la CPU de LVGL del 48–75 % en esas ventanas.
   - Falta demostrar en qué núcleo estaba `audio_afe` y por qué no migró al núcleo 0. Haría falta
     una traza de scheduling.
2. **Los `encdrop` los provoca el productor (`ProcessingTask`), no Opus.** Hay huecos de 113–330 ms
   entre codificaciones, pero las tramas casi no esperan en la cola (≤ 45 ms). Eso indica que no
   llegan tramas y luego llegan en ráfaga.
3. **Los huecos UDP vienen de aguas arriba** (red, AP o servidor). En el dispositivo no hay ráfagas
   que superen el buffer de recepción, la tarea de recepción apenas usa CPU y no hay rechazos de
   decode. No se puede localizar sin una captura de red.

### Descartado

- Los créditos o el fetch del AFE como causa: 0 timeouts e invalidaciones; ctl/rst de 20–50 µs.
- `feed()` ni el consumidor (`voice`) como causa del bloqueo del cierre: ≤ 75 ms y ≤ 1,9 ms.
- El cierre UDP (`udpc` ≤ 4,4 ms) ni la red local en el cierre.
- El decode Opus lento como causa de los cortes: ≈ 10–12 ms; picos aislados de 52–112 ms y
  desalojados.
- La cola de decode llena (`dfull` 0) y los rechazos por generación (`dstale` 0).
- El buffer UDP local desbordado como causa principal: ráfagas ≤ 5.
- La instrumentación D2K2 como fuente de carga o errores.

## 6. Límites

- Solo un cierre reprodujo el fallo. Los otros dos tuvieron esperas LVGL cortas, así que la
  frecuencia real queda sin medir.
- No hay traza de scheduling: el mecanismo de herencia de prioridad es una inferencia.
- `rt` solo indica si la tarea fue desalojada.
- No se midió la PSRAM ni se hizo captura de red.
- La calibración del coste está sesgada por la pila en PSRAM.
- La prueba D duró 98 s, no 3 min (la reproducción la eligió el servidor).

## 7. Recomendación (sin implementar)

Propuestas, de menor a mayor alcance. Cada una necesita su propia autorización y validación.

1. **Que la tarea principal no se bloquee en el lock LVGL durante las transiciones** (2K.3
   candidata, la propuesta mínima): en el cambio a Idle, aplicar primero los cambios de audio
   (`EnableVoiceProcessing`/`EnableWakeWordDetection`) y después la pantalla. Lo mismo en el tick:
   actualizar la barra con `lvgl_port_lock(0)` o un timeout corto y reintentar en el tick
   siguiente. Así se evita que una espera larga de la tarea de prioridad 10 suba de prioridad a
   LVGL. Es un cambio en código común (Application/Display), acotable con Kconfig.
2. **Quitar la espera activa del flush** en la placa SPuC: registrar en LVGL un `flush_wait_cb` que
   bloquee la tarea hasta que termine el DMA, en lugar de girar en `while(flushing)`. El CPU
   quedaría libre aunque LVGL herede prioridad.
3. **Revisar el reloj SPI de 1 MHz** del ST7789, que es el origen de los flush de ≈ 77 ms por
   franja. Se fijó en fases anteriores por motivos de hardware y requiere prueba física específica.
4. **Fijar `audio_afe` al núcleo 0** o desacoplar la ingesta del servicio de reset/controles. Cambia
   afinidades o la arquitectura de la ingesta, así que solo si 1–2 no bastan.
5. **Reducir el coste del reportero existente** (StreamTrace, 150–330 ms a prioridad 1) en las
   variantes que no lo necesiten.
6. **Problemas del servidor** ("END" sin `goodbye`, cortes de TTS, audio sin orden de inicio):
   reportarlos al servidor. Para los huecos UDP, la captura de red planificada en 2I.

Mantener 2K.2-diag instalada para repetir el escenario de cierre si hace falta. Siguiente paso
sugerido: implementar offline la propuesta 1 (con la 2 como opción) y validarla en host antes de una
nueva prueba física.
