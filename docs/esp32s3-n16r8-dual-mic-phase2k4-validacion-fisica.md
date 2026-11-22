# Fase 2K.4 — instalación y validación física

Dispositivo: ESP32-S3 N16R8 de pruebas (USB `1a86:55d3`, serie `<USB_SERIAL>`, MAC
`<MAC_ESP32>`).

- **Variante:** `spuc-s3-n16r8-dualmic-st7789-2k4-lvgl-ui`, app `26db91f9…cd5` (2 624 640 B).
- **Estado actual:** 2K.4 sigue instalada y el puerto está libre. Hay una incidencia abierta
  (sección 5) y queda pendiente una decisión.
- **Evidencias:** en `tmp/phase2k4-physical/`, índice `sha256.json` (52 ficheros).
  - `installation/`;
  - `capture/` (UART `.raw` y `.log`, `events.jsonl`, `summary.json`, `analysis.json`);
  - `capture-d2k2.jsonl` (253 ventanas);
  - `observations.jsonl`;
  - `metrics.json` (generado por `compare.py`, 2K.4 frente a 2K.3);
  - `stream-windows.txt` y `mmr-events.txt`.
- **Hora local:** UTC+1. El arranque fue a las 18:22:02,9 hora local, que es t=0 del dispositivo.

## 1. Instalación

Se hizo una única escritura con `installation/install_once.py`, sin borrados ni reintentos.

| Comprobación | Resultado |
|---|---|
| Artefacto | Tamaño y SHA-256 correctos; las 18 entradas de `sha256.json` cuadran. Opciones `FETCH_CREDITS`, `DIAG_2K2`, `NONBLOCKING`, `UI_APPLY`=y y `TRANSITION_TIMEOUT_MS=10`. Frente a 2K.3, el sdkconfig solo difiere en `UI_APPLY`. Bootloader, particiones, `ota_data`, assets, `flash_args` y `dependencies.lock` son idénticos a 2K.3 |
| Identidad | Puerto localizado por su id USB (`/dev/ttyACM0`) y libre. VID:PID, serie, ESP32-S3 v0.2, MAC, flash de 16 MB y PSRAM de 8 MB correctos |
| Particiones | Tabla física idéntica a la archivada. `ota_0` en `0x20000`, tamaño `0x3f0000` |
| `otadata` | seq 1, CRC válido; arranca `ota_0` |
| App instalada antes | 2K.3 `f2ffe2be…`, confirmada con `verify-flash` y con una relectura independiente |
| Binarios de recuperación | 2K.3 y 2K.2-diag íntegros |
| Hashes antes | Arranque `0823a841…`; NVS, `otadata` y `phy_init` `c951de93…` (cambió desde 2K.3 por el uso normal); assets `118157d2…` |
| Después | `verify-flash` correcto. La relectura de 2 624 640 B da `26db91f9…`. Arranque, persistente y assets idénticos byte a byte |

## 2. Arranque y prueba A (Idle)

- **Duración y arranques:** la captura duró 1 303 s, con un solo arranque. El reset `POWERON` llegó
  0,2 s después de abrir el puerto con DTR/RTS a 0, como en fases anteriores, y no hubo más.
- **Versión:** compilada `Nov 20 2026 17:36:08`.
- **Red:** Wi-Fi `<SSID_HOME>` a los 7,2 s (RSSI −42) y MQTT a los 15,5 s; después Idle y la pista de
  la palabra de activación.
- **Calibración D2K2:** `op=3335 op_cpu=5740 event=6365 ns`. Llegaron 253 informes, cada 5 s.
- **Sin incidencias:** 0 `Ringbuffer empty`, 0 `FEED full`, 0 WDT/panic/assert. No hubo warnings
  de LVGL ni del temporizador nuevo. El único aviso es `Emoji not found: robot_2`, igual que en
  2K.3.
- **Idle (3 min):**
  - CPU: `taskLVGL` 1 ‰, ingesta 60 %, `afe` 19,5 %, `idle1` 79 %, igual que en 2K.3;
  - SRAM libre 137,8 KB, mínimo 33 468 B. La PSRAM libre no aparece en el log;
  - el high-water mark de la pila de `taskLVGL` no se puede leer con los diagnósticos que hay. No
    hubo ningún desbordamiento.
- **`AFE fetch` final:** feeds=19964, attempts = results = 39800, con timeouts, errores, rechazos e
  invalidaciones a 0. `stale` fue 50 (resultados de una generación anterior descartados tras un
  reset, lo normal).
- **Paso de activación a Idle en el arranque:** 273 ms en la tarea principal, sin que sea LVGL; en
  2K.3 fueron 276 ms. No es nuevo.

## 3. Cronología y observaciones

