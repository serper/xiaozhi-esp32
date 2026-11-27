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

## 8. Revisión 2 (offline, no instalada)

Motivo: en la fase D (`ea3fc87c`) hubo 0 estimaciones válidas de 185. La auditoría
encontró que la convención temporal y de signos es correcta, pero que el estimador rechazaba
como ambiguas la mayoría de las estimaciones aunque el máximo estuviera en el lag correcto.
Además, el muestreo caía casi siempre fuera de Speaking. Código en `112524d`, solo dentro de
`CONFIG_SPUC_BARGEIN_DIAG` (desactivado por defecto). No cambian el PCM del AFE ni el de
subida, AEC/VAD/WakeNet, EPWT60, el volumen ni el rango (−32..160).

### 8.1 Cambios

| Área | Revisión 1 | Revisión 2 |
|---|---|---|
| Estimador | sin filtrado, guarda de 8 muestras | preénfasis 0,95 sobre copias del reporter (`Buffers::work`), guarda de 48 (Kconfig `SPUC_BARGEIN_DIAG_GUARD`, `SPUC_BARGEIN_DIAG_PREEMPHASIS`) |
| Referencia insuficiente | barrido completo de lags y marca de borde espuria | se comprueba la energía bruta primero y se salta el barrido (`kSkipped`); sin borde si no hay correlación |
| Instantánea | pedida en cada informe, en cualquier estado | pedida solo en Speaking, armada con un bloque de referencia ≥ −40 dBFS y cancelada fuera de Speaking; nunca hay más de una |
| Informe con retraso | calcula siempre | si `late` > 2,5 s descarta la instantánea (`xc=late`), no la encola |
| VAD | una línea por transición (65 % de los eventos) | agregado por ventana (`vad=subidas/ms_activo/estado`); detalle por bin de 100 ms en `bi-snap ch=vad` alrededor de cada stop o stt |
| Ventana | implícita | `win=` y `late=` en ms en la línea `bi` |
| Micrófonos | energía total de m1 | `bi-mic`: m1 y m2 con RMS total, media (DC, en décimas de LSB), RMS sin DC y RMS sin DC del bloque de 100 ms más silencioso |
| D2K2 | sin fijar a núcleo | igual por defecto; opción de evaluación `SPUC_BARGEIN_DIAG_REPORTER_CORE1` (n). `bi-xc` imprime el núcleo al principio y al final de cada estimación |

Nuevas líneas: `bi-mic`, `bi-xc` (estimación y contadores `n/gated/late/req/cancel/rs`) y
`bi-snap ch=vad`. La línea `bi` deja de llevar la estimación.

### 8.2 Validación offline

Herramienta `scripts/tests/fixtures/bargein_delay_eval.cc`: usa la cabecera real con voz
sintética (pulsos glóticos, formantes, ruido sordo y pausas), altavoz con paso alto y
saturación, eco directo, reflexión discreta o cola difusa, y ruido de baja frecuencia. Se
probaron 6 escenas × 6 desfases conocidos × 400 instantáneas, y cada configuración ve las
mismas instantáneas. El test `test_delay_evaluation_revision2` ejecuta el modo rápido.

Media sobre 30 celdas con desfase dentro del rango (0, 8, 40, 100 y 150 muestras):

| Configuración | válida y correcta | válida pero errónea | máximo en el lag correcto | concentración de las válidas (±4) |
|---|---|---|---|---|
| r1 (guarda 8) | 17,0 % | 0,4 % | 67 % | 97 % |
| solo guarda 48 | 20,6 % | 2,4 % | 67 % | 91 % |
| solo preénfasis | 58,2 % | 0,2 % | 95 % | 99 % |
| r2 (ambas) | 59,6 % | 0,4 % | 95 % | 99 % |

- La mejora la aporta el preénfasis. La guarda de 48 sola apenas mejora y multiplica por 6
  las válidas erróneas; combinada con el preénfasis añade +1,4 puntos sin más errores.
