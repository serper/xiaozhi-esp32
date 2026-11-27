# SPuC Voice — Diagnóstico observacional de barge-in

**Estado.** Candidata de diagnóstico validada solo offline. No está instalada.

**Rama y base.**
- Rama `dev/spuc-bargein-diag`, creada desde `2e1e5dc`; el firmware equivale a `ecc8dcb`, la imagen
  instalada `6ffc3e0c…`.
- Commit de código: `1b84321`.

**Objetivo.** Clasificar con datos cada `tts stop`: final normal, barge-in del servidor con
indicios de eco, interrupción del usuario o indeterminado. No cambia el audio.

## 1. Arquitectura

`CONFIG_SPUC_BARGEIN_DIAG` está desactivada por defecto. Solo la variante
`spuc-s3-n16r8-dualmic-st7789-expressions-2-p4-bi` la activa (`expressions-2-p4` + el flag).

| Productor | Contexto | Qué registra | Coste |
|---|---|---|---|
| `DualMicI2sAudioCodec::BargeinBlock` | `audio_input` (núcleo 0, prio 8), cada bloque de 10 ms ya alineado (el mismo que recibe la AFE) | Suma de cuadrados de mic1, mic2 y la referencia; cada 10 bloques, un registro de 100 ms con hueco de captura y muestras de referencia rellenadas con ceros. Si se ha pedido, copia mic1/referencia para la correlación. | 480 multiplicaciones-suma por bloque, sin locks |
| `bargein::OnUplink` | `opus_codec` (núcleo 1), cada trama de 60 ms enviada | Media cuadrática del PCM que se codifica y envía | 960 multiplicaciones-suma cada 60 ms |
| `bargein::RecordEvent` | transporte, `main`, `audio_afe`, `afe_ingress` | `tts start/stop/sentence_start` (solo longitud), `stt` (solo longitud), `abort`, estado, volumen (también al entrar en Speaking), transiciones de VAD de la AFE, apertura y recuperación de episodios P4 | Unas pocas operaciones atómicas |
| `tts stop` | transporte | ms desde el último paquete de audio TTS, profundidad de las colas de decodificación y reproducción, cola drenada; usa try-lock y nunca espera | — |

**Estructuras.**
- Anillos seqlock de palabras atómicas de 32 bits:
  - 160 registros de 100 ms (16 s);
  - 320 tramas enviadas (unos 19 s);
  - 256 eventos (multiproductor).
- El lector nunca bloquea al escritor. Distingue «perdido» (sobrescrito o roto) de «pendiente».
  La ausencia de datos se marca `na` y nunca se presenta como silencio.
- 28 336 B en PSRAM, reservados una vez al arrancar el reportero D2K2.

**Consumidor:** el reportero D2K2 (prioridad 0). Nada pasa por `Tmr Svc` ni por interrupciones. Cada
5 s escribe:
- **`D2K2: bi`** (resumen):
  - registros nuevos y perdidos;
  - dB10 de mic1, referencia y audio enviado en la ventana;
  - coste máximo y medio de los ganchos;
  - correlación (`xc lag= pk= 2nd= rf= mic= fl= us= rs=`);
  - contadores `nr` (antes de reservar memoria) y `rx` (paquetes de audio TTS).
- **`D2K2: bi-ev`**, un evento por línea: `t=<µs esp_timer> k=<tipo> a=<aux16> b=<aux32>`.
- **`D2K2: bi-snap`**, para cada `tts stop` y `stt`: los 3 s anteriores en tramos de 100 ms (dBFS
  enteros) de m1, m2, rf y up, más una línea de flags (`.` correcto, `g` hueco de captura, `m`
  referencia con ceros, `-` sin dato).
- **`D2K2: bi-cost`**: duración del informe.

**Correlación.**
- Correlación cruzada normalizada de la referencia frente a mic1 sobre 1024 muestras. Lags de
  `CONFIG_SPUC_BARGEIN_DIAG_MIN_LAG` a `_MAX_LAG` (por defecto −32…160 muestras = −2…10 ms); un lag
  positivo significa que el micrófono va retrasado respecto a la referencia que recibe el AEC.