| Hora local | t (s) | Observación y log |
|---|---|---|
| 18:28–18:31 | 373–531 | **B**: 5 sesiones, todas cerradas con un `goodbye` real. «Voz clara, despedidas correctas» |
| 18:32 | 612–637 | **C1**: saludo correcto. El usuario habla y el servidor no responde (no hay STT). A los 633,4 s **falla la prueba UDP**: 3 PING sin PONG en 5 s, cierre con `send_goodbye:1` y alerta «Error: Tiempo de espera agotado». La emoción es `cancel`, que no está en la colección de emojis, y por eso se muestra el glifo **X**. El `goodbye` del servidor llega 4 s después |
| 18:34–18:38 | 732–944 | **C2**: chistes, una historia completa y más chistes. «Bastante bien, algún microcorte». Cierre con `goodbye` |
| 18:39–18:41 | 984–1133 | **D**: `play_music` a los 1010,9 s. La música suena unos 107 s sin chasquidos. El último datagrama de audio llega hacia los 1107 s, mientras las letras siguen llegando por MQTT. A los 1118,1 s falla la prueba UDP: alerta y **X** |
| 18:41 | 1174–1212 | Nueva activación correcta y cierre con `goodbye` |

En total hubo 9 cierres: 7 con `goodbye` del servidor y 2 por fallo de la prueba UDP.

## 4. Resultados

### 4.1 Recuperación visual: objetivo principal cumplido

| | 2K.3 (1 730 s) | 2K.4 (1 303 s) |
|---|---|---|
| Recuperaciones (`vrec`) | 26; máx. **24,3 s**; 19 > 0,5 s; 7 > 1,5 s | 41; máx. **0,216 s**; **0 > 0,5 s** |
| `vdef` / `tskip` | 86 / 187 | 45 / 286 |
| Espera de `HandleStateChangedEvent` (tras el arranque) | 9,9 ms | 10,8 ms |
| Espera máxima del tick | 1,9 ms | 1,5 ms |

En los 9 cierres, `state` ≤ 9,9 ms y la espera LVGL de la transición ≤ ~10 ms. La recuperación
visual de los cierres fue de 76–216 ms; en 2K.3 llegó a 8 s.

En la primera alerta, los visuales de Idle aplazados se dibujaron antes que la alerta y la X quedó
visible. Es el orden correcto y lo que se esperaba de `VisualOrderGuard`: en 2K.3, un Idle aplazado
habría podido borrar la alerta.

La persona no observó estados duplicados, emociones que volvieran a neutral ni mensajes que
desaparecieran. La X fue la alerta real.

### 4.2 Cierres

| Idle (s) | close | state | lvgl de la transición | rlat/clat | ing wait | prof. MMR | drop | vrec |
|---|---|---|---|---|---|---|---|---|
| 406,0 | 9 ms | 5,5 ms | 5,3 ms | 40/40 ms | – | 6 | 0 | 86 ms |
| 434,8 | 9 ms | 2,5 ms | 46 ms* | 76/76 ms | 9 ms | 6 | 0 | 106 ms |
| 467,0 | 14 ms | 7,9 ms | 7,7 ms | 569 ms** | – | 6 | 0 | 96 ms |
| 497,2 | 15 ms | 1,1 ms | 20 ms* | 22/0 ms | 2 ms | 7 | 0 | 76 ms |
| 530,6 | 9 ms | 8,5 ms | 8,3 ms | 64/64 ms | 5 ms | 7 | 0 | 106 ms |
| 633,4 (fallo UDP) | 30 ms | 9,9 ms | 9,6 ms | 202/202 ms | 193 ms | 12 | **7** | 216 ms |
| 944,2 | 9 ms | 5,5 ms | 5,3 ms | 66/65 ms | 22 ms | 6 | 0 | 86 ms |
| 1118,1 (fallo UDP) | 103 ms | 0,3 ms | 81 ms* | 56/56 ms | 6 ms | 6 | 0 | – |
| 1211,7 | 12 ms | 2,6 ms | 116 ms* | 72/72 ms | 12 ms | 5 | 0 | 96 ms |

\* Es el máximo de la ventana de 5 s y procede de otras escrituras (subtítulos o alerta), no de la
transición, que siempre es ≤ 10 ms.

\** Es la apertura de la sesión siguiente (471,1 s) dentro de la misma ventana: la espera del
`hello` del servidor, que ya existía.

### 4.3 Comparación global

Las cargas son distintas. 2K.4 tuvo más conversación (39 transiciones a Speaking frente a 28, y 90
ventanas con audio frente a 55), y la red estaba mucho mejor (pérdida UDP del 0,1 % frente al 5,9 %).

| | 2K.3 | 2K.4 |
|---|---|---|
| **Drops del MMR** | **0** | **38, en 4 episodios** (sección 5) |
| `Encode queue is full` | 2 | 3 |
| Ventanas con `opus encg` > 200 ms | 4 de 72 | 17 de 109 |
| Esperas LVGL del main > 150 ms (subtítulos y alertas) | 2 (193–196 ms) | 4 (212–262 ms) |
| CPU de `taskLVGL` en ventanas con audio, media / máx. (‰) | 307 / 739 | 338 / 789 |
| Pérdida UDP por secuencia | 153 (5,9 %) | 5 (0,1 %) |
| Huecos de escritura > 300 ms (ventanas) | 15 | 5 (3 explicados por huecos UDP, 2 por el fin del flujo antes de un cierre) |

### 4.4 Música y UDP (separado de 2K.4)

