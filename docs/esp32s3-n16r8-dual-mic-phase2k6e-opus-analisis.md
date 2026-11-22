# Fase 2K.6e — Degradación de `opus_codec`: análisis offline y propuesta de experimento

Placa SPuC ESP32-S3 N16R8 dual-mic. La placa sigue con 2K.6d etapa 1 (`e823f261…`) y la UART
cerrada. Todo el trabajo es análisis de código, ELF archivados y logs ya capturados: no hay
compilaciones para la placa, escrituras, accesos a la UART, reinicios ni operaciones de Git.
Evidencias en `tmp/phase2k6e-evidence/` (`manifest.json`).

## 0. Correcciones al informe de 2K.6d

- **`dec=61 ms` era el máximo de cada ventana de 5 s, no el tiempo de cada paquete.** El formato
  de D2K2 es `máx@inicio/aux,lentos/conmutados/total`, donde "lentos" son los de más de 20 ms.
  Medido sobre todas las operaciones:

  | Sesión | Decodificaciones > 20 ms | Decodificaciones interrumpidas | Codificaciones interrumpidas |
  |---|---|---|---|
  | 2K.6d | **46,7 %** (243/520) | **97,5 %** | **99,1 %** |
  | 2K.6c | 0,0 % | 16,6 % | 11,6 % |
  | 2K.5 | 0,0 % | 22,8 % | 12,7 % |

- **`aux` no es tiempo de CPU.** Es la variación del contador de tiempo de ejecución, que el
  kernel solo actualiza cuando la tarea sale de la CPU (`diag_2k2.h`). `aux>0` solo significa que
  la operación fue expulsada o se bloqueó al menos una vez. La afirmación "mismo trabajo de CPU"
  queda **retirada**.

## 1. Creación de `opus_codec`

- Se crea en `AudioService::Start()` (audio_service.cc:179) con
  `xTaskCreate(…, "opus_codec", 2048*12, this, 2, …)`:
  - **prioridad 2**;
  - **sin afinidad**;
  - pila de 24 KB en el heap por defecto de `xTaskCreate`.
- Las otras tareas de audio:

  | Tarea | Prioridad | Afinidad |
  |---|---|---|
  | `audio_input` | 8 | fijada al núcleo 0 |
  | `audio_output` | 4 | sin afinidad |
  | `afe_ingress` | 3 | núcleo 0 |
  | `audio_afe` | 3 | núcleo 1, por la FPU (2F) |
  | `taskLVGL` | 1 | núcleo 1 |
  | `main` | 10 | núcleo 0 |

- **Bucle de la tarea:**
  - espera a `audio_queue_mutex_` y a la variable de condición;
  - **libera ese mutex antes de decodificar**;
  - la medida D2K2 `dec` incluye la toma de `decoder_mutex_` y la decodificación más el
    remuestreo.
- **`decoder_mutex_`** también lo toman, de forma breve, `ResetDecoder()` (en los cambios de
  estado, desde la tarea principal) y `SetDecodeSampleRate()` (en la propia tarea). No se usa en
  cada paquete desde otra tarea.
- **`SetDecodeSampleRate()`** se ejecuta en `opus_codec` antes de cada decodificación. Solo
  reabre el decodificador y el remuestreador si cambia la frecuencia. El primer paquete de 24 kHz
  tras el arranque abre `esp_ae_rate_cvt` una sola vez: `Resampling audio from 24000 to 16000`
  aparece 1 vez por sesión.

## 2. Uso de FPU y coprocesadores

- **Método:**
  - copia solo para análisis del ELF de 2K.6d sin `.xt.prop`/`.xt.lit`, con las secciones
    ejecutables idénticas byte a byte;
  - recorrido por flujo de control desde la entrada de cada función, decodificando bajo demanda en
    los destinos de salto no alineados con el desensamblado lineal (hay datos intercalados), como
    en 2G;
  - se siguen llamadas directas y punteros a función cargados con `l32r` antes de `callx`.
- **Resultado** (`fpu-flow.txt`):

  | Punto de entrada | Funciones alcanzables | Con FPU | Con `ee.*` |
  |---|---|---|---|
  | `esp_ae_rate_cvt_open` | 76 | **2**: la propia (`float.s`, `lsi`, `ssi`, `rfr`, `wfr`, `oeq.s`, `olt.s`; primera en 0x420bb1f9) y `fa_fir_lpf_cof_use_blackman` | 0 |
  | `esp_ae_rate_cvt_process` | 71 | 0 | 0 |
  | `esp_opus_dec_open` / `_decode` / `_reset` | 74–83 | 0 | 0 |
  | `esp_opus_enc_open` / `_process` | 70–109 | 0 | 0 |

