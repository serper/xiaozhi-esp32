# Fase 2K.6 — investigación del bloqueo de `audio_afe` durante LVGL (offline)

**Estado:** investigación y preparación diagnóstica offline. El dispositivo sigue con 2K.5
(`4558d97c…`). No se ha abierto la UART, no se ha escrito flash ni NVS y no hay commit, merge ni
push. No se han cambiado prioridades, afinidades, pilas, AFE, Fetch Credits, Opus, UDP, SPI ni el
comportamiento visual.

**Variante diagnóstica:** `spuc-s3-n16r8-dualmic-st7789-2k6-diag`, es decir, 2K.5 +
`CONFIG_SPUC_DIAG_2K6=y`. Está en `tmp/phase2k6-evidence/artifacts/build/xiaozhi.bin` (2 641 024 B).
SHA-256: **`192470a17f1ebbab9ecac2f186b6c1e4f55b1f4c17b20d33374648ae1a038279`**.
No está autorizada su instalación.

## 1. Episodio de referencia

Cierre a 2023,5 s de la captura física de 2K.5 (reloj D2K2):

- el refresco LVGL va de 2023,307 a 2023,619 s;
- el lock de entrada queda libre desde 2023,343 s;
- `audio_afe` no vuelve a intentar el reset hasta 2023,619 s;
- rlat 344 ms, ingesta en espera 278 ms y 18 drops del MMR;
- espera LVGL de la tarea principal: 5,6 ms.

**Lo que ya se sabía:** coincidencia temporal exacta (al milisegundo) entre el final del refresco y
el reset aplicado.

**Lo nuevo de esta fase**, leyendo de nuevo el mismo episodio:
- en esa ventana, la tarea principal **sí agotó dos esperas acotadas de 10 ms** sobre el lock LVGL
  (`lvto=2/2@2023281-2023311`);
- la segunda termina 4 ms después de que empiece el refresco (2023,307);
- «5,6 ms» es el máximo de *una* espera, no la ausencia de espera.

Un intervalo sin `rbusy` no prueba por sí solo falta de CPU: `audio_afe` también podría estar
bloqueada antes de su siguiente intento.

## 2. Auditoría (solo lectura)

### 2.1 Perfil de scheduling existente (`CONFIG_SPUC_SCHED_DIAGNOSTICS`, fase 2F)

**Qué hace:**
- hooks de kernel (switch in/out, ready, create/delete) inyectados en FreeRTOS con `-include`;
- contabilidad por tarea bajo **un spinlock global compartido por los dos núcleos** en cada cambio
  de contexto, con búsqueda lineal en 32 slots;
- grabador circular de 384 eventos por tipo de span en PSRAM, disparado por decode > 60 ms o por
  la edad de un paquete;
- un publicador que hace `uxTaskGetSystemState` cada 5 s y vuelca 4 eventos cada 200 ms.

**Por qué no sirve para esta prueba:**

| Criterio | Perfil 2F |
|---|---|
| Compatibilidad con la base 2K.5 | **No**: `depends on !SPUC_TX_TRACE && !SPUC_LATENCY_DIAGNOSTICS`. 2K.5 usa `TX_TRACE=y`, así que habría que cambiar la base |
| Coste medido en campo (2F) | Publicador al 4,8–12,6 % de un núcleo; inventario de hasta 4,8 ms con el kernel protegido; `record_max` de 52 ms. La propia 2F concluyó que «no es un observador neutral» |
| Datos necesarios | No registra prioridad efectiva, herencia/desherencia, sitio de bloqueo ni tomas fallidas de mutex. Su disparo no cubre el reset tardío del AFE |
| Línea temporal por núcleo | Solo agregados por ventana; los eventos son spans de las tareas de audio, no cambios de contexto |

**Conclusión:** es demasiado intrusivo e incompleto para discriminar este episodio. Se ha diseñado
un diagnóstico específico (sección 4).

### 2.2 Tareas: prioridad, afinidad y pila

