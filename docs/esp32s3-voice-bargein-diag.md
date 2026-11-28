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

## 9. Revisión 3: ventanas de comienzo de reproducción (offline, no instalada)

Motivo: en la fase D de r2, el corte inicial coincidió con un exceso de +13,6 dB del audio
enviado sobre m1 en el primer comienzo de reproducción desde la creación del AFE. En otros 15
comienzos observados (r1 y r2) el exceso fue de −23 a +3 dB. r2 solo ve un comienzo si hay
un `tts stop` o un `stt` en los 3 s siguientes. Código en `fa50fed` y `74c6d1d`, dentro de
`CONFIG_SPUC_BARGEIN_DIAG`. No cambian el PCM, AEC, SE/BSS, VAD, WakeNet, Opus, EPWT60, el
volumen ni el uplink.

> **Rectificado (ver 9.7).** Se conserva el texto original como registro. El saludo de r2 no
> fue la primera reproducción acústica desde la creación del AFE: antes sonó el sonido de
> arranque. La hipótesis de "primera reproducción de la instancia del AFE" queda invalidada.

### 9.1 Auditoría de los campos de ESP-SR 2.4.7 (`afe_fetch_result_t`)

| Campo | Documentado (cabecera) | Verificado | Uso en r3 |
|---|---|---|---|
| `data` / `data_size` | salida del canal objetivo, tamaño en bytes | es el PCM que el motor ya consume (`HandleVoiceResult`) | energía por fetch, calculada en memoria; las muestras no se guardan |
| `trigger_channel_id` | "channel index of output" | entero; no se ha verificado a qué etapa pertenece | valor por bloque de 100 ms y cambios (`*`) |
| `data_volume` | volumen de la entrada en dB antes del AGC; ventana de unos 1,5 s con WakeNet, una trama sin él | float | media por bloque de 100 ms; solo se interpreta tal como lo documenta la cabecera |
| `raw_data` / `raw_data_channels` | "multi-channel output data" / número de canales | el `afe_fetch` de 2 micrófonos guarda un puntero interno en ese campo; no se ha verificado su tamaño, formato ni etapa | **no se lee**: solo se registra si es nulo y cuántos canales declara |

No se atribuye ninguna señal a la salida del AEC anterior a SE/BSS.

### 9.2 Diseño

- **Productor `audio_input`** (`BargeinBlock`, una comparación por bloque de 10 ms):
  - `OnsetDetector` marca un comienzo en el primer bloque con referencia ≥ −40 dBFS tras al
    menos 300 ms sin ninguno, en el primero de todos o en el primero tras una instancia
    nueva del AFE.
  - El evento `kPlayOnset` lleva el instante de adquisición del bloque, los ms desde la
    última referencia activa (o "nunca") y la época del AFE.
- **Productor `audio_afe`** (`HandleVoiceResult`):
  - por fetch (32 ms), un registro en `FetchRing` de 512 entradas (unos 16 s) con la energía
    de la salida, `trigger_channel_id`, `data_volume`, la presencia de `raw_data` y el VAD;
  - el coste del hook se mide sin compare-exchange (`RecordCostSingle`).
- **Creación del AFE:** `OnAfeCreated()` se llama tras crear el AFE y validar su geometría,
  e incrementa la época (evento `kAfeCreated`).
- **Reporter D2K2:**
  - `OnsetClassifier` clasifica cada comienzo: `afe` (primero de la instancia), `session`
    (primero de la sesión), `turn` (primero del turno) o `resume` (reanudación).
  - `PendingOnsets` es una cola fija de 4. Si está llena, un comienzo que no sea `resume`
    sustituye al `resume` más antiguo; si no, se descarta y se cuenta por clase.
  - Un comienzo se vuelca cuando han pasado 1,5 s + 0,4 s, con un máximo de 2 por informe.
    Si el volcado llega más de 15 s tarde se marca `late=1` y los bloques que falten salen
    como `na`.
- **Salida** `bi-on`, 10 líneas por comienzo:
  - cabecera con `cls`, `sil`, `afe`, `first_afe`, `sess`, `turn`, `turn_dt`, `st`, `chg`
    (estados entrados durante la ventana), `age` y `late`;
  - 20 bloques de 100 ms (−0,5 s a +1,5 s; el bloque 5 contiene el comienzo) de `m1ac` y
    `m2ac` (RMS sin DC), `rf`, `out` (salida del AFE), `up` (uplink), `vol`, `trig` y `vad`;
  - el contador `on=vistos/volcados/tarde q= drop=afe/session/turn/resume` va en la línea
    `bi`, y `fch=máx/media` en µs.
