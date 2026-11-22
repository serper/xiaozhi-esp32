# Fase 2K.5 — instalación y validación física

- **Dispositivo:** ESP32-S3 N16R8 de pruebas (USB `1a86:55d3`, serie `<USB_SERIAL>`, MAC
  `<MAC_ESP32>`).
- **Variante:** `spuc-s3-n16r8-dualmic-st7789-2k5-lvgl-content`, app
  `4558d97c2e3a3bea5808804c514b896ad0b436d3a2c1b5bb3b7412dabf9764de` (2 626 992 B).
- **Estado actual:** 2K.5 queda instalada y el puerto está libre. Hay una incidencia abierta
  (sección 5).
- **Evidencias:** `tmp/phase2k5-physical/`, índice `sha256.json` (52 ficheros):
  - `installation/`;
  - `capture/` (UART `.raw` y `.log` íntegros, `events.jsonl`, `summary.json`, `analysis.json`);
  - `capture-d2k2.jsonl` (524 ventanas);
  - `observations.jsonl`;
  - `metrics.json` (de `compare.py`, 2K.5 frente a 2K.4);
  - `stream-windows.txt` y `mmr-events.txt`.
- **Hora local:** UTC+1. El arranque fue a las 23:18:33,7 hora local, que es t=0 del dispositivo.

## 1. Instalación

Una única escritura con `installation/install_once.py`, sin reintentos ni borrados.

| Comprobación | Resultado |
|---|---|
| Artefacto | 2 626 992 B y SHA-256 correctos; las 19 entradas de `sha256.json` cuadran. Opciones `FETCH_CREDITS`, `DIAG_2K2`, `NONBLOCKING`, `UI_APPLY`, `UI_CONTENT`=y y `TRANSITION_TIMEOUT_MS=10`. Frente a 2K.4, el sdkconfig solo difiere en `UI_CONTENT`. Bootloader, particiones, `ota_data`, assets, `flash_args` y dependencias son idénticos a 2K.4. La candidata sustituida `b4aaaa43…` está excluida explícitamente y **nunca se escribió** |
| Identidad | Puerto localizado por su id USB (`/dev/ttyACM0`) y libre. VID:PID, serie, ESP32-S3 v0.2, MAC, flash de 16 MB y PSRAM de 8 MB correctos |
| Particiones | Tabla física idéntica. `ota_0` en `0x20000`, tamaño `0x3f0000`. `otadata`: seq 1, CRC válido, arranca `ota_0` |
| App instalada antes | 2K.4 `26db91f9…`, confirmada con `verify-flash` y con una relectura independiente |
| Binarios de recuperación | 2K.4 y 2K.3 íntegros |
| Hashes antes | Arranque `0823a841…`; NVS, `otadata` y `phy_init` `a5b0c300…` (cambió desde 2K.4 por el uso normal); assets `118157d2…` |
| Después | `verify-flash` correcto. La relectura de 2 626 992 B da `4558d97c…`. Arranque, persistente y assets idénticos byte a byte |

## 2. Arranque y prueba A (Idle)

- **Captura:** 2 696 s con un solo arranque. El reset `POWERON` llegó 0,2 s después de abrir el
  puerto con DTR/RTS a 0, como siempre. No hubo ningún reinicio espontáneo.
- **Versión:** compilada `Nov 20 2026 21:22:13`. Calibración D2K2
  `op=3230 op_cpu=5730 event=6350 ns`.
- **Red:** Wi-Fi `<SSID_HOME>` a los 7,2 s y MQTT a los 13,5 s; después Idle y la pista de la palabra
  de activación. WakeNet funcionó en las 9 activaciones.
- **Contadores:** `vdef`, `tskip`, `vrec`, `vcoal`, `vstale` y `lvrefr` presentes. El primer
  refresco completo de pantalla tardó 935 ms.
- **Sin incidencias:**
  - 0 `Ringbuffer empty`, 0 `FEED full`, 0 warnings propios del AFE, 0 panic/WDT/assert, ningún
    aviso de pila ni warning de LVGL;
  - `AFE fetch` final: timeouts, errores, rechazos e invalidaciones a 0.
- **Warnings registrados:**
  - `Emoji not found: robot_2`, igual que en fases anteriores;
  - `Backlight: Brightness value (0)`: la NVS guarda brillo 0. En 2K.4 era 20; cambió durante el
    uso entre sesiones (2K.5 no toca ese código y la instalación no modificó la NVS). El firmware
    lo corrigió a 10.
