# Fase 2K.6d — Disparadores para cierres lentos o con descarte MMR (offline)

Placa SPuC ESP32-S3 N16R8 dual-mic. La placa sigue con **2K.6c etapa 1** (`3c9cac3c…`). Todo es
offline: no hay instalación ni operaciones de Git.

**Motivo.** En la sesión de la etapa 1, el cierre de 837,9 s tardó 138 ms en atenderse el reset,
dejó la cola MMR llena (12/12) y produjo 1 descarte. Quedó fuera del umbral de 150 ms y no se
capturó.

## 1. Viabilidad, comprobada antes de implementar

- **Base de tiempos.** La marca de los logs ESP va unos +168 ms por delante de esp_timer (medido
  en 6 volcados: `now_us` frente a la marca del log). Los tiempos de D2K2 y D2K6 son de esp_timer.
  Por eso el "speaking → listening a 838,069" del log ocurrió en realidad a 837,90, que es
  exactamente la petición del reset. **Solo deben correlacionarse entre sí tiempos de D2K2 y
  D2K6.**
- **Anillo.** No cambia: 1024 eventos, 12 320 B. Con la tasa medida en la etapa 1 (≤ 264
  eventos/s), da unos 3,1 s antes del disparo (832 eventos).
- **Máquina de estados y presupuesto.** No cambian:
  - `Trigger()` solo tiene efecto en ARMED, así que dos causas de disparo en el mismo episodio
    producen una sola captura;
  - FROZEN y DUMPING rechazan disparos hasta el volcado, que se hace en Idle;
  - `Recorder` serializa disparos simultáneos desde `audio_input` y `audio_afe`.
- **Memoria interna:** +32 B frente a 2K.6c etapa 1 (`.data` +16, `.bss` +16). Son el ancla del
  último cierre, el motivo del disparo y los contadores. La IRAM no cambia.
- **Ruta de audio, verificada en el código máquina:**

  | Función | Coste en el camino normal | Cuándo llama al diagnóstico |
  |---|---|---|
  | `AfeAudioEngine::Feed` (`audio_input`) | +1 salto condicional (`beqz` sobre `diag_dropped`) | solo si hay descarte (`feed-drop-branch.txt`) |
  | `IngressTask` | la comprobación `if (diag6_waiting)` por bloque | solo mientras espera un reset o control pendiente |
  | `FeedSynchronous`, `ProcessingTask` | ninguno (idénticas) | — |

- **Sin hooks nuevos y sin tocar el planificador.** Las 25 funciones del planificador de la
  etapa 1 son idénticas a las de 2K.5, y las de la etapa 2 a las de 2K.6; la etapa 1 no tiene
  ningún `spuc_k6_*`.

## 2. Cambios

1. **Disparo por latencia:** `CONFIG_SPUC_DIAG_2K6_TRIGGER_MS` pasa de 150 a **100** por defecto.
   Sigue exigiendo que el origen sea `close`, así que las aperturas (344–356 ms) siguen
   excluidas.
2. **Disparo por descarte MMR** (`CONFIG_SPUC_DIAG_2K6_DROP_TRIGGER=y`). Un descarte dispara si:
   - el reset más antiguo pendiente es de un cierre, o
   - el cierre empezó hace como mucho 2 s (`DropInClose`). El descarte de 2K.6c llegó 3 ms
     después de atender su reset de 138 ms.

   El ancla es la del reset del cierre: el pendiente o el último atendido dentro de la ventana.
   La sonda va en la rama de descarte que ya existía y la decisión se toma en contexto de tarea.
3. **Contexto previo:** el mismo anillo, con unos 3,1 s antes del disparo a la tasa medida. El
   analizador informa `pre_context_us`. El ancla conserva el instante y el estado de la petición
   aunque el anillo se llene.
4. **Marcadores de `audio_afe`:** los de 2K.6c, sin cambios. El estado de planificación sigue
   siendo Unknown.
5. **Presupuesto:** 3 volcados, uno por episodio, tras 2 s en Idle, sin cambios.
6. **Correlación:**
   - **eventos nuevos:** `kMmrDrop` (bloques y profundidad de la cola) y entrada y salida de la
     espera de la ingesta por un reset pendiente (`kIngressWait*`, con duración y motivo);
   - **intervalo analizado:** de la petición (ancla) al primer `served` posterior, para los dos
     disparos. Con disparo por descarte, el `served` puede estar dentro del post-roll; si no está
     en el anillo, se marca `served_in_ring: false`;
   - **datos relativos a la petición:** descartes, esperas de la ingesta, refrescos LVGL,
     reintentos con el lock ocupado y mayor hueco entre marcadores de `audio_afe`;
   - **línea `sched2`:** añade `dtrig` (disparos por descarte) y `cdrop` (descartes atribuidos a
     un cierre).