- La estimación se rechaza si hay señal insuficiente (referencia < −45 dBFS, micrófono < −65 dBFS o
  pico < 0,3), si es ambigua (segundo pico, a más de 8 muestras, ≥ 0,8 × el primero) o si el pico
  cae en un extremo del rango (`edge`). Con `edge` se amplía el rango por Kconfig, hasta −256…768.
- Una estimación por informe, sobre la copia pedida en el informe anterior.

## 2. Pruebas de host

`scripts/tests/test_bargein_diag.py` (modelo C++ con UBSan e hilos, más contratos):
- RMS y dB de señales conocidas, silencio, saturación a −32768 y acumuladores de 64 bits.
- Agregación con huecos y referencia con ceros.
- Anillos con vuelta del índice, pérdida y pendientes; 4 productores concurrentes sin registros
  rotos.
- Correlación:
  - lags −20, −1, 0, 1, 17, 48, 120 y 159;
  - polaridad invertida;
  - extremo, y ampliación del rango;
  - señales no correlacionadas;
  - referencia en silencio;
  - tono periódico y dos trayectos (ambiguos);
  - argumentos inválidos.
- Instantánea con reinicio por discontinuidad.
- Historia de 3 s con huecos y datos más antiguos que el anillo.
- Contexto de `tts stop`.
- Contratos:
  - desactivada por defecto y solo en la variante `-bi`;
  - todo gancho detrás del flag;
  - productores sin log, sin espera y sin `lock_guard`;
  - la correlación solo en D2K2;
  - nada en `LogDiagnostics`;
  - sin texto ni PCM.

`test_afe_recovery.py` ejecuta EPWT60 con los ganchos compilados: los resultados son idénticos y hay
un evento P4 por episodio.

Suite completa: 458 tests, OK (5 skipped).

## 3. Comparación de binarios (mismo entorno, IDF v6.0.3)

- **Flag desactivado frente a `ecc8dcb` (`p4c`):** de 10 786 funciones, 4 solo difieren en
  constantes de número de línea (`assert`/`ESP_ERROR_CHECK`).
- **Variante frente a flag desactivado, por objetos:**
  - 25 objetos difieren; los que no son de `main` son descriptores con la fecha de compilación;
  - en `main`, solo difieren estas funciones:
    - `Application`: `AbortSpeaking`, el handler JSON, el listener de estado y la nueva
      `BargeinTtsEvent`;
    - `AudioService`: `OpusCodecTask`, `PushPacketToDecodeQueue` y la nueva
      `BargeinPlaybackContext`;
    - `AfeAudioEngine`: `HandleVoiceResult` e `IngressTask`;
    - `DualMicI2sAudioCodec`: `StageBlock`, `SetOutputVolume`, constructor/destructor (miembros
      nuevos) y la nueva `BargeinBlock`;
    - `diag2k2`: `Report`, `StartReporter` y el nuevo `bi::*`;
  - el resto de objetos de `main` tienen 0 funciones con diferencias
    (`tmp/build/objdiff-off-vs-bi.txt`);
  - las demás diferencias en el ELF enlazado son cambios de posición.

## 4. Recursos

| Recurso | Cambio |
|---|---|
| Flash | +8608 B (`.flash.text` +8072, `.flash.rodata` +528) |
| IRAM / DRAM data | 0 |
| DRAM bss | +128 B |
| PSRAM | 28 336 B (reserva única) |
| Pilas | `StageBlock` sin cambios (48 B), y `BargeinBlock` añade 112 B en `audio_input` (4692 B libres medidos). `OpusCodecTask`, `HandleVoiceResult` e `IngressTask` sin cambios. En D2K2, hasta unos 900 B más en el peor camino (`bi::Report` 192 + `Snapshot` 512 + `PutBins` 32 + `vsnprintf`), con 2392 B libres medidos. `Tmr Svc` sin cambios. |
| CPU estimada | `audio_input` <1 % de un núcleo; `opus_codec` ~0,1 %; D2K2 ~200 000 multiplicaciones-suma cada 5 s en prioridad 0 |