- **Idle (3 min):**
  - CPU: `taskLVGL` 1 ‰, `afe_ingress` 60 %, `audio_afe` 19 %, `opus_codec` 0, `idle0` 36 %,
    `idle1` 79 %;
  - SRAM libre 137,3 KB, mínimo 33 468 B;
  - la PSRAM libre no aparece en el log;
  - **el high-water mark de la pila de `taskLVGL` no se puede medir** con los diagnósticos
    existentes. No se afirma ningún margen medido; no hubo ningún desbordamiento ni síntoma.

## 3. Cronología y observaciones

| Hora local | t (s) | Observación / log |
|---|---|---|
| 23:43–23:47 | 1507–1755 | **B**: cinco sesiones y cinco cierres con `goodbye` real. En dos sesiones el servidor respondió «Hasta luegoEND» (1592 s) y «Que tengas buena nocheEND» (1747 s) **sin** `goodbye`; la segunda despedida cerró bien. Esto coincide con lo que observó el usuario |
| 23:49–23:52 | 1852–2023 | **C1**: conversación con chistes y un cuento largo. Cierre con `goodbye` a 2023,5 s (**episodio de la sección 5**) |
| 23:52–23:57 | 2032–2322 | **C2**: conversación. Cierre con `goodbye` |
| 23:57–00:00 | 2333–2511 | **E**: dos `play_music` («逐梦») con música recibida. Cortes percibidos hacia las 23:59. Cierre con `goodbye` |

En total hubo **8 cierres con `goodbye`**, 45 transiciones a Speaking y ninguna alerta: no
apareció ninguna de forma natural, así que la prueba D no se pudo ejercitar en campo.

## 4. Resultados

### 4.1 Prueba C: Speaking + subtítulos — objetivo cumplido

| | 2K.4 (1 298 s) | 2K.5 (2 695 s) |
|---|---|---|
| Transiciones a Speaking | 39 | 45 |
| **Drops MMR en Speaking + subtítulo** | **31** (15 + 1 + 15) | **0** |
| Esperas LVGL del main > 50 ms | 31 ventanas (hasta 262 ms) | **0** (máx. ≤ 10,8 ms) |
| Lotes `Schedule` > 50 ms (sin contar la apertura de sesión) | 8 (hasta 250 ms) | **0** |
| `Encode queue is full` | 3 | **0** |
| Ventanas con `opus encg` > 200 ms | 17 de 109 | 4 de 155 |
| Espera máxima del tick | 1,5 ms | 8,3 ms (intento puro; se saltó 512 veces) |

### 4.2 Recuperación visual y modelo

- **`vrec`:** 123 lotes dibujados; p50 99 ms, máx. 320 ms, ninguno > 0,5 s. En 2K.4 fueron 41,
  máx. 216 ms.
- **`vcoal` = 2**: contenido superado antes de un frame, coherente.
- **`vstale` = 0**: no llegó contenido de sesiones terminadas.
- **`lvrefr`** (duración de un refresco LVGL): p50 167 ms, p90 315 ms, máx. 330 ms. Hay 61
  ventanas con algún refresco > 200 ms, todas con subtítulos largos que se desplazan
  (`LV_LABEL_LONG_SCROLL_CIRCULAR`) o con la pantalla inicial.
- **Observación visual:** el usuario no notó problemas de pantalla. No hay incidencias de orden en
  el log.

### 4.3 Cierres

| Idle (s) | close | state | lvgl | rlat/clat | ing wait | prof. | drop | vrec |
|---|---|---|---|---|---|---|---|---|
| 1528,0 | 11 ms | 3,4 ms | 3,1 ms | 111/111 ms | 61 ms | 7 | 0 | 94 ms |
| 1561,7 | 14 ms | 8,2 ms | 7,9 ms | 3/3 ms | – | 5 | 0 | 97 ms |
| 1636,1 | 13 ms | 5,4 ms | 4,3 ms | 83/1 ms | 63 ms | 7 | 0 | 105 ms |
| 1692,5 | 15 ms | 7,6 ms | 7,3 ms | 68/68 ms | – | 6 | 0 | 114 ms |
| 1755,3 | 10 ms | 4,9 ms | 4,6 ms | 82/50 ms | 70 ms | 7 | 0 | 106 ms |
| **2023,5** | 9 ms | 5,6 ms | 5,3 ms | **344/344 ms** | **278 ms** | 12 | **18** | 320 ms |
| 2321,9 | 9 ms | 8,9 ms | 8,6 ms | 72/72 ms | 17 ms | 6 | 0 | 94 ms |
| 2510,7 | 13 ms | 10,2 ms | 9,9 ms | 1/1 ms | – | 6 | 0 | 111 ms |

