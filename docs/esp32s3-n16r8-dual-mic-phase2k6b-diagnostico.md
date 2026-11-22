# Fase 2K.6b — Cierre de la sesión 2K.6 y diagnóstico corregido (offline)

Placa SPuC ESP32-S3 N16R8 dual-mic. Continúa
[`esp32s3-n16r8-dual-mic-phase2k6-diagnostico.md`](esp32s3-n16r8-dual-mic-phase2k6-diagnostico.md).
La placa sigue con **2K.6-diag** (`192470a1…`). En esta fase no se ha instalado, reiniciado ni
escrito nada en el dispositivo.

## 1. Cierre de la sesión física 2K.6

- **Captura:** 804,9 s con un solo arranque, cerrada de forma ordenada a petición del usuario
  (`stopped_by_user_2k6_redump_bug`). El puerto quedó libre (`fuser` = 1) y no hubo reset.
- **Registro:** `tmp/phase2k6-physical/session-record.json`, con los SHA-256 del log, del raw, de
  los eventos, del resumen y de la instalación.
- **Disparos consumidos (los 3 del presupuesto), ninguno del caso buscado:**

  | Volcado | Episodio | Latencia del reset |
  |---|---|---|
  | 127,2 s | apertura por palabra de activación (Alexa) | 442 ms |
  | 485,3 s | Connecting → Idle por `Failed to receive server hello` | 10,02 s |
  | 535,9 s | apertura por palabra de activación | 379 ms |

- **Repetición del volcado:** el tercer anillo se volvió a imprimir desde 553,2 s, y después en
  584,2, 609,7, 629,3 … 798,3 s, con el mismo `overwritten=43380`: 12 repeticiones, la última
  cortada al cerrar la captura. **Los datos posteriores a 553,2 s están potencialmente perturbados**
  (unas 40–50 líneas/s continuas por el UART) y no se usan en ninguna conclusión.
- **Otra anomalía, anterior a la repetición:** entre 499 y 507 s, con el dispositivo en Idle, RX
  `drop` pasó de 2 a 17, `rx_ovf` de 2 a 17 y una lectura I2S tardó 200,9 ms. Además, la ingesta
  tuvo un hueco de feed de 235 ms a 499,08 s.
  - Coincide con el final del segundo volcado (499,29 s) y con la reconexión MQTT/TLS fallida
    (`mqtt` 52 ‰ de CPU; `MQTT connect failed` a 509,9 s).
  - **No está atribuido:** puede ser la salida del volcado o la reconexión. En esa ventana no hubo
    pérdidas de MMR (`drop=0`). Al cerrar, RX acumulaba `drop=19`.
- **Contadores finales:**
  - MMR: `accepted=76922 drop=0`;
  - AFE fetch: `timeouts=0 errors=0`;
  - SRAM libre 126 163 B, mínimo 33 500 B;
  - `hook_max_ns` ≤ 5,2 µs durante toda la sesión;
  - pila libre mínima (HWM): `audio_afe` 1676 B, `afe_ingress` 1836 B, `taskLVGL` 2452 B, `main` 5816 B.
- **Lado servidor (no del dispositivo):**
  - 415,1–430,7 s: el audio dejó de llegar a mitad de frase y después llegó el `goodbye` del
    servidor;
  - 475–535 s: el servidor no respondió al `hello` (aviso X), cerró la conexión TLS (FIN) y el
    reintento falló;
  - pérdidas de paquetes UDP de bajada a 172,7, 204,6, 244,6, 397,3–398,5 s (17 paquetes) y
    411,3 s.

## 2. A — Máquina de estados de los volcados

- **Causa del fallo de 2K.6:** al agotar el presupuesto, `DumperTask` ponía `armed=false`, pero el
  anillo seguía `Frozen()`, así que el bucle lo volvía a imprimir indefinidamente. El estado del
  anillo y el del volcado eran el mismo flag.
- **2K.6b** separa ambos (`main/audio/diag_2k6.h`):
  - `Ring<N>` es solo almacenamiento circular (`Push`, `Clear`), sin noción de armado.
  - `Capture<N, PostEvents, PostUs>` tiene una máquina de estados explícita:

    ```
    OFF -Arm-> ARMED -Trigger-> POSTROLL -(192 eventos o 120 ms)-> FROZEN
    FROZEN -BeginDump-> DUMPING -EndDump-> DONE -Advance-> ARMED (anillo vaciado)
                                                         \-> EXHAUSTED (terminal)
    ```