El coste real se mide en el propio log: `hook_us blk/upl`, `xc us`, `bi-cost report_us` y el margen
de pila de D2K2 en `D2K2: p4`.

## 5. Interferencias posibles con el audio

- **`audio_input`:** el gancho añade un bucle corto por bloque; el periodo de captura sigue
  vigilado por `RX diag consumer`.
- **Escritura en PSRAM:** unos 100 B cada 100 ms más 2048 muestras por informe; no es medible frente
  a la cola MMR.
- **`tts stop`:** try-lock del mutex de colas desde el transporte, sin esperas; si está ocupado
  queda marcado como `busy`.
- **Log:** a 115 200 baudios, unos 1,5 KB por cada 5 s en conversación, en prioridad 0. Como máximo
  48 eventos por informe; el resto queda en el anillo.
- **VAD:** en la variante, `HandleVoiceResult` registra cada transición; con voz frecuente pueden
  ser varias por segundo.

## 6. Protocolo físico propuesto (no autorizado)

- **Instalación:** una única escritura de la candidata, un único arranque y una captura de 30 min
  por sesión.
- **Volumen:** fijado explícitamente al inicio de cada bloque con el comando de voz de volumen
  (queda en el log como evento `k=7`).
- **Bloques, en orden ABBA:**
  - **A, volumen 40, en silencio:** 5–6 peticiones fijas de respuesta larga (> 30 s) poco variable,
    hasta acumular ≥ 20 min de Speaking.
  - **B, volumen 20, en silencio:** las mismas peticiones.
  - **C, volumen 40, con interrupciones de control:** 10 interrupciones por bloque con una frase
    neutra fija, en el segundo 10 de respuestas largas.
- **Clasificación por `tts stop`:**
  - **Normal:** último audio TTS a 300 ms o más, cola drenada y sin `stt` en 3 s.
  - **Barge-in potencial:** audio todavía llegando o cola no vacía, y `stt` en menos de 3 s.
  - **Eco probable:** subida de `up` en los 1,5 s previos correlacionada (≥ 0,6) con `rf`.
  - **Usuario probable:** subida de `up` sin correlación con `rf` y con VAD activo.
- **Métricas:**
  - barge-in potenciales por cada 10 min de Speaking, en A frente a B;
  - en C, proporción detectada y latencia desde el inicio del VAD local hasta el stop;
  - desfase medido referencia–micrófono y su estabilidad;
  - acoplamiento acústico (m1 − rf) y supresión (up − m1);
  - P4 (0 tormentas, `rst` ok = pedidos), pilas, CPU y coste de los ganchos.
- **Criterios:**
  - B reduce significativamente los barge-in potenciales de A (test de razón de Poisson);
  - C detecta ≥ 90 % de las interrupciones auténticas;
  - sin regresiones de P4 ni de pila.
- **Parada:** pánico, WDT o canario; pila de `Tmr Svc` < 128 B; o regresión audible.

## 7. Candidata de diagnóstico

Imagen compilada desde `1b84321` con las opciones de release y las mismas líneas que
`expressions-2-p4` más el flag. Mismo `BOARD_NAME` que la imagen instalada.

| Artefacto | SHA-256 |
|---|---|
| `xiaozhi.bin` (2 656 224 B) | `ea3fc87c182172d1a7df46ba6a99854907403911f1828f2bb42984d92e5b1347` |
| `xiaozhi.elf` | `aeb083f28cd779899c07a2169ed59d9a4b1206bb84e657f14f3980832b8b32fe` |
| `xiaozhi.map` | `f02fbfd8734897291604ed469bd1885c5990ffe99c65254d5f06bf4c3329a396` |
| `sdkconfig` | `33f0ff5ac74897f5a28db35786406a9c3936cf0addaebab140b47177027644cd` |

Manifiesto: `tmp/build/candidate-1b84321-SHA256SUMS` (`fc35ba9c…`, fuera de Git). Sus objetos son
idénticos a los revisados, salvo los descriptores con la fecha de compilación.