- **Límite:** no se resuelven punteros a función guardados en tablas de datos. La ausencia de FPU
  en Opus es estática y conservadora, no está demostrada en ejecución.

## 3. Política de fijación de IDF (`90f35139`, FreeRTOS V10.5.1 SMP del port Xtensa)

- **El mecanismo:** `_frxt_coproc_exc_hook` (portasm.S:732–757) se ejecuta en cada excepción de
  coprocesador de una tarea, siempre que el planificador esté en marcha y no se esté en una
  interrupción, y escribe **`TCB.xCoreID = núcleo actual`**.
- **Coprocesadores del S3:** CP0 (FPU) y CP3 (`cop_ai`, instrucciones `ee.*`), según `tie.h`.
- **Consecuencia:** una tarea sin afinidad queda fijada al núcleo donde usa la FPU por primera vez.
  En `opus_codec` eso ocurre al abrir el remuestreador con el primer audio de 24 kHz. El núcleo
  depende de dónde se ejecutaba la tarea en ese instante: por ejemplo, el núcleo de la tarea que
  la despertó o cuál estaba en un punto de replanificación. **Varía entre arranques.**
- **Observación directa (sesión 2K.6):**
  - `opus_codec` **sin fijar** a 127,46 s;
  - remuestreador abierto a 128,5 s;
  - **`core=1`** a 485,54 s (listados de tareas de los volcados D2K6);
  - en esa sesión, 9,3 % de codificaciones interrumpidas y 0 % lentas.

## 4. Planificación y carga en 2K.5, 2K.6c y 2K.6d

- **Escucha en calma** (sin decodificar, LVGL < 2 %): codificaciones interrumpidas **5,0 %** en
  2K.5 frente a **100 %** en 2K.6d (`opus-switch-analysis.txt`). Como se repite sin carga de
  conversación ni de pantalla, apunta a la **colocación** de la tarea.
- **Habla:** en 2K.6d el núcleo 1 estuvo libre el 82 % del tiempo y el núcleo 0 lo estuvo entre el
  1,8 % y el 13,8 %, ocupado por `afe_ingress` (prioridad 3, entre el 65 % y el 75 %) y
  `audio_input` (prioridad 8, cada 10 ms).
- **Una tarea de prioridad 2 lista y sin fijar no podría quedarse esperando con un núcleo libre:**
  el planificador SMP la ejecutaría en el núcleo 1. Solo se explica si estaba **fijada al
  núcleo 0** o **bloqueada**.
- **El bloqueo es poco probable para explicar el 97–100 %:**
  - `decoder_mutex_` solo lo toman otras tareas en los cambios de estado;
  - la codificación (también interrumpida al 100 %) no toma ese mutex dentro de la medida;
  - la decodificación Opus no tiene ningún bloqueo alcanzable en el análisis estático.
- **Conclusión por eliminación:** en 2K.6d, `opus_codec` estuvo fijada al núcleo 0. En 2K.6
  (directo) y probablemente en 2K.5 y 2K.6c, al núcleo 1. **No está medido directamente en 2K.6d.**
- **Sobre el cambio de versión:** no se le atribuye la causa. El mecanismo depende del arranque y
  las diferencias de código entre 2K.6c y 2K.6d no tocan `opus_codec` (§1 y propuesta 2K.6d §1).

## 5. ¿Se puede medir sin hooks? Sí, desde contexto de tarea

- **Afinidad efectiva:** `xTaskGetCoreID(opus_codec_task_handle_)` devuelve `TCB.xCoreID`. Es la
  API que ya usa D2K6 para listar tareas y se puede llamar desde el informador D2K2 (prioridad 0)
  cada 5 s.
- **Núcleo de ejecución real:** `esp_cpu_get_core_id()` dentro de `opus_codec` al empezar y
  terminar cada operación. Coste: un contador.
- **Instante y operación de la fijación:** la sonda G-O (`CONFIG_SPUC_OPUS_AFFINITY_PROBE`,
  `main/audio/opus_affinity_probe.*`) ya registra la afinidad y el núcleo antes y después de
  `RateOpen`, `DecoderOpen`, `Decode` y `Encode`:
  - se congela en el primer cambio de afinidad;
  - informa solo con el audio en reposo, desde el temporizador de diagnóstico existente;
  - usa solo enteros, sin hooks;
  - es compatible con la configuración de 2K.5 (TX_TRACE=y, FETCH_GATE=n, sin
    SCHED/LATENCY_DIAGNOSTICS);
  - nunca se ha instalado.