- **Garantías:**
  - Solo se graba en ARMED/POSTROLL. En FROZEN, DUMPING y DONE el anillo es inmutable.
  - `BeginDump()` solo tiene éxito desde FROZEN, así que cada captura se vuelca exactamente una vez.
  - De EXHAUSTED no se sale nunca. `DumperTask` solo registra una vez
    `budget exhausted: recording off`.
- **Prueba de regresión** (`FieldRegressionNoRedump`): reproduce los disparos de la sesión (126,9,
  485,0 y 535,6 s) y sondea cada 100 ms hasta 805 s, con volcados de unos 15 s.
  - Exige exactamente 3 volcados, ninguno después de 553 s, y el estado final EXHAUSTED sin
    grabación.
  - Comprobado por mutación: si se reintroduce el comportamiento antiguo (quedar FROZEN tras el
    último volcado), la prueba falla en `begins == 3`.

## 3. B — Filtro de disparos por origen

- **Cuándo se decide el origen:** en el momento de la petición (`AfeRequest`, en contexto de tarea),
  nunca con el estado que se observa cuando la petición se atiende.
- **Datos que usa:**
  - la tarea que pide el reset. Si es la propia `audio_afe`, el origen es `afe` (la detección de la
    palabra de activación llama a `UpdateActiveState()` desde `audio_afe`);
  - el contexto de sesión (`SessionContext`), alimentado por las transiciones de estado desde el
    listener de `Application`, que se ejecuta dentro de `TransitionTo()`.
- **Orígenes:**

  | Origen | Transiciones | ¿Puede disparar? |
  |---|---|---|
  | `close` | Speaking → Listening o Speaking → Idle; se mantiene con el Listening → Idle inmediato de un goodbye (episodio 2K.5 de 2023,4 s) y durante el drenaje diferido de la reproducción; caduca a los 5 s o con cualquier otra transición | sí |
  | `open` | → Connecting, Idle/Connecting → Listening, Connecting → Idle (expiración del `server hello`) | no |
  | `speak` | Listening → Speaking | no |
  | `afe` | petición hecha por `audio_afe` (palabra de activación) | no |
  | `other` | resto (arranque, notificaciones…) | no |

- **Disparo:** `ShouldTrigger()` exige que la petición **más antigua** del reset coalescido sea
  `close` y que la latencia supere el umbral (150 ms). Se mide desde la más antigua, como en
  `diag2k2::Pending`.
- **Ancla:** se guarda fuera del anillo, con el instante, el origen, el estado de `audio_afe` según
  `eTaskGetState`, quién ocupaba su núcleo, su prioridad y la máscara de orígenes coalescidos. Si
  no coincide con la latencia de D2K2 (±2 ms), se invalida y se cuenta en `amis`.
- **Con este filtro**, los tres disparos de 2K.6 habrían sido rechazados: `afe`, `open` y `afe`.
- **Cada 5 s** se informa por origen del número de peticiones y de resets tardíos: línea `sched2`,
  campos `req=` y `late=`.

## 4. C — Cobertura temporal

- **Tasa medida en los tres volcados de 2K.6:** 1285–2134 eventos/s, dominada por los cambios de
  tarea del núcleo 0 (wifi, esp_timer, IDLE0, tareas sin seguimiento) y por la herencia de
  prioridad de mutex internos de wifi/lwip. Con 768 eventos, el anillo cubría solo 360–600 ms.
- **Filtro selectivo** (`KeepSwitch`/`KeepInherit`):
  - los cambios de tarea se guardan siempre para las tareas de interés (`audio_afe`, `afe_ingress`,
    `taskLVGL`, `main`, `audio_input`, `audio_output`, `opus_codec`), y para cualquier tarea en el
    núcleo donde corrió `audio_afe` por última vez (su ocupación de CPU es lo que necesitan A y
    A-PI);
  - la herencia de prioridad solo se guarda si el poseedor es una tarea de interés.
  - Aplicado a los volcados reales, la tasa baja a **680–745 eventos/s**.
- **Tamaño:** 1024 eventos (12 KB; rango Kconfig 256–1536).
  - Post-trigger: 192 eventos o 120 ms, lo que llegue antes.
  - Pre-trigger: al menos 832 eventos, unos 1,1 s a 745 eventos/s.
  - Se mantienen 600 ms útiles mientras la tasa filtrada no supere unos 1390 eventos/s. La línea
    `sched` informa de `stored` por ventana para comprobarlo en campo.
  - Si aun así el inicio cae fuera del anillo, el ancla conserva el estado en la petición.