7. **Pruebas** (§4).

**Variantes:** `spuc-s3-n16r8-dualmic-st7789-2k6d-diag` (etapa 1, sin hooks) y `…-2k6d-sched-diag`
(etapa 2, compilada pero no propuesta para instalar). Sustituyen a las de 2K.6c; sus binarios
siguen archivados.

## 3. Cuánto se habría capturado

Con la sesión real de la etapa 1, los cierres por encima de 100 ms fueron:

| Cierre | Reset |
|---|---|
| 548,4 s | 102 ms |
| 816,7 s | 111 ms |
| 837,9 s | 138 ms, con el descarte |

Los tres habrían consumido justo el presupuesto, y el último es el episodio buscado. Por el
descarte habría disparado igualmente, con independencia del umbral.

**Riesgo:** episodios de 100–140 ms sin descarte pueden agotar el presupuesto antes de que llegue
uno con descarte. Si en campo resulta un problema, la opción es subir el umbral a 120 ms y dejar
el disparo por descarte como red de seguridad. Es solo configuración (Kconfig).

## 4. Pruebas offline

- **`test_diag_2k6.py`: 23 OK**, incluidas:
  - **disparadores:** 138 ms dispara con el umbral de 100 y 99,999 ms no; las aperturas nunca;
  - **ventana de descarte:** dentro y fuera de 2 s; sin contexto de cierre; con una apertura
    pendiente; reloj anterior al cierre; un turno nuevo cierra la ventana;
  - **un disparo por episodio:** latencia y luego descarte, descarte y luego latencia, y los dos en
    el mismo instante; rechazo mientras está FROZEN; después, exactamente un volcado y vuelta a
    ARMED;
  - **episodio de 837,9 s reconstruido** (formato 2K.6d, etapa 1), con disparo por latencia y por
    descarte:
    - mismo intervalo (138 ms) y descarte a +141 ms con profundidad 12;
    - espera de la ingesta de +17 ms durante 127 ms;
    - región `credit-wait`, estado de planificación solo Unknown;
    - más de 2,5 s de contexto previo;
  - **disparo por descarte antes del `served`**, con el `served` en el post-roll o fuera del
    anillo;
  - **concurrencia con ThreadSanitizer:** se añade un hilo `audio_input` que también dispara. Sin
    carreras ni inversiones del orden de locks; exactamente 3 capturas distintas; anillo inmutable
    durante el volcado;
  - **saturación y agotamiento del presupuesto**, de 2K.6c.
- **Contrato D2K2:** detectó que mi primer bloque `#if CONFIG_SPUC_DIAG_2K6` anidado dentro de uno
  de D2K2 rompía su comprobación de bloques. Lo reestructuré con bloques hermanos.
- **Suite completa en host:** 352 OK, 5 omitidos por entorno.
- **Compilaciones S3:** OFF, etapa 1, etapa 1 tras `touch` (idéntica) y etapa 2, todas sin
  avisos.
  - OFF ≡ 2K.5: solo constantes de línea y metadatos; símbolos y sdkconfig idénticos.
  - C3 y P4: solo constantes de línea; símbolos idénticos.

## 5. Artefacto (no instalado)

| Variante | SHA-256 | Tamaño | Índice |
|---|---|---|---|
| `2k6d-diag` (etapa 1) | `077d223c951ae9144a0f811c31bca2d1369f13173a264b9c8421552a1203b2d1` | 2 645 920 B | `tmp/phase2k6d-evidence/artifacts-stage1/sha256.json` (21 entradas) |

Bootloader, particiones, assets, `flash_args` y dependencias son iguales a 2K.5. El sdkconfig solo
añade `DIAG_2K6=y`, `DROP_TRIGGER=y`, `TRIGGER_MS=100`, `RING_EVENTS=1024` y `MAX_DUMPS=3`.

## 6. Limitaciones

- Los marcadores, los descartes y las esperas siguen sin haberse observado en una captura real.
- En esta etapa el estado de planificación es Unknown. Un marcador de entrada sin su salida no
  prueba que `audio_afe` estuviera ejecutándose.
- La tasa de eventos durante cierres con descarte es una extrapolación de la sesión de la etapa 1.
- La incidencia de 2023,5 s de 2K.5 sigue abierta.

## 7. Ajuste aprobado: umbral de 120 ms (artefacto definitivo)

**Decisión:** `CONFIG_SPUC_DIAG_2K6_TRIGGER_MS=120`. Se mantienen `DROP_TRIGGER=y`, la ventana de
2 s, el anillo de 1024 eventos, 3 volcados y ningún hook del kernel.