| Tarea | Prio | Afinidad | Pila | Notas |
|---|---|---|---|---|
| `main` (Application) | 10 (`vTaskPrioritySet`) | núcleo 0 (`ESP_MAIN_TASK_AFFINITY_CPU0`) | 8 KB interna | intenta el lock LVGL con espera acotada (10 ms en transiciones; 0 ticks en el resto) |
| `audio_input` | 8 | núcleo 0 | 6 KB interna | |
| `audio_output` | 4 | sin fijar | 4 KB interna | |
| `afe_ingress` | 3 | núcleo 0 | **4 KB PSRAM** | `heap_caps_malloc(4096, SPIRAM)` |
| **`audio_afe`** | 3 | **sin fijar al crearse; fijada en la práctica al núcleo 1** (2F: «afinidad efectiva 1 observada») | **4 KB PSRAM** | `heap_caps_malloc(kProcessingTaskStackSize, SPIRAM)`; HWM en 2F 1 868 B libres |
| `opus_codec` | 2 | sin fijar; 2F la observó fijada al núcleo 0 | 24 KB | |
| **`taskLVGL`** | **1** | **núcleo 1** (`task_affinity = 1`) | 7 168 B interna | |
| `esp_timer`, `wifi`, `tiT` | 22, 23, 18 | núcleo 0 / 0 / sin fijar | — | |
| `D2K2` | 0 | — | PSRAM | |

**Fijación por FPU** (`portasm.S`, líneas 748–756 de IDF 6): una tarea sin afinidad queda fijada al
núcleo en el que usa por primera vez el coprocesador (FPU). ESP-SR usa FPU, lo que explica la
afinidad efectiva 1 de `audio_afe`.

Consecuencia: **`audio_afe` y `taskLVGL` comparten el núcleo 1**, y en ese núcleo `audio_afe` solo
puede ejecutarse si `taskLVGL` tiene menos prioridad que ella en ese momento.

### 2.3 Ruta LVGL: temporizador, render, flush, SPI y espera

1. `lvgl_port_task` (núcleo 1, prio 1) toma `lvgl_mux`, un **mutex recursivo de FreeRTOS con
   herencia de prioridad**. Lo retiene durante todo `lv_timer_handler()`: los temporizadores
   (incluido el gancho de 2K.4/2K.5) y el refresco.
2. Render por franjas en un búfer **interno** de DMA de 240 × 20 px (`buff_dma=1`, `buff_spiram=0`,
   un solo búfer y refresco parcial).
3. Flush: `esp_lcd_panel_draw_bitmap` → `panel_io_spi_tx_color`, que hace:
   - `spi_device_acquire_bus` (semáforo binario; no es un mutex y no suma `uxMutexesHeld`);
   - envío del comando por sondeo;
   - `spi_device_queue_trans` de los píxeles.
4. Espera: sin `flush_wait_cb`, LVGL 9.5 hace **`while(disp->flushing);`**, una espera activa en
   `taskLVGL`. La ISR SPI (en IRAM) termina con `lv_disp_flush_ready`.
5. **El SPI va a 1 MHz** (`DISPLAY_SPI_HZ`): una franja de 9 600 B tarda unos 77 ms y la pantalla
   completa unos 0,92 s, lo que cuadra con el primer refresco de 935 ms. Un refresco de 312 ms son
   unas 4 franjas, y casi todo ese tiempo es espera activa con `lvgl_mux` tomado.

**Memoria:**
- los assets (fuentes, emojis) se mapean con `esp_partition_mmap`, así que se leen por caché y no
  deshabilitan la caché;
- el pool LVGL (2,5 MB), las pilas de `audio_afe` y `afe_ingress`, los modelos ESP-SR y los
  stacks del reportero están en PSRAM;
- flash y PSRAM comparten la caché de datos de 32 KB;
- TLS usa memoria externa (`MBEDTLS_EXTERNAL_MEM_ALLOC=y`).

### 2.4 Bloqueos en `audio_afe` (`ProcessingTask`)

Puntos de espera reales:
- `xEventGroupWaitBits(kAfeActive, portMAX_DELAY)`;
- `xEventGroupWaitBits(kFetchWake, 10/100 ms)`;
- `fetch_with_delay(20 ms)`, la del vendor.

La entrada y los controles usan `try_lock`; no hay esperas en el lock de entrada.