- **Volcado de menor perturbación:**
  - solo con el dispositivo en Idle durante al menos 2 s;
  - como máximo 4 líneas cada 100 ms (40 líneas/s, frente a 80 en 2K.6);
  - unos 27 s por captura;
  - ninguna escritura al UART mientras hay conversación.
- **Memoria y coste** (frente a 2K.5 `4558d97c…`):

  | Sección | 2K.5 | 2K.6 | 2K.6b | Δ 2K.6b − 2K.5 | Δ 2K.6b − 2K.6 |
  |---|---|---|---|---|---|
  | `.dram0.data` | 40 358 | 49 718 | 52 862 | +12 504 | +3 144 |
  | `.dram0.bss` | 41 304 | 41 448 | 41 504 | +200 | +56 |
  | `.iram0.text` (+`_end`) | 77 052 | 78 076 | 78 076 | +1 024 | 0 |
  | `.flash.text` | 1 799 504 | 1 802 488 | 1 803 728 | +4 224 | +1 240 |

  - La captura ocupa 12 320 B de DRAM interna.
  - En la sesión 2K.6, el mínimo de SRAM fue 33 500 B, igual que en 2K.5 aunque el anillo ocupaba
    9,2 KB. Con 2K.6b se esperan como mucho 3,2 KB menos, unos 30 KB, lejos del criterio de
    parada (15 KB). No está medido en el dispositivo.
  - Imagen: 2 646 048 B en `ota_0` (0x3f0000).
- **Coste de los hooks:** mismo camino que 2K.6 más el filtro, que solo es una comparación. En la
  sesión, `hook_max_ns` fue ≤ 5,2 µs. El camino de 2K.6b no se ha medido en el dispositivo.

## 5. D — Analizador (`scripts/d2k6_analyze.py`)

- **Estados de `audio_afe`.** Ninguno se deduce solo de que falten eventos o de que haya un reset
  pendiente:
  - **running:** ha entrado en un núcleo y no ha salido.
  - **ready:** expulsada (otra tarea entra en su núcleo sin que ella se haya bloqueado o
    suspendido), o reencolada por un cambio de prioridad estando ya lista (Ready junto a una
    herencia o desherencia de `audio_afe`).
  - **blocked:S:** se ha registrado su punto de bloqueo: cola (recepción, envío o lectura sin
    extraer; incluye mutex), grupo de eventos, retardo o notificación.
  - **blocked:inferred:** se infiere de un Ready posterior que no es ni un resume ni un
    reencolado. El kernel solo pasa una tarea bloqueada a lista de listos al desbloquearla. El
    sitio de espera es desconocido.
  - **suspended:** `vTaskSuspend` explícito, o un Ready precedido de resume.
  - **unknown:** nada registrado lo decide todavía. En los volcados 2K.6b, el ancla decide el
    estado desde el instante de la petición.
- **Cobertura:** el tiempo del bloqueo anterior al primer evento del anillo cuenta como
  `uncovered` y queda fuera de los porcentajes. Se informa la cobertura y una confianza:
  - alta: cobertura ≥ 0,8 y menos del 10 % unknown;
  - media: cobertura ≥ 0,5 y menos del 30 % unknown;
  - baja: el resto.
- **Resultados posibles:**
  - CPU starvation: `A-PI`, `A`, `A-anomaly`;
  - espera interna: `C`, `D`, `wait`;
  - `B`: en ejecución sin avanzar;
  - también `suspended`, `unknown` o `mixed`.
  - Los volcados repetidos byte a byte, completos o parciales, se marcan `duplicate`.
- **Las tres aperturas de la sesión 2K.6** (fixture `scripts/tests/fixtures/d2k6_session_opens.log`,
  líneas D2K6 literales):

  | Captura | Bloqueo | Cobertura | Resultado | Clase | Confianza |
  |---|---|---|---|---|---|
  | 127 s, palabra de activación | 442 ms | 0,73 | `wait` (99,9 % blocked:inferred) | espera interna | media |
  | 485 s, `server hello` | 10,02 s | 0,057 | `wait` (100 %) | espera interna | baja |
  | 536 s, palabra de activación | 379 ms | 0,92 | `wait` (99,9 %) | espera interna | alta |

  - En las tres, `audio_afe` no estuvo lista sin CPU (ready < 0,1 %).
  - `taskLVGL` no tuvo prioridad heredada (`lvgl_prio_max=1`).
  - Siempre la despertó una tarea del núcleo 0 justo tras la petición.
  - **No hubo falta de CPU.** El sitio de la espera no está registrado: el bloqueo es anterior al
    anillo.
  - La captura de 485 s solo cubre el 5,7 %: la conclusión vale para ese tramo, no para los 10 s.