### 4.4 CPU

Media en ventanas con audio, en ‰:

| | `taskLVGL` | `afe_ingress` | `audio_afe` | `opus_codec` | `idle0` | `idle1` |
|---|---|---|---|---|---|---|
| 2K.4 | 338 | 734 | 31 | 204 | 165 | 388 |
| 2K.5 | 453 | 770 | 24 | 238 | 125 | 248 |

Por actividad:
- **conversación:** `taskLVGL` 548 ‰ en 2K.5 frente a 523 ‰ en 2K.4; es comparable;
- **música:** 316 ‰ en 2K.5 frente a 36 ‰ en 2K.4. La subida empieza a los 2442,5 s con una letra
  más ancha que la etiqueta, que se desplaza en continuo (unos 6 refrescos/s de 165 ms) hasta el
  final. Depende del contenido (letras largas) y no del mecanismo de 2K.5: en 2K.4 la canción
  tenía líneas cortas.

**No hay un aumento sostenido de CPU de LVGL atribuible a 2K.5.**

### 4.5 Música y UDP (separado de 2K.5)

- **Recepción:** 9 026 paquetes; faltan 18 por secuencia (0,2 %).
- **Huecos de reproducción > 300 ms:** 5, y **5 de 5 coinciden con huecos UDP** de 0,44–0,86 s, 4
  con pérdidas. Son 1573, 2209, 2346, 2448 y 2493 s.
- **Cortes de música (23:59):** corresponden a los huecos UDP de 2447 s (660 ms, 6 paquetes) y
  2489–2493 s (666 y 860 ms, 4 paquetes).
- **Decodificador:** decode, `dfull`, `dstale` y escritura I2S normales.

2K.5 no modifica UDP ni el servidor; los cortes vienen de la recepción.

## 5. Incidencia: 18 drops MMR en el cierre de 2023,5 s

Secuencia (reloj D2K2, µs → s):

| t (s) | Evento |
|---|---|
| 2018,9 | Empieza un refresco LVGL de 315 ms (subtítulo largo del cuento) |
| 2020,1 | «>> Adiós». Reset por Listening → Speaking: rlat 126 ms, ingesta en espera 85 ms, **0 drops** |
| 2023,275 | `goodbye` → Idle. Reset y controles pedidos; la espera de la tarea principal en la transición es de **5,6 ms** |
| 2023,281–2023,307 | `rbusy` = 6: `audio_afe` intenta aplicar el reset 6 veces en 26 ms (la ingesta está dentro de un feed) |
| **2023,307** | **Empieza un refresco LVGL de 312 ms**: dibuja los visuales de Idle (borrado del chat, emoción y estado) |
| 2023,343 | La ingesta termina su feed y espera el reset; el lock de entrada queda libre |
| 2023,307–2023,619 | **`audio_afe` no vuelve a intentarlo** (ningún `rbusy` más), aunque con trabajo pendiente reintenta cada 10 ms. La MMR se llena: profundidad 12 y 18 drops |
| **2023,619** | Reset y controles aplicados (27 y 14 µs): **en el mismo milisegundo en que termina el refresco** (2023,307 + 0,312) |

**Lo demostrado:**
- La tarea principal no esperó a LVGL: 5,6 ms, frente a 250 ms en 2K.4. Por tanto **el mecanismo
  «main espera el mutex LVGL → `audio_afe` parada» no explica este episodio.**
- **`audio_afe` deja de ejecutarse exactamente durante un refresco LVGL largo** y vuelve en el mismo
  milisegundo en que termina.

**Reinterpretación de los episodios anteriores** (correlación, no causa demostrada). El mismo patrón
temporal estaba en ellos:
- **2K.4, 386 s:** reset servido a 386,696 s, que es justo el final del render de 250 ms que la
  tarea principal esperaba;
- **2K.4, 633 s:** reset aplicado a 633,513 s y visuales dibujados por la tarea LVGL a 633,527 s,
  sin espera del main;
