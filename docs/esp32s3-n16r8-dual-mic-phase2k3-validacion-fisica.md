# Fase 2K.3 — instalación y validación física

- **Dispositivo:** ESP32-S3 N16R8 de pruebas (USB `1a86:55d3`, serie `<USB_SERIAL>`, MAC
  `<MAC_ESP32>`).
- **Variante:** `spuc-s3-n16r8-dualmic-st7789-2k3-lvgl`, app `f2ffe2be…a3a3c` (2 623 664 B).
- **Estado final:** 2K.3 queda instalada y el puerto está libre.
- **Comparación:** contra la captura física de 2K.2-diag (`tmp/phase2k2-physical/`).
- **Evidencias:** en `tmp/phase2k3-physical/`, con índice `sha256.json` (52 ficheros).
  - `installation/`: preflight, escritura y verificación.
  - `capture/`: UART íntegro `.raw` y `.log`, `events.jsonl`, `summary.json`, `analysis.json`.
  - `capture-d2k2.jsonl`: 339 ventanas D2K2.
  - `observations.jsonl`: observaciones del usuario. Hora local UTC+1; el arranque del dispositivo
    fue a las 14:23:15,58 UTC.
  - `metrics.json` (generado por `compare.py`), `stream-windows.txt` y `mmr-events.txt`.

## 1. Instalación

`installation/install_once.py` hizo una única escritura, sin reintentos ni borrados.

| Comprobación | Resultado |
|---|---|
| Artefacto | Tamaño y SHA-256 correctos. Las 17 entradas de `sha256.json` cuadran. Opciones activas: `AFE_FETCH_CREDITS=y`, `DIAG_2K2=y`, `MAIN_LVGL_NONBLOCKING=y`, `TRANSITION_TIMEOUT_MS=10` |
| Identidad | VID:PID, serie, ESP32-S3 v0.2, MAC, flash de 16 MB y PSRAM de 8 MB correctos. Puerto libre (`/dev/ttyACM0`, localizado por su id USB) |
| Particiones | Tabla física idéntica a la compilada. `ota_0` está en `0x20000` con tamaño `0x3f0000` |
| `otadata` | Seq 1, CRC válido; arranca `ota_0` |
| App instalada antes | 2K.2-diag `623f267e…`, confirmada con `verify-flash` y con una relectura independiente |
| Binarios de recuperación | 2K.2-diag y 2K.1 íntegros |
| Hashes antes | Arranque `0x0–0x9000` `0823a841…`; NVS, `otadata` y `phy_init` `6aa893b8…`; assets (2 MB en `0x800000`) `118157d2…` (igual a la imagen archivada) |
| Escritura | `write-flash 0x20000` una vez, terminada con «Hash of data verified» |
| Después | `verify-flash` correcto. La relectura completa da `f2ffe2be…`. Arranque, persistente y assets son idénticos byte a byte |

## 2. Arranque y captura

- **Duración:** 1 730 s, con un solo arranque. La captura se cerró ordenadamente y el puerto quedó
  libre.
- **Reset:** hubo un `rst:0x1 (POWERON)` 0,2 s después de abrir el puerto con DTR/RTS a 0, igual
  que en 2K.1 y 2K.2. No hubo más reinicios.
- **Versión:** compilada `Nov 20 2026 14:57:38` (es la candidata).
- **Red:** Wi-Fi `<SSID_HOME>` a los 7,3 s (RSSI −34), MQTT a los 13,8 s, después Idle. La pista de la
  palabra de activación se mostró.
- **Sin incidencias de sistema:** 0 errores de AFE (`Ringbuffer empty`, `FEED full`), 0 warnings
  propios, 0 panic/WDT/assert.
- **`AFE fetch` final:** feeds=26648, sin timeouts, errores, rechazos ni invalidaciones. Hay
  stale=15, frente a 49 en 2K.2; son resultados de una generación anterior que se descartan tras un
  reset, lo cual es normal.
- **Memoria:** SRAM libre ≈ 137,8 KB, mínimo 33 468 B, igual que en 2K.2.
- **Contadores nuevos** `vdef`, `tskip` y `vrec` presentes. Ya en el arranque el tick omitió 3
  actualizaciones de la barra en vez de esperar a LVGL.
- **Errores registrados:** `E EspUdp: Send failed errno=12` ×2, a los 1345,19 s. Coinciden con el
  envío de golpe de los 33 paquetes de la palabra de activación (se quedan sin buffers de TX). En
  2K.2 hubo 0, pero esa ruta no cambia en 2K.3.

## 3. Pruebas y observaciones