**Diferencia con el binario de 100 ms.** Comparado byte a byte, solo cambia:

- el literal del umbral, de 99 999 a 119 999 (`latency ≥ 100/120 ms`);
- el valor que se imprime al arrancar (100 → 120);
- el descriptor de la aplicación.

Los símbolos son idénticos y el sdkconfig solo difiere en `TRIGGER_MS` (`vs-100ms-bytediff.txt`).

**Repetición de la sesión real de la etapa 1** (`ReplayStage1Session`, prueba C++ con ASan y
UBSan):

| Cierre | Reset | Resultado |
|---|---|---|
| 548,4 s | 102 ms | no consume presupuesto |
| 816,7 s | 111 ms | no consume presupuesto |
| 837,9 s | 138 ms | **una sola captura** |
| 2398,9 s | 121 ms | origen `speak` (Listening → Speaking): nunca dispara |

- **El episodio de 837,9 s:**
  - dispara por latencia en el `served` (838,044 s);
  - el descarte de 838,047 s **no** genera una segunda captura: `Trigger` lo rechaza durante el
    post-roll;
  - el evento `kMmrDrop` **queda dentro** de esa captura;
  - al final se ha usado 1 de 3 volcados.
- Si el reset hubiera tardado 115 ms, el descarte por sí solo habría capturado el episodio.
- **Comprobado por mutación:** con el umbral a 100 ms, la prueba falla, porque la captura pasa a
  ser la de 548,4 s.

**Concurrencia entre el disparo por latencia y el disparo por descarte.**

- Nueva prueba `Race`: 300 rondas en las que los dos hilos llaman a `Trigger` a la vez sobre el
  mismo episodio. En cada ronda gana exactamente uno, la captura se vuelca una sola vez y queda en
  EXHAUSTED.
- Se ejecuta bajo ThreadSanitizer (mutex, detección de interbloqueos) y bajo ASan/UBSan
  (spinlock), junto al arnés de 4 hilos y el volcador.

**La ventana de descarte se cierra al empezar otro turno.** `Listening → Speaking` pone
`CloseSinceUs = -1` y, desde ese momento, `DropInClose` devuelve falso. Se comprueba en cada
cierre de la repetición y en `DropAndLatencyTriggers`.

**Significado de `served_in_ring=false`.** Solo puede darse con disparo por descarte: el anillo se
congeló 120 ms o 192 eventos después del descarte, y el reset todavía no se había atendido. En ese
caso:

- `stall_us` es una **cota inferior**: de la petición al último evento del anillo, no a la
  aplicación del reset;
- el final real del bloqueo queda fuera de la captura;
- el resto de correlaciones (descartes, esperas de la ingesta, regiones) se informan sobre el
  intervalo cubierto.

Prueba: `test_2k6d_drop_trigger_before_the_serve`.

**Verificación:**

- `test_diag_2k6.py`: 23 OK, con la repetición de la sesión y la carrera entre disparos.
- Suite completa en host: 352 OK, 5 omitidos por entorno.
- Planificador: etapa 1 idéntica a 2K.5 y etapa 2 idéntica a 2K.6 (25 funciones); ningún
  `spuc_k6_*`.
- Ruta de audio igual que en §1.
- Compilación de la etapa 1 reproducible tras `touch`; OFF ≡ 2K.5; C3 y P4 solo con constantes de
  línea; todo sin avisos.
- Memoria interna: +32 B frente a 2K.6c etapa 1.

**Artefacto definitivo (no instalado)** — `spuc-s3-n16r8-dualmic-st7789-2k6d-diag`, etapa 1:

| Fichero | SHA-256 | Tamaño |
|---|---|---|
| `xiaozhi.bin` | `e823f2616fda999834309c2830d4d5baf9e6d937336772021eee30314a47ae3a` | 2 645 920 B |
| `xiaozhi.elf` | `2136ae585bff1f41ad8d6b5b924ca4406c01b6da07e6c1d4a8c3bd297f8fd9ee` | 30 725 572 B |
| `sdkconfig` | `776ea9fcdef76d28728ac66d301751a7cf9d9c1dcacf1adbe421ee5d627b7a27` | — |
| índice `sha256.json` (22 entradas) | `a3c2078b5b823ff6c1295ce98b66a1cd703f1ee176cd61a1a235312eb9f9d375` | — |

Ruta: `tmp/phase2k6d1-evidence/artifacts-stage1/`. El artefacto de 100 ms
(`tmp/phase2k6d-evidence/`, `077d223c…`) queda archivado como referencia y no debe instalarse.