## 6. Experimento propuesto (sin cambios funcionales)

**Firmware de observación** `2k6e-opus-obs` = 2K.5 + D2K2 + sonda G-O + tres campos nuevos de D2K2
bajo una opción propia, `CONFIG_SPUC_DIAG_OPUS_PLACEMENT`. Sin D2K6 ni hooks.

| Medida | Dónde | Coste |
|---|---|---|
| `oaff` = `xTaskGetCoreID(opus)` por ventana (−1 sin fijar, 0 o 1) | informador D2K2 | 1 llamada cada 5 s |
| `dcore=n0/n1`, `ecore=n0/n1`: operaciones de decodificación y codificación por núcleo de ejecución (al final de la operación) | `opus_codec`, ya dentro de `diag2k2::Op` | 2 contadores atómicos relajados |
| `dlk`: pico de espera por `decoder_mutex_`, separado de `dec` | `opus_codec` | 1 medida, como las existentes |
| Evento de fijación (operación, instante, núcleo antes y después) | sonda G-O | ya implementado |

Se mantienen `idle0`/`idle1`, la CPU por tarea y `switched`/`slow` de `dec` y `enc`.

**Protocolo** (cada etapa con su autorización física):

1. Instalar `2k6e-opus-obs`.
2. Hacer **6 arranques independientes**. En cada uno, abrir la captura y hacer una sesión corta:
   "Alexa", 3 turnos (uno largo) y despedida, unos 3 minutos.
3. En cada arranque anotar: núcleo de fijación y operación (G-O), `oaff`, `dcore`/`ecore`, % de
   operaciones interrumpidas y lentas, `dlk`, `idle0`/`idle1`, descartes en codificación y
   decodificación, e impresión subjetiva.

**Interpretación:**

| Observación | Conclusión |
|---|---|
| `oaff=0`, operaciones en el núcleo 0, ~100 % interrumpidas, lentas > 0, `dlk`≈0 | **Fijada al núcleo 0 y sin CPU** (H1) |
| `oaff=1`, ~10 % interrumpidas, 0 % lentas | **Núcleo 1, sana** |
| Lentas con `dlk` alto | **Espera por mutex** (H2) |
| `oaff=1` y aun así lentas | Otra causa: carga del núcleo 1 o LVGL. Hipótesis nueva |
| Fijación en una operación distinta de `RateOpen` | Corrige §2: hay otro uso de coprocesador |

Si los 6 arranques dan siempre el mismo núcleo, se ampliará la muestra antes de concluir. La
fijación no es aleatoria pura y puede estar sesgada.

## 7. Alternativas de diseño (solo para valorar; no se implementan)

| Alternativa | A favor | En contra / riesgo |
|---|---|---|
| **Afinidad explícita de `opus_codec` al núcleo 1** (`xTaskCreatePinnedToCore(…, 1)`) | Determinista; el núcleo 1 está libre en un 80 % mientras se habla; su prioridad (2) supera a LVGL (1) | LVGL (que espera activamente el flush SPI) y `audio_afe` (3) comparten núcleo; puede alargar refrescos y afectar a los cierres de 2K.5/2K.6. Hay que medirlo |
| **Afinidad explícita al núcleo 0** | — | Reproduce la degradación observada (H1) |
| **Evitar la fijación accidental**: abrir el remuestreador fuera de `opus_codec` (inicialización ya fijada) para que la tarea siga sin afinidad | Mantiene la migración libre | Depende de detalles internos de la biblioteca: si una versión futura usa FPU en `process` o en Opus, vuelve la fijación accidental. Cambia el orden de inicialización (frecuencia del servidor conocida de antemano) |
| **Reparto equilibrado** (fijar todas las tareas de audio de forma explícita) | Elimina el no determinismo de todas las tareas sin afinidad (`audio_output` también lo es) | Cambio de arquitectura más amplio; requiere una matriz de validación (AEC, MMR, cierres, LVGL) |
| **Prioridades** | — | Subir `opus_codec` por encima de 3 competiría con `afe_ingress`/`audio_afe` y puede reintroducir descartes MMR. No se propone modificarlas sin datos |

Orden recomendado: (1) el experimento de observación; (2) solo si confirma H1, un A/B físico con
afinidad explícita al núcleo 1, midiendo también LVGL, los cierres y los descartes MMR.

## 8. Limitaciones

- El análisis de FPU es estático y no resuelve tablas de punteros a función.
- La fijación en 2K.6d se deduce por eliminación, no se ha medido.
- Se han analizado tres sesiones con un solo arranque cada una.
- El comportamiento del servidor (END sin goodbye) queda fuera de este análisis.