Lo que excluyen los D2K2 existentes en el episodio:
- **`kAfeActive` no estuvo inactivo**: `inact` < 1 ms, con resolución de 1 ms;
- **no hubo un fetch ni un manejo de voz largos**: `afe fetch` máx. 11 ms y `voice` 0,35 ms.

Quedan sin cubrir: la espera de `kFetchWake` y el tiempo «Ready pero sin ejecutarse».

### 2.5 Herencia de prioridad en FreeRTOS (IDF 6, `tasks.c`)

- Si `main` (prio 10) espera `lvgl_mux`, `taskLVGL` hereda prio 10 (`xTaskPriorityInherit`).
- Al agotarse la espera, `vTaskPriorityDisinheritAfterTimeout` **solo baja la prioridad si el
  dueño tiene exactamente un mutex** (`uxMutexesHeld == 1`). El código lo comenta como «a
  simplification in the priority inheritance implementation».
- En otro caso, la prioridad heredada se mantiene hasta que `xTaskPriorityDisinherit` ve
  `uxMutexesHeld == 0`, es decir, hasta que el dueño devuelve **su último mutex**. Para
  `taskLVGL`, eso es el `lvgl_port_unlock()` al final de `lv_timer_handler()`: **el final del
  refresco**.

### 2.6 Efecto de los contadores D2K2 existentes

Son átomos relajados y no toman ningún mutex. La excepción es `Op(..., track_cpu=true)`, que hace
dos `vTaskGetInfo` (spinlock breve). El reportero D2K2 hace `uxTaskGetSystemState` cada 5 s con
prioridad 0. Ninguno toma `lvgl_mux`.

## 3. Hipótesis ordenadas por evidencia

| # | Hipótesis | A favor | En contra / pendiente |
|---|---|---|---|
| **1** | **A-PI: herencia de prioridad.** La espera acotada de `main` sobre `lvgl_mux` sube `taskLVGL` a prio 10 en el núcleo 1, donde está fijada `audio_afe`; la espera activa del flush la mantiene ocupada. Si al agotarse la espera `taskLVGL` tenía más de un mutex, la subida dura hasta el final del refresco | Fijación de `audio_afe` al núcleo 1 (observada en 2F y explicada por el código). `taskLVGL` también en el núcleo 1. Código de herencia de IDF 6. En 2K.5, `lvto=2` justo al empezar el refresco. En 2K.2 y 2K.4 el main esperó todo el render (subida continua). La vuelta de `audio_afe` coincide al ms con el fin del refresco en 4 episodios | No se ha identificado qué **segundo mutex** tendría `taskLVGL` en ese instante; sin él, la subida duraría ≤ 10 ms. No se ha observado directamente la prioridad efectiva |
| 2 | **A: falta de núcleo sin herencia.** `audio_afe` Ready mientras el núcleo 1 lo ocupan tareas de prioridad ≥ 3 | Misma fijación al núcleo 1 | En el núcleo 1 solo hay `taskLVGL` (prio 1) de forma sostenida |
| 3 | **B: contención de PSRAM/caché.** La pila de `audio_afe` está en PSRAM, como el pool LVGL y los modelos | Recursos compartidos (caché de 32 KB, bus MSPI) | Durante la espera activa del flush, LVGL apenas toca PSRAM. La contención ralentizaría, pero no explicaría una parada total que termina exactamente con el refresco |
| 4 | **D: espera interna** (`kFetchWake`) sin despertar | Es la única espera no instrumentada | `kAfeActive` está excluido por los datos (`inact` < 1 ms). `kFetchWake` tiene timeout de 10 ms; que no venciera exigiría un fallo del tick (`audio_input` siguió funcionando en el núcleo 0) |
| 5 | **C: recurso compartido** (mutex o cola) | — | Todas las tomas de `audio_afe` con espera están instrumentadas y fueron cortas; no se conoce ningún mutex compartido con LVGL |

## 4. Diagnóstico propuesto: `CONFIG_SPUC_DIAG_2K6` (default `n`)

Solo puede activarse sobre 2K.5 (`depends on SPUC_MAIN_LVGL_UI_CONTENT && SPUC_DIAG_2K2`) y nunca a
la vez que el perfil 2F.