- **Bases de tiempo:**
  - m1, m2 y la referencia usan el instante de adquisición (ISR);
  - `out`, el instante del fetch;
  - `up`, el instante de codificación y envío.
  - El desfase entre ellas no se corrige, porque no está medido.

### 9.3 Validación offline

- **Nuevos tests del driver:**
  - detector: primera reproducción del arranque, primera tras una instancia nueva del AFE,
    reproducción continua, pausas de 290 ms (no marcan comienzo) y de 300 ms, pausa de
    45 min y señal insuficiente;
  - clasificador: sesión desde Idle y desde Connecting, turnos, reanudaciones y comienzos
    fuera de Speaking;
  - cola: saturación, prioridad, descartes por clase, madurez y retención frente a la
    capacidad de cada ring;
  - ventana: alineación pre y post, RMS sin DC, energía de la salida, `trigger` con cambios
    dentro de un bloque, volumen, cambio de sesión dentro de la ventana y reporter más
    tarde que la retención;
  - registros de fetch: nulos, NaN, límites y PCM no modificado; época del AFE.
- **Contrato nuevo:** el hook de `HandleVoiceResult` solo lee, no desreferencia `raw_data` ni
  escribe en el resultado. La marca del AFE va después de validar la geometría, y los
  volcados y la cola están acotados.
- **Suite de host completa:** 461 tests correctos, 5 omitidos.

### 9.4 Binarios y recursos (IDF v6.0.3)

- **Flag desactivado, frente a r2 desactivado:** solo difieren `EncodeWakeWordData`,
  `EnableInput` y `FlushOutput`, por constantes de número de línea (comprobado: +14 y +6
  líneas). Frente a `ecc8dcb`, las mismas 4 funciones de siempre.
- **Flag activado, frente a r2, por objeto:**
  - en `afe_audio_engine.cc`, solo `HandleVoiceResult`, `Initialize` (los hooks), el
    `OnFetch` nuevo y la constante de línea de `EncodeWakeWordData`;
  - `IngressTask`, `ProcessingTask`, `ApplyPendingReset` y los contadores P4 son idénticos;
  - un primer intento con compare-exchange cambiaba el inlining de `RecordRecovery` y de
    `Peak::Record`, por eso se corrigió en `74c6d1d`;
  - el resto de cambios está en el reporter y en `BargeinBlock`.
- **Recursos frente a r2:**
  - Flash: +5328 B (bin de 2 664 400 B).
  - SRAM estática: +576 B (data +544, bss +32).
  - PSRAM: 52 144 B (+14 336, por `FetchRing`).
- **Pila:**
  - `BargeinBlock` 128 → 144 B (en `audio_input`, que tenía 4692 B libres).
  - `HandleVoiceResult` 64 → 80 B, más `OnFetch` de 80 B (en `audio_afe`, que tenía 1804 B
    libres).
  - D2K2, peor camino: `DumpOnset` 624 + `ExtractVolume` 432 sin printf, o 624 + 112 + printf.
    Se estiman unos 48 B más que el peor camino de r2 (`bi-snap`), es decir, unos 1,56 KB
    libres frente a los 1608 B medidos (inferencia).
- **CPU (estimación, sin medir):**
  - unas 16 000 MAC/s en `audio_afe`;
  - un volcado recorre unos 3000 registros de los rings y unos 1 KB de UART (unos 90 ms a
    115 200 baudios); hay como máximo 2 por informe.

### 9.5 Candidata r3

Compilada desde `74c6d1d` con las mismas líneas que r2 (sdkconfig idéntico, `95f55d7f…`).

| Artefacto | SHA-256 |
|---|---|
| `xiaozhi.bin` (2 664 400 B) | `244bb6d14957c368186f2d33e4d96d034cfcc8a8df825489f5887d445c5e580c` |
| `xiaozhi.elf` | `73ea96f44e3df917148f48b4717b7051fd0346ec83ff5ee8d2cd6f2954696fc2` |
| `xiaozhi.map` | `d00e782b9e8a461c60f65b67852bc4564659939101ee5f3e52a4443fc070fc2a` |
| `sdkconfig` | `95f55d7fa25a4eba5f9f21eea10ef164afa0e88d5fe6557b54df9073e2cdd68d` |

Manifiesto: `tmp/build/candidate-74c6d1d-SHA256SUMS` (`8a6a2267…`, fuera de Git).