La música llegó durante unos 107 s, sin chasquidos ni pérdidas. El corte final fue un **corte del
flujo UDP aguas arriba**:
- el último datagrama de audio llegó hacia los 1107 s y desde entonces `udpg` está vacío;
- MQTT siguió funcionando, porque las letras llegaron hasta los 1114 s;
- la prueba UDP (PING cada 15 s, 3 envíos en 5 s) falló a los 1118 s y el firmware cerró la sesión
  y mostró la alerta, como está diseñado.

El primer fallo (633 s) es igual: tras el saludo no volvió a llegar nada por UDP (el servidor no
procesó la voz) y la prueba falló. 2K.4 no toca UDP ni la prueba UDP, y no hubo errores de envío.
La X es el glifo de reserva de la emoción `cancel` de la alerta: no es un fallo de la pantalla.

## 5. Incidencia: drops del MMR

| t (s) | Situación | rlat | Espera del main por LVGL | CPU LVGL | Drops |
|---|---|---|---|---|---|
| 386,4 | Listening → Speaking tras «>> Dímela ahora» | 288 ms | **250 ms**, en un lote programado (subtítulo) que empezó 38 ms después del reset | 58 % | 15 |
| 450,1 | Listening → Speaking (tool call) | 144 ms | 85 ms (lote) | 79 % | 1 |
| 633,3 | Cierre por fallo UDP más la alerta (sonido de vibración) | 202 ms | ≤ 10 ms | 7 % | 7 |
| 925,5 | Listening → Speaking tras «>> 8.» | 288 ms | **262 ms** (lote, subtítulo) | 54 % | 15 |

Lo que se ha comprobado:
- en las cuatro transiciones la espera fue ≤ 10 ms, como en 2K.3;
- los visuales se dibujaron al momento, y en las dos transiciones grandes no había nada aplazado;
- el gancho LVGL no dibujó en esos instantes.

Lo que ocurre es el **residuo previsto en el modelo host**:
1. la transición pide el reset de sesión antes de la pantalla (orden de 2K.3);
2. justo después, una escritura bloqueante de subtítulo, que está fuera de alcance, espera unos
   250 ms a que LVGL termine un render;
3. con el acoplamiento observado en 2K.2, `audio_afe` se para durante esa espera y la ingesta se
   desborda.

En el host, este mismo escenario («subs») daba 1 drop tanto en 2K.3 como en 2K.4. En el campo 2K.3
no lo mostró en 1 730 s y 2K.4 sí, en 2 de 39 transiciones.

El episodio de 633 s no encaja con ese mecanismo: el main no esperó y LVGL estaba casi parado.
Coincide con el cierre iniciado por el propio firmware y la reproducción del sonido de la alerta.

## 6. Conclusiones

**Demostradas**
- La instalación es íntegra: una sola escritura y las regiones protegidas idénticas.
- 2K.4 elimina las recuperaciones visuales tardías: máximo de 0,216 s y ninguna por encima de
  0,5 s, frente a 24,3 s y 7 por encima de 1,5 s en 2K.3.
- Las transiciones y el tick siguen sin esperar a LVGL: ≤ 10,8 ms y ≤ 1,5 ms.
- El orden es correcto en el caso alerta frente a Idle aplazado.
- No hubo reinicios, desbordamientos, warnings de LVGL ni errores del AFE. WakeNet, el micrófono y
  la reproducción funcionaron en todas las sesiones.
- Las dos X y los dos cortes («no me escucha», «se para la música») vienen de que el flujo UDP se
  interrumpió aguas arriba y la prueba UDP lo detectó. No son de 2K.4.

**Probables**
- Los dos episodios de 15 drops proceden de escrituras bloqueantes de subtítulos de ~250 ms justo
  después del reset de sesión, combinadas con el acoplamiento LVGL–`audio_afe`. Este mecanismo
  existía ya en 2K.3 y estaba previsto en el host.
- No se puede descartar que 2K.4 lo haga más probable: al dibujar los estados enseguida hay más
  trabajo de render justo en las transiciones. La CPU de LVGL es algo mayor (media 338 ‰ frente a
  307 ‰) y las esperas máximas algo más largas (262 ms frente a 196 ms), aunque la carga de
  conversación tampoco es la misma.

**Pendientes**
- La causa del drop de 7 en el cierre por fallo UDP (633 s).
- El aumento de ventanas con `encg` > 200 ms (17 de 109 frente a 4 de 72).
- La pila de `taskLVGL`, que no se puede medir sin instrumentación nueva.
- Una corrección posible: hacer también no bloqueantes las escrituras de subtítulos, emociones y
  mensajes del main, por la misma vía de la tarea LVGL y sin cola de mensajes antiguos. También se
  podría tratar de evitar que el reset de sesión coincida con una escritura bloqueante. Ambas
  requieren otra autorización.

Hay drops del MMR reiterados (4 episodios, 38 bloques) que no había en 2K.3. Esa condición está
entre las de parada, aunque su relación con el temporizador nuevo no está demostrada. Por eso queda
una incidencia abierta. 2K.4 sigue instalada, como pide la autorización, sin rollback; la decisión
de mantenerla, volver a 2K.3 o seguir con una corrección es del usuario.