**Hooks de kernel** (`audio/diag_2k6_kernel_hooks.h`, inyectados en FreeRTOS con `-include`, sin
editar el SDK). Registran:
- `traceTASK_SWITCHED_IN`: cada entrada de una tarea con **núcleo y prioridad efectiva**;
- `traceMOVED_TASK_TO_READY_STATE`: paso a Ready de `audio_afe`, `afe_ingress`, `taskLVGL` y
  `main`;
- bloqueos de esas tareas, con su sitio:
  - `traceBLOCKING_ON_QUEUE_RECEIVE`, con el objeto (cola, semáforo o mutex);
  - `traceEVENT_GROUP_WAIT_BITS_BLOCK`, con el grupo y los bits;
  - `traceTASK_DELAY`;
  - `traceTASK_NOTIFY_*_BLOCK`;
- `traceTASK_PRIORITY_INHERIT` (dueño, prioridad heredada y **`uxMutexesHeld` del dueño**) y
  `traceTASK_PRIORITY_DISINHERIT` (dueño y nueva prioridad);
- `traceQUEUE_RECEIVE_FAILED`: toma de mutex fallida por timeout de una tarea vigilada, con el
  **dueño** del mutex. Distingue «desherencia tras timeout» de «subida mantenida».

**Sondas** (solo con la opción activa):
- AFE: petición de reset, intento ocupado y reset servido con su latencia; además, el intervalo
  máximo entre vueltas de `ProcessingTask`, solo como agregado;
- LVGL: inicio y fin de refresco y de la espera de flush, en el anillo y como agregados.

**Anillo:**
- 768 eventos × 12 B en **RAM interna** (`DRAM_ATTR`), nunca en PSRAM, porque los hooks pueden
  ejecutarse sin caché;
- se protege con un spinlock propio; el orden es siempre kernel → anillo;
- guarda historia previa continua. Cuando un reset se sirve con ≥ 150 ms de latencia, se congela
  tras 64 eventos más;
- se vuelca **una vez por captura**, como mucho 3 por arranque: tabla de tareas (handle, nombre,
  prioridad base y efectiva, afinidad, HWM) más los eventos, a ≤ 80 líneas/s, desde una tarea
  `D2K6` de prioridad 0 con pila en PSRAM.

**Línea `D2K6 sched` cada 5 s** (en el reportero D2K2, prioridad 0):
- afinidad real de `audio_afe` (`xTaskGetCoreID`);
- espera máxima Ready → Running y entradas por núcleo de `audio_afe`;
- intervalo máximo entre vueltas;
- prioridad efectiva máxima de `taskLVGL`;
- número de herencias, desherencias y tomas fallidas;
- prioridades actuales;
- llamadas a los hooks y su coste máximo (ns);
- estado del anillo;
- espera de flush (máximo, suma y número);
- **high-water mark** de `audio_afe`, `afe_ingress`, `taskLVGL` y `main`;
- heap interno (libre, mínimo y bloque mayor), PSRAM (libre y mínimo) y DMA libre.

**Coste estimado y perturbaciones:**
- **Hooks:** una lectura de bandera; con el anillo armado, 13 comparaciones, una lectura de
  `esp_timer` y una escritura de 12 B bajo spinlock. Del orden de 1 µs por evento. Con unos 1 500
  cambios de contexto/s (2F midió 2 300 llamadas de hook/s) son **unos 0,1–0,2 % de un núcleo**.
  El coste real se mide en el campo (`hooks` y `hook_max_ns`).
- **IRAM:** auditado en el binario (`hook-audit.txt`); los hooks solo llaman a código en IRAM/DRAM:
  - los átomos `__atomic_*_4`, `esp_timer_get_time` y los spinlocks del port están en IRAM;
  - `pxCurrentTCBs` está en DRAM;
  - se evitó `xTaskGetCurrentTaskHandle`, que está en flash con `FREERTOS_IN_IRAM` desactivado.
- **Memoria:** `.dram0.data` +9,4 KB (el anillo), `.bss` +144 B y `.iram0.text` +0,9 KB. Se espera
  una **SRAM libre ~9,5 KB menor** (mínimo histórico 33,5 KB → ~24 KB). El anillo puede reducirse a
  256 eventos (3 KB) por Kconfig.