### 9.6 Protocolos físicos propuestos (no autorizados)

**Piloto P0 (un arranque, el que produce la instalación):**
1. Reposo de 10 min en Idle sin hablar.
2. Sesión S1: «Alexa», saludo escuchado en silencio y 2 turnos cortos.
3. 10 min de reposo y sesión S2 igual.
4. 30 min de reposo y sesión S3 igual.
5. «Adiós».

Se anota la hora de cada paso. Objetivos:
- validar `bi-on`, sus clases y tiempos, `fch` y la pila de D2K2;
- comprobar que el primer comienzo es `cls=afe` y el de S2 y S3 es `cls=session`, con `sil`
  de unos 10 y 30 min;
- obtener la primera comparación `afe` frente a `session`.

Paradas: las de siempre (Tmr Svc < 128 B, D2K2 < 512 B, panic o WDT, tormenta P4 real,
pérdidas sostenidas de audio, regresión audible).

**A. Primeras reproducciones tras el arranque** (requerirá autorizar reinicios):

> **Superado (ver 9.7).** El comienzo `afe` es siempre el sonido de arranque, no un TTS, y en
> Idle no hay registros de la salida del AFE. Este protocolo no puede medir lo que pretendía.

- 3 arranques controlados, cada uno con 10 min de reposo y una sesión como en P0.
- Variable: exceso `out`−`m1ac` y `up`−`m1ac` en los bloques 5–10 del comienzo `afe`,
  frente a los `turn` y `resume` del mismo arranque.

**B. Reposo largo sin reiniciar el AFE:**
- En un mismo arranque, sesiones tras 2, 10 y 30 min de reposo.
- Variable: el mismo exceso en los comienzos `session`, en función de `sil`.

**Interpretación:**

| Resultado | Lectura |
|---|---|
| Exceso > 6 dB en la mayoría de comienzos `afe` y no en `session` | transitorio de inicialización de la instancia |
| Exceso también en `session` y creciente con `sil` | efecto del reposo sin referencia |
| `trig` cambia en esos mismos bloques | apoya re-convergencia o selección de SE/BSS |
| Sin repetición | episodio aislado; la política del servidor queda como explicación más simple |

### 9.7 Rectificación de la hipótesis de la primera reproducción del AFE

Hipótesis original, de la auditoría posterior a la fase D de r2 (registrada en 9 y 9.6): el
exceso de +13,6 dB del saludo cortado estaría asociado a la primera reproducción desde la
creación del AFE. El indicio era que los dos primeros TTS de arranque observados (r1 +3,1 dB,
r2 +13,6 dB) daban los mayores excesos sin voz presente.

**Evidencia nueva (hechos):**
- Instalación de r3, 28/11/2026: el primer comienzo detectado (`cls=afe`, 6,71 s, a los 0,13 s
  de crear el AFE) es una reproducción de unos 1,1 s que coincide con el mensaje "Startup wake
  word hint". No es un TTS.
- Releyendo las capturas de r1 y r2, en sus arranques también se reprodujo ese mismo audio:
  - la ventana de 6–11 s tiene una referencia media de −32,0 dBFS en r1 y −33,4 dBFS en r2;
  - el codec aceptó 17 280 muestras de salida (~1,08 s);
  - aparece el mismo mensaje de log.
- Por tanto, el saludo cortado de r2 fue el **primer TTS del arranque**, unos 46 min después del
  sonido de arranque. **No** fue la primera reproducción acústica del AFE.
- Además, en Idle el AFE no entrega salida al motor de voz, así que r3 no registra `out`, `up`,
  `vol` ni `trig` en el comienzo `afe`.

**Estado:**
- La hipótesis original queda **invalidada**: se basaba en una premisa falsa.
- La alternativa, que el exceso dependa de un **reposo prolongado sin referencia**, es
  compatible con el piloto P0 de r3, pero **no está demostrada**:
  - sesiones con reposo de 15–30 min: 3 de 4 primeros TTS con salida − m1 ≥ 15 dB (+15, +16,
    +4, +22);
  - sesiones con reposo de ~30 s: 0 de 4 (−8, +6, +3, +8);
  - muestra pequeña, con un entorno no controlado y una línea base de salida − m1 de +3..+4 dB.
- Esta rectificación no aporta evidencia de ninguna causa nueva; solo corrige la premisa.
- El protocolo A de 9.6 queda superado. El seguimiento se diseña sobre comienzos `session` con
  reposos cortos y largos alternados, dentro de un mismo arranque.