- El peor caso es la cola difusa a −3 dB con saturación: r2 da 34–50 % válidas y correctas,
  frente a 5–17 % en r1. Con SNR −5 dB, 42–51 % frente a 1–13 %.
- **Límite estructural:** con un desfase real fuera del rango (300 muestras), r2 marca como
  válidas entre el 8 y el 46 % (media 27 %) en lags erróneos, que son alias del periodo de la
  voz. Esas estimaciones están dispersas (concentración ~21 %), mientras que dentro del rango
  se agrupan (~99 %).
  - Regla de análisis: un desfase solo se acepta si las estimaciones válidas se concentran
    (≥ 80 % en ±4 muestras con al menos 10 válidas). Una dispersión alta indica desfase fuera
    del rango o señal insuficiente.
- La voz estrictamente periódica conserva un segundo pico a un periodo de distancia con
  cualquier configuración (test `TestRevisionOnVoicedSignal`).

Coste en el host por estimación: r1 28,7 µs, r2 33,6 µs (+17 %); la ruta con referencia
insuficiente cuesta 0,3 µs (~1 %). En el dispositivo, r1 midió unos 11 ms como mínimo; para r2
se esperan unos 12–13 ms (inferencia por la proporción del host). Además, fuera de Speaking
no se pide instantánea, que en la fase D eran 169 de 185.

### 8.3 Binarios y recursos (IDF v6.0.3, mismo entorno)

- **Flag desactivado:** idéntico al flag desactivado de r1 (0 funciones distintas). Frente a
  `ecc8dcb` (instalado) difieren las mismas 4 funciones de siempre, solo por constantes de
  número de línea.
- **De r1 a r2 con flag activado (por objeto):** cambian `diag_2k2_report.cc`, `BargeinBlock`
  y, por el desplazamiento de 1280 B en `Buffers` (verificado: `addmi +0x500`),
  `RecordEvent`, `OnUplink`, `SetOutputVolume` y el constructor del codec.
- **Recursos:**
  - Flash: +2848 B frente a `ea3fc87c`.
  - bss: +48 B.
  - PSRAM: 37 808 B (+9472: la ventana de frames pasa a 8 palabras y hay 8 KB de copias de
    trabajo).
  - `BargeinBlock`: marco de 112 → 128 B y +59 instrucciones (2 sumas más por muestra y el
    armado).
  - D2K2, peor camino (`bi-snap`): +240 B frente a r1 (`Events` 96 + `Snapshot` 576, ambas
    `noinline`). r1 terminó la sesión de 3 h con 1704 B libres de mínimo (1752 B al cierre de
    la fase D), así que para r2 se esperan unos 1,46 KB libres (inferencia).

### 8.4 Candidata r2

Compilada desde `112524d` con las mismas líneas que `ea3fc87c`; las opciones nuevas quedan
en su valor por defecto.

| Artefacto | SHA-256 |
|---|---|
| `xiaozhi.bin` (2 659 072 B) | `6ef54331ccf9b82d5e7e6e45bf0aec21f063add0d0d42cf414bf06f4398e4d61` |
| `xiaozhi.elf` | `d1f7315ca636eec8736dfe03eef0be50d0541568f388b4d0b1d4d5263f4a3091` |
| `xiaozhi.map` | `674a795cf69f21424faf0a0db96334c849828fb620e157fd0e084133f741cfce` |
| `sdkconfig` | `95f55d7fa25a4eba5f9f21eea10ef164afa0e88d5fe6557b54df9073e2cdd68d` |

Manifiesto: `tmp/build/candidate-112524d-SHA256SUMS` (`38edf365…`, fuera de Git).

### 8.5 Pendiente de validación física (no autorizada)

Pila de D2K2 en los volcados con la línea VAD; coste real de la estimación y del hook de
bloque; tasa de estimaciones válidas y su concentración en Speaking; utilidad de `bi-mic`
para el protocolo de ruido N0–N4; comparación de núcleos solo si se compila la opción de
núcleo 1.