- **UART:** +1 línea cada 5 s; durante un volcado, unas 800 líneas en ~10 s (≤ 3 por arranque).
  `uxTaskGetSystemState` se llama solo al armar y en cada volcado.
- **Perturbación:** el observador alarga cada cambio de contexto ~1 µs y el volcado ocupa la UART.
  No toma `lvgl_mux` ni ningún mutex de audio.

## 5. Firmas observables (`scripts/d2k6_analyze.py`)

El analizador reconstruye, sobre el anillo, qué ejecuta cada núcleo y el estado de `audio_afe`
(Running, Ready o Blocked con su sitio) en el intervalo [petición, servido] del reset que disparó
la captura. Clasifica cuando un estado supera el 60 % del intervalo:

| Resultado | Firma | La descarta |
|---|---|---|
| **A-PI** | `audio_afe` Ready la mayor parte del intervalo; su núcleo lo ocupa `taskLVGL` con prioridad efectiva > 3; hay un `Inherit` hacia LVGL al empezar (con `core` = mutexes retenidos > 1 si falló la desherencia); hay `TakeFailed` del main sin `Disinherit` inmediato; `Disinherit` de LVGL al final del refresco | `taskLVGL` siempre a prio 1 durante la parada, o `audio_afe` no Ready |
| **A** | Ready, con el núcleo ocupado por otra tarea de prioridad ≥ 3 | Ocupante de menor prioridad (sería «A-anomaly»: un fallo del planificador) |
| **B** | `audio_afe` Running la mayor parte del intervalo **sin intentos de reset** (sin progreso) | Running con intentos `AfeBusy` normales, o no Running |
| **C** | Blocked en cola, semáforo o mutex (objeto identificado) | Bloqueos solo en grupos de eventos o ausentes |
| **D** | Blocked en grupo de eventos, notificación o delay sin despertar | Despertares a su timeout (10 ms) |

## 6. Validación offline

- **`test_diag_2k6`, 10 tests:**
  - el modelo del anillo de producción en C++ con ASan/UBSan: no graba sin armar, guarda la historia
    previa, el post-roll es exacto, queda inmutable al congelarse, Rearm, y solo admite un disparo;
  - el analizador con volcados sintéticos en el formato exacto del dispositivo: **cada hipótesis
    da su resultado** (A-PI, A, B, C, D), sin disparo, y con vuelta de los timestamps de 32 bits;
  - contratos:
    - Kconfig con default `n`;
    - la variante es exactamente 2K.5 + `DIAG_2K6`;
    - la inyección de hooks solo existe con la opción activa;
    - todas las sondas están dentro de `#if`;
    - hooks y helpers en `IRAM_ATTR`, anillo y agregados en `DRAM_ATTR`;
    - sin logs, asignaciones ni `xTaskGetCurrentTaskHandle` en los hooks;
    - sin cambios de prioridad, afinidad ni pila (la pila de `audio_afe` sigue en PSRAM).
- **Suite completa:** **339 tests OK y 5 omitidos** (`host-full.log`).
- **Compilaciones:**

| Build | SHA-256 | Comparación |
|---|---|---|
| **S3 2K.6-diag** | `192470a1…8279` (2 641 024 B) | Recompilación: solo metadatos. Hooks en IRAM auditados en el binario (`hook-audit.txt`) |
| S3 con la opción OFF | `e36f7472…` | Frente a 2K.5 instalada (`4558d97c…`): solo 5 constantes de línea y metadatos. Diff de símbolos vacío; sdkconfig idéntico |
| C3 / P4 | `46e56d97…` / `b64504d9…` | Frente a 2K.5: solo constantes de línea. Diff de símbolos vacío; sin opciones 2K.6 |

- **sdkconfig del diagnóstico frente a 2K.5:** solo `DIAG_2K6=y`, `RING_EVENTS=768`,
  `TRIGGER_MS=150` y `MAX_DUMPS=3`. Bootloader, particiones, assets y dependencias idénticos.
- `finalize.py`: `verified` (integridad de todas las fases, físicas 2K.1–2K.5, Waveshare y
  SPuCAssistant), índice con 18 entradas.

## 7. Experimento alternativo: pila de `audio_afe` en RAM interna (solo estudio)