| Hora local | Tiempo del dispositivo | Observación del usuario y log |
|---|---|---|
| — | 103–326 s | **A** Idle, ~3 min. Estable. CPU: ingesta ≈ 60 %, `afe` 20 %, `idle1` 80 %. Tick ≤ 1 ms |
| 15:38 | 879–905 s | Sesión 1, «la hora»: «voz con cortes y finalmente no finaliza la voz». En el log, hueco de reproducción de 1,78 s y 16 paquetes perdidos (seq 60→76). Llega `goodbye` → Idle |
| 15:40 | 984–1062 s | Sesión 2: «se corta mucho, finaliza correctamente». Huecos de reproducción de 6,8 s y 1,26 s, y 42 paquetes perdidos. `goodbye` → Idle |
| 15:44 | 1277–1300 s | Sesión 3: cortes. `goodbye` → Idle |
| 15:45 | 1345–1406 s | Sesión 4: cortes. `goodbye` → Idle |
| 15:47 | 1432–1457 s | Sesión 5: igual. `goodbye` → Idle |
| 15:48 | 1490–1634 s | Sesión 6, **D** música. El servidor llama a `play_music` («逐梦») y responde «ya está sonando», pero **no envía audio**. Detalle en la sección 4.5. `goodbye` → Idle |
| 15:50 | — | Fin de las pruebas. Valoración general: «el audio es costoso de entender con los cortes» |

Hubo seis cierres ordenados, todos con `Received goodbye`. No hubo respuestas «END» sin cierre.

## 4. Resultados

### 4.1 Cierres de sesión: corregido

| Cierre (s) | close | state | lvgl main | ctl/rst AFE | rlat/clat | ing wait | prof. MMR | drop MMR | vdef / vrec |
|---|---|---|---|---|---|---|---|---|---|
| 905,5 | 13 ms | 4,8 ms | 4,6 ms | 20/44 µs | 1/1 ms | – | 6 | 0 | 1 / 0,60 s |
| 1062,4 | 35 ms | 3,3 ms | 2,3 ms | 14/30 µs | 82/50 ms | 63 ms | 7 | 0 | 1 / 0,24 s |
| 1299,9 | 10 ms | 5,0 ms | 4,8 ms | 16/29 µs | 83/50 ms | 72 ms | 7 | 0 | 2 / 0,85 s |
| 1406,4 | 13 ms | 2,1 ms | 3,8 ms | 14/41 µs | 71/71 ms | 4 ms | 6 | 0 | 2 / – |
| 1456,9 | 14 ms | 5,4 ms | 5,1 ms | 24/48 µs | 14/15 ms | 1 ms | 6 | 0 | 4 / – |
| 1634,4 | 9 ms | 5,1 ms | 4,9 ms | 19/42 µs | 87/86 ms | 32 ms | 5 | 0 | 1 / 0,73 s |
| **2K.2-diag** (3 cierres) | 9–93 ms | hasta **311 ms** | hasta **310 ms** | — | hasta **322 ms** | hasta **306 ms** | hasta 12 | **18** | — |

En la tabla, «–» en vrec significa que la recuperación se registró en una ventana posterior. El
`vrec` de 8 s de la ventana de 1406,4 s corresponde a un aplazamiento anterior (1394 s), no al
cierre.

### 4.2 Comparación global

| Métrica | 2K.2-diag | 2K.3 |
|---|---|---|
| Drops del MMR | 20 | **0** |
| `Encode queue is full` | 17 | **2** |
| Máximo de `HandleStateChangedEvent` (tras el arranque) | 311 ms | **9,9 ms** |
| Máximo del tick (espera de la barra) | 212 ms; 41 ventanas > 50 ms | **1,9 ms**; 0 ventanas |
| Ventanas con espera LVGL del main > 50 ms (tras el arranque) | 52 | **15**, todas fuera de las rutas corregidas |
| Espera máxima de la ingesta | 306 ms | 82 ms |
| Ventanas con `opus encg` > 200 ms | 13 de 118 | 4 de 72 |
| CPU media en ventanas con audio (‰): ingesta / opus / lvgl / main / udp / idle0 | 753 / 230 / 246 / 15 / 11 / 146 | 720 / 190 / 307 / 14 / 7 / 183 |
| Decode Opus (p50 / máx) | 11,4 / 112 ms | 11,1 / 64 ms |
| `i2s write` (máx) | ≈ 10 ms | ≈ 10–12 ms |

Las 15 esperas que quedan en 2K.3 llegan a 193 ms. Proceden de lambdas programadas
(`SetChatMessage` de subtítulos y similares) y no de transiciones ni ticks.

### 4.3 Visuales diferidos

- `vdef` = 86 y `tskip` = 187; los 26 aplazamientos registrados (`vrec`) se recuperaron.
- Al final de la captura no queda ninguno pendiente. Estado final: Idle, y las últimas ventanas
  tienen `vdef` y `tskip` a 0.
