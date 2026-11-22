# Fase 2K.6c — Assert de FreeRTOS SMP en 2K.6b y diagnóstico por etapas (offline)

Placa SPuC ESP32-S3 N16R8 dual-mic. La placa **sigue con 2K.6b-diag** (`e864de8a…`) y las pruebas
físicas de 2K.6b quedan suspendidas definitivamente. En esta fase no se ha instalado nada ni se
ha abierto UART, flash, OTA, NVS ni reset.

Hechos observados, hipótesis y limitaciones van separados. **No se asigna ninguna causa: no hay
evidencia concreta suficiente.**

## 1. Evidencias conservadas

`tmp/phase2k6c-evidence/2k6b-incident/manifest.json` recoge el SHA-256 de 21 ficheros. No se ha
modificado ningún artefacto archivado.

- **Binarios y compilación:** ELF (`89cef7d9…`), binario (`e864de8a…`), mapa, sdkconfig e índice
  de 2K.6b; logs de compilación y auditoría de hooks.
- **Sesión física:** UART raw y decodificado, eventos, resumen, `session-record.json`, preflight y
  post-escritura.
- **Panic:** `panic-original.txt` (verbatim) y `panic-decoded.txt` (decodificado con el ELF
  exacto).
- **Fuentes:** `2k6b-sources.tar`, las fuentes exactas de 2K.6b. Sus fechas de modificación son
  anteriores al ELF archivado.
- **Entorno:** ESP-IDF `90f35139` (rama release/v6.0), FreeRTOS V10.5.1 (IDF SMP); estado del
  worktree (`worktree.diff`, `head.txt`).

## 2. El assert y el punto exacto del kernel

**Hechos observados:**

- `assert failed: prvSelectHighestPriorityTaskSMP tasks.c:3642 (xTaskScheduled == 1)`.
- Pila de llamadas: `vTaskSwitchContext` (tasks.c:3709) ← `_frxt_dispatch` (portasm.S:451) ←
  `_frxt_int_exit` (portasm.S:246). Es un cambio de contexto al salir de una interrupción; el resto
  de la traza está marcado `CORRUPTED`.
- La instrucción interrumpida (`Saved PC 0x4218cfd3`) es `mul_rvf_rsf_rvf_728` (esp-sr, TIE728).
- La pila estaba en PSRAM (SP `0x3c5fd990`), así que la tarea era `audio_afe` o `afe_ingress`. No
  se sabe en qué núcleo ocurrió.
- El siguiente arranque fue `RTC_SW_CPU_RST`.
- Contexto: Speaking, 4,6 s después de Listening → Speaking. Sin ningún volcado; `hook_max_ns`
  ≤ 6,7 µs; SRAM mínima 33 468 B; HWM de pila normales; sin aviso del canario de pila
  (`CHECK_STACKOVERFLOW_CANARY=y`).

**Qué exige el kernel.** `prvSelectHighestPriorityTaskSMP` (tasks.c:3557–3643) recorre las listas
de tareas listas desde `uxTopReadyPriority` hasta 0, ya con el kernel lock tomado. Descarta una
tarea si se está ejecutando en el **otro** núcleo o si su afinidad no es compatible; la tarea
actual de este núcleo sí es elegible. La tarea IDLE de cada núcleo está fijada a él, tiene
prioridad 0 y debería estar siempre lista, porque los listos siguen en su lista mientras se
ejecutan. Por tanto, el assert solo puede darse si:

1. la IDLE de ese núcleo no está en ninguna lista de listos (se ha bloqueado, suspendido o
   retrasado), o
2. las listas o `pxCurrentTCBs` están incoherentes.