- **2K.2-diag, 1298,5 s:** `audio_afe` volvió en el mismo milisegundo en que se liberó el lock
  LVGL.

Lo común es probablemente el render LVGL largo, no la espera de la tarea principal. Las fases
2K.3–2K.5 eliminaron las esperas del main y, con ellas, el caso «Speaking + subtítulo» (donde el
main bloqueado retrasaba también la petición). El acoplamiento directo render LVGL → `audio_afe`
sigue ahí.

**Hipótesis no discriminadas:**
1. **PSRAM:** las pilas de `audio_afe` y `afe_ingress` están en PSRAM (`heap_caps_malloc(…, SPIRAM)`
   en `afe_audio_engine.cc`), igual que el pool LVGL de 2,5 MB y los buffers de dibujo. Puede haber
   contención o bloqueo de caché/PSRAM durante el render y el flush SPI con bounce buffer.
2. Algún recurso compartido en la ruta de flush (SPI/DMA, lock del heap, esp_timer).
3. Planificación: `audio_afe` (prioridad 3, sin afinidad) no obtiene núcleo. Es poco probable con
   `idle0`/`idle1` disponibles, pero no está medido dentro del intervalo.

Para discriminarlas hace falta un perfil de scheduling o de núcleos en un build de diagnóstico
(`CONFIG_SPUC_SCHED_DIAGNOSTICS` ya existe), o probar con la pila de `audio_afe` en RAM interna.
**Las dos opciones requieren autorización.**

**Frecuencia:**
- 2K.5: 1 episodio en 2 695 s (8 cierres y 45 transiciones);
- 2K.4: 4 episodios en 1 298 s.

En 2K.5 hubo además otros tres resets con la ingesta esperando 85–96 ms durante refrescos largos,
sin drops (1903, 2020 y 2505 s).

## 6. Comparación global (cargas distintas: 2K.5 duró el doble y tuvo más conversación y música)

| | 2K.4 | 2K.5 |
|---|---|---|
| Drops MMR totales | 38 en 4 episodios | **18 en 1 episodio** |
| Drops en Speaking + subtítulo | 31 | **0** |
| Drops en cierres | 7 (1 de 9 cierres) | 18 (1 de 8 cierres) |
| Esperas LVGL del main > 50 ms | 31 | 0 |
| `vrec` máx. | 0,216 s | 0,320 s (incluye el refresco de 312 ms) |
| Pérdida UDP | 0,1 % | 0,2 % |

## 7. Conclusiones

**Demostradas**
- La instalación es íntegra: una sola escritura y las regiones protegidas idénticas.
- 2K.5 elimina las esperas de la tarea principal por LVGL en subtítulos, emociones y transiciones
  (≤ 10,8 ms).
- **0 drops MMR en 45 transiciones Speaking + subtítulo**, que era el objetivo principal.
- No hubo reinicios, desbordamientos, warnings de LVGL ni errores del AFE. WakeNet, el micrófono y
  la reproducción funcionaron siempre.
- La recuperación visual es ≤ 0,32 s y el modelo es coherente (`vcoal` 2, `vstale` 0).
- Los cortes de música y de voz coinciden con huecos y pérdidas UDP.
- En el cierre de 2023,5 s, `audio_afe` se detuvo exactamente durante un refresco LVGL de 312 ms
  sin que el main esperara.

**Probables**
- El acoplamiento que causa los drops es **render LVGL largo → `audio_afe`**, no la espera del main.
  Lo explica también en los episodios de 2K.2 y 2K.4.
- El aumento de CPU de LVGL en la música se debe a las letras que se desplazan, no a 2K.5.

**Pendientes**
- El mecanismo del bloqueo de `audio_afe` durante el refresco (PSRAM, caché, SPI, planificación).
- El high-water mark de la pila de `taskLVGL` y la PSRAM libre.
- Alertas reales en campo (no ocurrió ninguna): la semántica solo está validada en host.
- Las respuestas «…END» sin `goodbye` son del servidor.

**Condiciones de parada:** no hubo panic, WDT, desbordamiento, fallos de LVGL, alertas perdidas,
contenido obsoleto, pérdida funcional ni errores del AFE. Hubo **un** episodio de drops MMR (no
reiterado en esta captura) y ningún aumento de CPU atribuible. 2K.5 queda instalada, como indica
la autorización. La incidencia queda abierta y requiere una decisión para la siguiente fase.