- El analizador anterior daba "mixed / 99,9 % unknown" para la primera.

## 6. E — Verificación

- **Variante:** `spuc-s3-n16r8-dualmic-st7789-2k6b-diag` = 2K.5 + `CONFIG_SPUC_DIAG_2K6=y`. Sustituye
  a `-2k6-diag`; el binario 2K.6 sigue archivado. No hay cambios funcionales de audio, LVGL, SPI,
  prioridades, afinidades ni pilas.
- **Sondas nuevas** (todas bajo `#if CONFIG_SPUC_DIAG_2K6`):
  - listener de estados de `Application`;
  - hooks `traceTASK_SUSPEND`, `traceTASK_RESUME`, `traceTASK_RESUME_FROM_ISR`,
    `traceBLOCKING_ON_QUEUE_SEND`, `traceBLOCKING_ON_QUEUE_PEEK` y `traceTASK_DELAY_UNTIL`;
  - segunda línea de informe (`sched2`). La línea `sched` de 2K.6 pasaba de 400 caracteres y
    perdía el campo `dma`.
- **Pruebas en host:**
  - `test_diag_2k6.py`: 18 OK, incluido el modelo C++ con ASan y UBSan;
  - suite completa: 347 OK, 5 omitidas por entorno (cJSON, numpy, OpenSSL);
  - `test_diag_2k2.test_close_stalls_are_attributed` falló una vez mientras compilaba en paralelo.
    Aislado pasó 3/3; es una prueba de temporización y no compila código 2K.6.
- **S3 2K.6b-diag:** `e864de8aa72d11c9618f0190c41bf6b23b3465533a07cbddd7094248a26a204c`,
  2 646 048 B.
  - Recompilación tras `touch`: idéntica byte a byte.
  - 0 avisos de compilación (se corrigió uno nuevo de `-Wextra`).
- **OFF ≡ 2K.5:** mismo tamaño (2 626 992 B). Solo difieren constantes de línea y metadatos;
  símbolos idénticos; sdkconfig idéntico.
- **C3 y P4:** frente a 2K.5 (`8f40fb9d…`, `c7ecb06c…`), solo constantes de línea; símbolos
  idénticos.
  - C3: `7f462628fb1cb6448947c3ead304c0a0211bd74e68a574f9a44a980eb0138a8d`
  - P4: `c2e56b7b6605a754b73be6661c9a67f3f7cbfba884ae08a767aa21ebc000fc6c`
- **Auditoría de hooks** (`hook-audit.txt`):
  - los 7 hooks y sus funciones auxiliares están en IRAM (0x4037…);
  - solo llaman a `Put`, `IdOf`, `HookCost`, `__atomic_*`, `esp_timer_get_time` y
    `xPortEnterCriticalTimeout`/`vPortExitCritical`/`xPortInIsrContext`, todas en IRAM;
  - la captura, los agregados, el flag y la tabla están en DRAM interna.
- **Comprobaciones de `finalize.py`:**
  - las fases previas y la sesión 2K.6 siguen intactas;
  - bootloader, particiones, assets, `flash_args` y dependencias son iguales a 2K.5;
  - el sdkconfig solo añade `CONFIG_SPUC_DIAG_2K6=y`, `_RING_EVENTS=1024`, `_TRIGGER_MS=150` y
    `_MAX_DUMPS=3`;
  - el índice `tmp/phase2k6b-evidence/artifacts/sha256.json` tiene 21 entradas.

## 7. Límites y plan físico mínimo (requiere autorización)

- **Sin verificar en el dispositivo:**
  - la tasa filtrada durante Speaking (LVGL y opus activos);
  - la cobertura real;
  - el coste de los hooks del camino 2K.6b;
  - la SRAM mínima.
- **Limitación conocida del filtro:** si un cierre se coalesce con una petición anterior de otro
  origen, la más antigua decide y se descarta. Queda contado en `late=`.
- **Plan:**
  1. Instalar 2K.6b una sola vez, con el mismo procedimiento de verificación.
  2. Hacer de 8 a 10 cierres Speaking → Listening o Idle con subtítulos largos, terminando en Idle.
  3. Comprobar la línea `sched` y `sched2` (`stored`, `fill`, `late` de `close`).
  4. Ejecutar `d2k6_analyze.py`.
- **Criterios de parada:** `hook_max_ns` > 20 µs, SRAM mínima < 15 KB, cualquier volcado repetido
  o pérdidas de MMR en Idle.