Espressif lo explica así en
[esp-idf#13328](https://github.com/espressif/esp-idf/issues/13328): la causa típica es un hook de
IDLE que hace una llamada bloqueante. También hay casos sin causa identificada, incluido uno en
ESP-IDF v5.5.4 con todas las tareas en reposo.

**Clasificación de mecanismos posibles** (ninguno demostrado):

| Mecanismo | Compatibilidad con lo observado | Evidencia a favor | En contra |
|---|---|---|---|
| IDLE bloqueada (hook de IDLE, borrado de tareas con TLS o locks) | encaja con el invariante | `TLSP_DELETION_CALLBACKS=y`; existen tareas temporales (`encode_wake_word` estática, borrada a 529,1 s) | no usamos hooks de IDLE; el borrado fue 13 s antes |
| Corrupción de memoria (listas, TCB o `pxCurrentTCBs`) | posible; la traza está `CORRUPTED` | ninguna directa | canario sin aviso; HWM con margen; sin escrituras fuera de rango en el código diag (revisado) |
| Uso indebido de la API o reentrada desde un hook | posible en teoría | ninguna | los hooks no llaman a la API de FreeRTOS ni modifican estado del kernel (§3) |
| Carrera entre núcleos | posible | traza al salir de una interrupción con el otro núcleo activo | ninguna evidencia concreta |
| Condición preexistente que la instrumentación hace más probable (tiempos, más secciones críticas, distribución de DRAM +12,5 KB) | posible | 2K.6b añade tiempo dentro del kernel lock y desplaza `.data`/`.bss` | 2K.5 (2696 s) y 2K.6 (805 s) no lo mostraron, pero con un solo evento no se puede estimar una tasa |

## 3. Auditoría de hooks

**Contexto común.** Todas las macros se expanden dentro de `tasks.c`, `queue.c` o
`event_groups.c`. Se ejecutan con `xKernelLock` o el lock de la cola tomado y las interrupciones
enmascaradas (`portENTER_CRITICAL` en SMP). Los hooks:

- solo leen `pxCurrentTCBs`, el TCB pasado por parámetro y `uxMutexesHeld`;
- escriben solo datos propios en DRAM interna;
- toman un único spinlock propio (`portENTER_CRITICAL_SAFE`, válido en tarea, ISR y anidado);
- usan atómicos de 32 bits (`__atomic_*` en IRAM) y `esp_timer_get_time` (IRAM);
- no llaman a la API de FreeRTOS, no bloquean y no reservan memoria.

**Orden de locks:** el lock del kernel puede preceder al del diagnóstico, nunca al revés. Ningún
camino toma el lock del kernel mientras tiene el del diagnóstico; ahora está comprobado con
ThreadSanitizer (§5).

Estar en IRAM no se ha tomado como prueba de seguridad.

**Hooks añadidos en 2K.6b** (puntos de llamada reales en el binario 2K.6b):

| Macro | Punto del kernel | Lock / ISR | ¿Se ejecuta en esta aplicación? | Riesgo identificado |
|---|---|---|---|---|
| `traceTASK_SUSPEND` | `vTaskSuspend`, con el kernel lock, antes de mover la tarea | tarea | solo en la salida de `IngressTask` (apagado del motor) y en rutas de IDF de borrado con caps sin llamadores directos | ninguno concreto; en la sesión no hubo apagado del motor |
| `traceTASK_RESUME` | `vTaskResume` | tarea | **no enlazado**: 0 llamadores | ninguno (código muerto) |
| `traceTASK_RESUME_FROM_ISR` | `xTaskResumeFromISR`, con `prvENTER_CRITICAL_OR_MASK_ISR` | ISR | **no enlazado**: 0 llamadores | ninguno (código muerto) |
| `traceBLOCKING_ON_QUEUE_SEND` | `xQueueGenericSend` (queue.c:1096), con el lock de la cola, antes de `vTaskPlaceOnEventList` | tarea | solo si un emisor se bloquea con la cola llena; si la tarea no se rastrea, vuelve tras `IdOf` | ninguno concreto |
| `traceBLOCKING_ON_QUEUE_PEEK` | `xQueuePeek` | tarea | **no enlazado** | ninguno (código muerto) |
| `traceTASK_DELAY_UNTIL` | `xTaskDelayUntil` (no enlazado) y `vTaskPlaceOnEventListRestricted` (tasks.c:3852), con el kernel lock y el de la cola | tarea | solo desde `Tmr Svc`, que no se rastrea: vuelve tras `IdOf` | ninguno concreto |

**Hooks heredados de 2K.6** (`switch_in`, `ready`, `block` de recepción, grupo de eventos, retardo
y notificación, `inherit`, `disinherit`, `take_failed`): mismo contexto y mismas propiedades. En
2K.6b sus cuerpos cambiaron. Añaden un filtro, escritura de `core_occupant` y `afe_core` en DRAM, y
el estado `recording` en lugar de `armed`; nada toca el kernel.

**Sondas en contexto de tarea de 2K.6b:**

- `AfeRequest` llama a `eTaskGetState`. Es una API pública que toma el kernel lock, se llama desde
  `ResetInputSession` en contexto de tarea y sin spinlock propio tomado (revisado).
- `OnDeviceState` está en el listener de `TransitionTo()`.
- `AfeServed` y la sección crítica `ctx_lock` se ejecutan sin llamar a la API de FreeRTOS dentro.
- Ninguna se ejecuta en un hook ni en IDLE.

**Conclusión:** no se ha encontrado ningún hook ni sonda con un defecto concreto que explique el
assert. Los seis hooks nuevos tienen tres puntos de llamada vivos y, en la práctica, o no se
ejecutan o vuelven enseguida.

**No se descarta:**

- un efecto indirecto: más tiempo dentro del kernel lock o una distribución de memoria distinta
  que destape un fallo latente;
- un fallo ajeno al diagnóstico.

## 4. 2K.6c: cambios

- **Etapa 1** — `spuc-s3-n16r8-dualmic-st7789-2k6c-diag` = 2K.5 + `CONFIG_SPUC_DIAG_2K6=y`:
  - **ningún hook del kernel**: FreeRTOS se compila sin `-include`;
  - las 25 funciones del planificador comparadas son idénticas instrucción a instrucción a las de
    2K.5 (`kernel-disasm-compare.txt`).
- **Etapa 2** — `spuc-s3-n16r8-dualmic-st7789-2k6c-sched-diag` = etapa 1 +
  `CONFIG_SPUC_DIAG_2K6_KERNEL_HOOKS=y`:
  - exactamente el conjunto de hooks de 2K.6, con puntos de llamada idénticos a 2K.6 en las 25
    funciones;
  - de 2K.6b difiere justo en `vTaskSuspend`, `xQueueGenericSend` y
    `vTaskPlaceOnEventListRestricted`.
- **Eliminados del código:** los seis hooks de 2K.6b y `spuc_k6_suspend`.
- **Se conserva de 2K.6b:**
  - volcado exactamente una vez (ARMED → POSTROLL → FROZEN → DUMPING → DONE → ARMED/EXHAUSTED);
  - filtro de origen `close`;
  - presupuesto de 3 capturas;
  - ancla fuera del anillo;
  - anillo de 1024 eventos con post-roll de 120 ms o 192 eventos;
  - volcado tras 2 s en Idle a 40 líneas/s como máximo;
  - D2K2, `lvrefr` y los límites de refresco y de espera de flush de LVGL;
  - líneas `sched` y `sched2`.
- **Nuevo:**
  - `Recorder<Capture, Lock>`: el único código que toma el lock del diagnóstico. Es el mismo en el
    dispositivo (portMUX) y en las pruebas de host.
  - Marcadores de tramo de código de `audio_afe`:
    - entrada y salida de la espera de `kAfeActive`;
    - entrada y salida de la espera de créditos `kFetchWake`, que en 2K.6 era el único punto de
      espera sin instrumentar;
    - entrada y salida del `fetch` del fabricante.

    Dicen **dónde** está `audio_afe` en su bucle, no su estado de planificación.
- **Analizador:**
  - Con `kernel=0`, todos los estados de planificación son Unknown. El resultado es el tramo de
    código dominante (`region:fetch`, `region:credit-wait`, `region:active-wait`, `region:loop` o
    `region:mixed`) con clase `sched-unknown`.
  - El estado del ancla (`eTaskGetState`) se informa pero **no se propaga** sin eventos del kernel.
  - En los dos modos se informa del último marcador de `audio_afe`, de los refrescos LVGL que se
    solapan con el bloqueo y de los reintentos con el lock de entrada ocupado.

## 5. Cobertura que se pierde

- **Etapa 1 (sin hooks):** no se puede distinguir Running/Ready/Blocked/Suspended de
  `audio_afe`; por diseño, queda como Unknown. Tampoco se ve qué tarea ocupa su núcleo, la
  prioridad heredada de `taskLVGL`, los intentos de toma fallidos ni el desbloqueo.
  - Por tanto, A-PI, A y B no se pueden confirmar ni descartar.
  - Sí se puede saber si el bloqueo ocurre dentro del `fetch` del fabricante, en la espera de
    créditos (`kFetchWake`, hipótesis D) o fuera de las esperas. También se puede correlacionar
    con los refrescos LVGL, los `busy` del lock de entrada y el ancla.
- **Etapa 2 (hooks de 2K.6):** se pierde respecto a 2K.6b la suspensión y reanudación explícitas
  y el bloqueo en envío o lectura sin extraer de cola. Esos puntos no se ejecutaban o no afectaban
  a las tareas rastreadas. El analizador vuelve a deducir el estado Suspended solo de la ausencia
  de resume, y en este firmware no se espera ese estado.

## 6. Pruebas offline

- **`test_diag_2k6.py`: 21 OK.**
  - Modelo C++ con ASan/UBSan: fases, ejecución única, post-roll por tiempo con vuelta de 32 bits,
    regresión de los volcados repetidos de 553/584/609 s, orígenes (incluida la secuencia de
    2023,4 s), filtros.
  - **Intercalados adversos:** disparos en POSTROLL, FROZEN y DUMPING; `Advance` y `EndDump` fuera
    de fase; saturación con 100 000 sobreescrituras; agotamiento del presupuesto.
  - **Arranque:** sondas antes de `Arm`; `DumpIfFrozen` repetido 1000 veces tras agotarse.
  - **Concurrencia (ThreadSanitizer, `detect_deadlocks=1`):**
    - escenario: dos hilos "núcleo" con un kernel lock emulado alrededor de cada hook, un hilo de
      tarea que también dispara, un hilo "ISR" y el volcador;
    - resultado: 3 capturas distintas, cada una impresa una vez; anillo inmutable durante la
      impresión; nada grabado en EXHAUSTED; sin carreras ni inversiones de orden de locks;
    - variante con spinlock bajo ASan/UBSan;
    - **comprobado por mutación:** quitar el lock de `BeginDump` lo detecta TSan como data race.
  - **Analizador:** etapa 1 sin estados inventados; las tres aperturas reales de 2K.6 siguen
    clasificándose como espera interna.
  - **Contratos:**
    - exactamente el conjunto de macros de 2K.6, ninguno de 2K.6b;
    - hooks inyectados solo con `KERNEL_HOOKS`;
    - todos los marcadores bajo la bandera;
    - variantes;
    - IRAM y DRAM.
- **Suite completa en host:** 350 OK, 5 omitidos por entorno.
- **Límite:** los contextos ISR, el anidamiento real de portMUX dentro del kernel y la carrera
  entre núcleos físicos no se pueden reproducir en host. Para eso valen la auditoría estática
  (§3) y la comparación del desensamblado.
- **S3:**

  | Build | Resultado |
  |---|---|
  | OFF | idéntico a 2K.5 salvo constantes de línea y metadatos; símbolos y sdkconfig idénticos |
  | Etapa 1 | reproducible tras `touch`; sin `spuc_k6_*`; planificador idéntico a 2K.5 |
  | Etapa 2 | rehecha tras cambiar de configuración, difiere solo en el descriptor de la app; planificador idéntico a 2K.6; callees de los hooks en IRAM y datos en DRAM |

  Las tres sin avisos de compilación.
- **C3 y P4:** solo constantes de línea frente a 2K.5; símbolos idénticos.
- **Tamaños frente a 2K.5:**

  | Sección | Etapa 1 | Etapa 2 |
  |---|---|---|
  | `.dram0.data` | +12 504 | +12 504 |
  | `.dram0.bss` | +200 | +200 |
  | IRAM | +0,26 KB | +1,0 KB |

  La distribución de `.data` y `.bss` es la misma que en 2K.6b.

## 7. Artefactos (no instalados)

| | Etapa 1 `2k6c-diag` | Etapa 2 `2k6c-sched-diag` |
|---|---|---|
| SHA-256 | `3c9cac3c50f02da1dfeb0e42bf5910f05943497318055637ca33288aa66bf3ca` | `e633e7a2bffbaf8274e4daec8c0734ffdda9ff60ba97798e324acddc929ab4e6` |
| Tamaño | 2 645 120 B | 2 646 224 B |
| Índice | `tmp/phase2k6c-evidence/artifacts-stage1/sha256.json` (22) | `…/artifacts-stage2/sha256.json` (24) |

En ambos, bootloader, particiones, assets, `flash_args` y dependencias son iguales a 2K.5.

## 8. Plan físico por etapas (cada etapa con su autorización)

0. **Línea base (recomendado antes de nada).** Volver a 2K.5 y hacer una sesión de 30–45 min con
   el mismo uso. Si el assert aparece con 2K.5, es preexistente y el diagnóstico queda descartado
   como causa.
1. **Etapa 1 `2k6c-diag`.** 45–60 min y al menos 8 cierres desde Speaking.
   - Parar ante cualquier assert, panic o reinicio.
   - Si el assert reaparece **sin ningún hook del kernel**, la causa no está en ellos: queda entre
     un fallo preexistente, las sondas de tarea o la distribución de memoria.
   - Resultado útil: tramo de código de `audio_afe` durante los cierres lentos.
2. **Etapa 2 `2k6c-sched-diag`.** Solo si la etapa 1 (y la 0) han ido sin fallos, con la misma
   duración.
   - Si el assert aparece solo aquí, los hooks de 2K.6 pasan a ser los sospechosos principales y
     se pararía antes de seguir.
3. **Cualquier volcado** se valida como en 2K.6b: una sola vez, origen `close`, ancla ±2 ms,
   cobertura y confianza.

**Criterios de parada en todas las etapas:** assert, panic o reinicio; `hook_max_ns` > 20 µs;
SRAM mínima < 15 KB; volcados repetidos; pérdidas de MMR en Idle.

La incidencia del cierre de 2023,5 s de 2K.5 sigue abierta.