- **Tamaño:** `kProcessingTaskStackSize` = 4 096 B. En 2F se midieron 1 868 B libres (unos 2,2 KB
  usados). Se mantendría el tamaño, con un margen > 1,8 KB.
- **SRAM:** 2K.5 en Idle tiene 137,3 KB libres y un mínimo histórico de 33,5 KB. +4 KB deja el
  mínimo en ~29,4 KB; combinado con el diagnóstico 2K.6, en ~20 KB (no recomendable a la vez).
  `SPIRAM_MALLOC_RESERVE_INTERNAL` = 100 KB reserva interna para DMA y otros.
- **FreeRTOS/IDF:** `xTaskCreateStatic` acepta una pila interna sin restricciones adicionales.
  Una pila interna además elimina la restricción de las pilas en PSRAM con la caché deshabilitada.
  La TCB ya es interna.
- **Otras tareas:** ninguna; cuesta 4 KB del heap interno. El cambio sería una sola línea:
  `heap_caps_malloc(kProcessingTaskStackSize, MALLOC_CAP_SPIRAM)` →
  `MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT`.
- **Variante A/B:** `CONFIG_SPUC_AFE_STACK_INTERNAL` (default `n`) sobre 2K.5, con ese único
  cambio; contratos que comprueben que solo cambia esa línea; compilación OFF ≡ 2K.5.
- **Valor diagnóstico:** solo discrimina B. **Según la hipótesis 1, no cambiaría nada**, porque la
  fijación por FPU al núcleo 1 y la herencia de prioridad seguirían igual. Conviene ejecutarlo
  después del diagnóstico 2K.6 y solo si este apunta a B. **No implementado.**

## 8. Plan físico mínimo (requiere autorización nueva)

1. Instalar `192470a1…` con el procedimiento de 2K.5: preflight, una sola escritura en `0x20000` y
   regiones protegidas idénticas.
2. Arranque: comprobar `D2K6 ring=768 … armed` y la tabla de tareas, en particular la afinidad real
   de `audio_afe` (se espera 1) y la prioridad base de `taskLVGL` (1).
3. Guion (unos 20 min):
   - conversación con **respuestas largas** (subtítulos que se desplazan, lo que provoca
     refrescos > 200 ms);
   - **8–10 cierres por despedida**, que es la situación de 2023,5 s;
   - parar en cuanto haya **un volcado** (`D2K6: dump end`) con disparo ≥ 150 ms, o al menos 3.
4. Analizar con `scripts/d2k6_analyze.py uart.log`. Lo concluyente es:
   - el resultado y el reparto de estados de `audio_afe`;
   - quién ocupó su núcleo y con qué prioridad efectiva;
   - el `Inherit`/`Disinherit` de LVGL con `uxMutexesHeld`;
   - el `TakeFailed` del main.
5. **Criterios de parada:** los de siempre, más `hook_max_ns` > 20 µs o SRAM mínima < 15 KB.
6. **Decisión posterior según el resultado:**
   - A-PI: corregir la interacción entre la espera acotada del main y LVGL (por ejemplo, intentos
     de 0 ticks también en las transiciones), sin tocar prioridades ni afinidades;
   - B: variante A/B de pila interna;
   - C o D: investigar el objeto o la espera identificados.

   Todas requieren otra autorización.

## 9. Conclusiones

**Demostrado (código y datos ya capturados):**
- `audio_afe` está fijada al núcleo de LVGL por la fijación automática por FPU (observada en 2F y
  explicada por `portasm.S`);
- la tarea principal agotó dos esperas acotadas sobre `lvgl_mux` justo al empezar el refresco del
  episodio;
- FreeRTOS solo deshace la herencia tras un timeout si el dueño tiene un único mutex;
- la espera del flush es activa y dura todo el refresco por el SPI a 1 MHz;
- en el episodio, `kAfeActive` estuvo inactivo < 1 ms, sin fetch ni manejo de voz largos.

**Probable:** hipótesis 1 (A-PI).

**Pendiente:**
- la confirmación en campo: prioridad efectiva de `taskLVGL` y estado de `audio_afe` durante la
  parada;
- el «segundo mutex», si existe;
- el HWM real de `taskLVGL`;
- descartar B con datos.

El artefacto diagnóstico está preparado, pero **no instalado**.