- **Problema nuevo, atribuible a 2K.3:** 7 recuperaciones tardaron más de 1,5 s: 1,8; 2,3; 3,5;
  5,8; 8,1; 11,2 y **24,3 s**. Todas fueron mientras el asistente hablaba, con `taskLVGL` hasta un
  74 % de un núcleo. Durante ese tiempo el texto de estado y la emoción podían ir atrasados; los
  subtítulos se seguían dibujando, porque usan la ruta bloqueante.
- **Causa probable:** el reintento del tick es un intento puro (1 ms son 0 ticks). Cuando LVGL
  retiene el lock casi de forma continua, el intento cae siempre en un instante ocupado. Una espera
  corta y acotada en el reintento (por ejemplo, 10–20 ms) probablemente lo resolvería sin volver a
  bloquear. No está implementado.
- El usuario no notó problemas de pantalla.

### 4.4 Cortes de voz: el audio no llega

Todas las ventanas con un hueco de reproducción de más de 300 ms (15 de 15) coinciden con un hueco
de recepción UDP de duración similar o con paquetes perdidos. El pipeline del dispositivo no se
retrasa:

- decode p50 de 11 ms;
- escritura I2S de unos 10 ms;
- `dfull` y `dstale` a 0;
- la CPU de opus, udp y main es igual o menor que en 2K.2.

La pérdida en el enlace de bajada es mucho mayor que en la sesión de 2K.2:

| | 2K.2-diag | 2K.3 |
|---|---|---|
| Paquetes de audio recibidos | 4 428 | 2 450 |
| Paquetes que faltan según el número de secuencia | 56 (1,25 %) | **153 (5,9 %)**, unos 9 s de audio |
| Huecos UDP > 300 ms (ventanas) | 47 | 44 |

Las pérdidas no se correlacionan con ráfagas de llegada (`burst`): 79 de los 153 paquetes perdidos
están en ventanas con ráfagas de 0–1. Eso no encaja con un desbordamiento del buzón UDP de lwIP
(`LWIP_UDP_RECVMBOX_SIZE=6`, tarea `udp_receive` de prioridad 1), que produciría pérdidas justo
después de ráfagas largas. La configuración de red y la ruta UDP son idénticas en 2K.2 y 2K.3.

### 4.5 Música

Tras `play_music` el dispositivo pasa a `listening` en ≈ 1,3 s y **no recibe ni un datagrama**: las
ventanas de 1526 a 1536 s y de 1551 a 1571 s tienen `udpg=-`. Tampoco descartó audio por estar
fuera de `speaking` (`dnspk=0`), así que no es el dispositivo el que descarta la música. En 2K.2,
`play_music` sí envió el audio («远方», 98 s).

## 5. Conclusiones

**Demostradas**

- Instalación íntegra: una sola escritura y las regiones protegidas (arranque, persistente y
  assets) quedaron idénticas.
- Las transiciones y el tick ya no esperan a LVGL: `state` ≤ 9,9 ms y tick ≤ 1,9 ms, frente a
  311 y 212 ms.
- En los cierres, el reset y los controles del AFE se aplican sin retraso por LVGL. Hubo 0 drops
  del MMR en 6 de 6 cierres y en toda la captura (en 2K.2 hubo 20).
- `Encode queue is full` baja de 17 a 2 y los huecos de encode > 200 ms bajan de 13 a 4 ventanas.
- Sin errores nuevos de AFE, sin reinicios y con WakeNet funcionando en las seis activaciones.
  Todos los visuales diferidos se recuperaron y el estado final es correcto.

**Probables**

- Los cortes de voz y la música inaudible tienen origen aguas arriba (servidor o red WAN), no en
  2K.3.
  - Los huecos de reproducción coinciden siempre con huecos o pérdidas de recepción.
  - La pérdida por secuencia es del 5,9 % frente al 1,25 %.
  - En la música, el servidor no envió audio.
  - La ruta UDP y su configuración no cambian.
- No se puede descartar del todo una pérdida en la pila de red del dispositivo: lwIP no tiene
  contadores de descarte.
- Las recuperaciones visuales lentas se deben al reintento sin espera del tick.

**Pendientes**

- Repetir una conversación y la música en otro momento o con otra red, para separar la calidad del
  servidor y de la red de la del firmware. Una referencia útil sería otro dispositivo o la placa
  Waveshare en las mismas condiciones; requiere autorización.
- Ajustar el reintento visual (espera acotada de 10–20 ms) para limitar `vrec`.
- Los subtítulos (`SetChatMessage`) todavía bloquean al main hasta ~200 ms.
- La pausa de 1,55 s en la activación a 1431,5 s, con un hueco de ingesta de 1,65 s mientras el
  main esperaba la sesión del servidor. Ya ocurría en 2K.2 (657 ms) y no tiene que ver con LVGL.
- Los `Send failed errno=12` al enviar la palabra de activación.

No se cumplió ninguna condición de parada atribuible a 2K.3. 2K.3 queda instalada y no se hizo
rollback.
