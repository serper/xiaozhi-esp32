# Fase 2K.2-diag — Contadores de diagnóstico sobre 2K.1

**Variante:** `spuc-s3-n16r8-dualmic-st7789-2k2-diag` = 2K.1 (`-2k-fetch-credits`) +
`CONFIG_SPUC_DIAG_2K2=y`. Se construye con el SKU normal mediante
`tmp/phase2k2-evidence/build_s3.py`.

**Estado:** trabajo offline. No se ha accedido al dispositivo, la UART, la flash ni la NVS, y no se
ha instalado nada. El dispositivo sigue con 2K.1 (`6aae9061…`). Instalar esta variante requiere
otra autorización.

**Objetivo:** localizar el bloqueo de unos 300 ms del cierre de sesión y distinguir, en los cortes
de reproducción, entre falta de CPU, bloqueo y pérdida UDP aguas arriba, sin cambiar el
comportamiento.

## 1. Principios

- **Sin cambio funcional.** Todo está bajo `#if CONFIG_SPUC_DIAG_2K2`: el flag es `default n`,
  depende de los créditos, de `SPUC_AUDIO_DIAGNOSTICS` y de las run-time stats de FreeRTOS (ya
  activas en el sdkconfig de 2K.1). Ninguna otra variante lo activa. No se modifican prioridades,
  afinidades, colas, SPI, Opus, AFE ni el protocolo UDP. Las únicas reestructuraciones del código
  original son equivalentes: un `while` con una sentencia pasa a llevar llaves, un `if/return`
  también, y el lambda de cierre queda duplicado tal cual en la rama `#else`.
- **Camino crítico.** Solo atómicos relajados de 32 bits (`Peak`, `Events`, `Pending` en
  `main/audio/diag_2k2.h`). No hay mutex, ni asignaciones, ni logs por evento. Las únicas llamadas
  extra son `esp_timer_get_time()` y, en las operaciones de CPU, dos `vTaskGetInfo()` (un spinlock
  corto del kernel).
- **Duración frente a CPU.** Todas las duraciones son de reloj (µs). En las operaciones de cálculo
  (decode, encode, feed, fetch, controles, reset, consumidor y UDP), `aux` es la variación del
  contador de run-time de la propia tarea durante la operación. FreeRTOS solo lo actualiza al sacar
  la tarea de la CPU, de modo que:
  - **`rt=0` prueba que la tarea no fue desalojada**: la duración es CPU más interrupciones;
  - **`rt>0` indica que fue desalojada o se bloqueó al menos una vez.**

  Es un discriminador, no una medida de CPU. La CPU por tarea y ventana sale de
  `uxTaskGetSystemState` en la línea `cpu`. Nada de esto atribuye por sí solo un tiempo alto a falta
  de CPU.
- **Reportero.** Es una tarea nueva, `D2K2`, de **prioridad 0** (la de idle), que solo usa tiempo
  libre. No retrasa a ninguna tarea de prioridad ≥ 1, con dos excepciones acotadas: el lock de
  stdout mientras escribe una línea (§4) y la breve suspensión del scheduler que hace
  `uxTaskGetSystemState` una vez cada 5 s. Su pila de 4 KB y la tabla de 64 tareas están
  en PSRAM y se reservan una vez al arrancar. Cada 5 s imprime seis líneas y reinicia las ventanas.
  - Si el sistema va saturado, el informe sale tarde y la ventana es más larga (`win`), sin perder
    los máximos.
  - Al arrancar imprime una línea de calibración con el coste real en ns de cada medición.

## 2. Qué se mide

El formato de cada pico es `max@inicio_ms/aux,lentos/n`; en las operaciones de CPU,
`max@inicio_ms/rt,lentos/desalojadas/n`. Los eventos se imprimen como `peso/veces@primero-último`.
Los tiempos `@` son milisegundos de esp_timer. La línea muestra a la vez `t=` (esp_timer) y la marca
de log, para poder alinearlos.

| Línea / clave | Dónde | Qué es |
|---|---|---|
| `ing wait` | IngressTask | espera por reset/control; `aux` = motivo (1 reset, 2 control) |
| `ing feed` | FeedSynchronous | `feed()` del vendor (AEC+SE) |
| `ing lock` | FeedSynchronous | espera de `input_buffer_mutex_` |
| `ing age` | IngressTask | antigüedad del bloque MMR al sacarlo |
| `ing gap` | IngressTask | intervalo entre finales de `FeedSynchronous` (< 5 s): resume cualquier causa de no alimentar |
| `ing drop` / `depth` | Feed() | descartes MMR con primera y última marca; profundidad |
| `ing rlat` / `clat` | ApplyPendingReset / ApplyAfeControls | latencia de petición a aplicación del reset o de los controles |
| `ing rbusy` / `cbusy` | idem | fallos de `try_lock` |
| `ing inact` | UpdateActiveState | tiempo con el AFE inactivo (Feed descarta mientras tanto) |
| `afe fetch` / `ctl` / `rst` / `voice` | ProcessingTask | fetch (VAD/WakeNet), enable/disable WakeNet/AEC, `reset_buffer`, HandleVoiceResult |
| `afe rep` | Tmr Svc | coste del reportero ya existente (`LogDiagnostics`, prioridad 1) |
| `main close` / `csched` / `cchat` | Application | cierre completo, latencia hasta el lambda, `SetChatMessage` (lock LVGL) |
| `main udpc` | MqttProtocol | `udp.reset()` (espera la salida de la tarea `udp_receive`) |
| `main state` / `tick` / `batch` | bucle principal | HandleStateChangedEvent (`aux` = estado), tick de reloj (barra de estado), lote de Schedule (`aux` = número de tareas) |
| `main lvgl` / `lvto` | LcdDisplay::Lock | espera del lock LVGL con las 4 primeras letras de la tarea; timeouts |
| `opus dec` / `enc` | OpusCodecTask | decode+resample, encode |
| `opus encw` / `encg` | OpusCodecTask | espera de la trama en la cola de encode; intervalo entre pops |
| `opus encd` / `encdrop` | PushTaskToEncodeQueue | profundidad (capacidad 2); descartes con marca de tiempo |
| `opus decd` / `dfull` / `dstale` / `dnspk` | decode | profundidad; rechazos hoy silenciosos: cola llena, generación o parada, fuera de speaking |
| `net udpg` / `burst` | udp_receive | hueco entre datagramas de audio; ráfaga (< 5 ms) tras un hueco ≥ 150 ms |
| `net udpp` | udp_receive | descifrado y entrega de un datagrama |
| `net lost` / `old` | udp_receive | paquetes que faltan por salto de secuencia (peso = número de paquetes); duplicados o viejos |
| `net wri` / `wrd` | WriteGeneration | intervalo entre escrituras I2S de una generación (WriteInterval con marca); duración de cada escritura |
| `cpu` | uxTaskGetSystemState | ‰ de un núcleo por tarea (main, in, ing, afe, opus, out, udp, lvgl, tmr, tim, wifi, tit, mqtt, idle0/1, diag, other) |

## 3. Validación offline

- **Tests de host nuevos** (`scripts/tests/test_diag_2k2.py`, 7 tests):
  - **Modelo** (C++ con UBSan, hilos concurrentes): máximo exacto con 4 escritores y 80 000
    muestras, eventos, latencia de petición, `Op` con `rt=0` y `rt>0`, ráfaga UDP y cadencia por
    generación.
  - **Equivalencia:** el camino de producción (Feed → Ingress → Feed → Processing) se compila con y
    sin contadores en los 8 escenarios de 2K.1.
    - Resultados funcionales iguales: warnings del vendor, invalidaciones, descartes MMR, ninguna
      pérdida, orden y épocas.
    - Feeds dentro de ±2 y resultados dentro de ±4 (ruido del host).
    - Latencias de reset y control dentro de ±5 ms.
    - Contadores coherentes: `feed` = feeds del vendor, `fetch` = llamadas, `drop` = descartes MMR.
  - **Atribución:** en los escenarios de cierre con un bloqueo inyectado de 300 ms, todo bloqueo
    aparece como `ing gap` ≥ 250 ms con `drop` = descartes MMR, y la etapa causante queda
    identificada:

    | Bloqueo inyectado | Contadores que lo señalan |
    |---|---|
    | WakeNet/AEC (vendor) | `ctl` ≈ 300 ms + `lock` ≈ 289 ms: la ingesta queda bloqueada en el mutex de entrada mientras ProcessingTask aplica controles |
    | `reset_buffer` | `rst` y `rlat` ≈ 300 ms, `wait` ≈ 293 ms |
    | `feed()` | `feed` ≈ 308 ms |
    | consumidor | `voice` ≈ 300 ms, `wait` ≈ 284 ms |

    El motivo de la espera no basta por sí solo: en el caso del reset, `reset_pending_` ya se
    consumió y la ingesta aparece esperando por los controles que van detrás. Por eso cuentan los
    picos por etapa.
  - **Contratos:** todos los ganchos bajo el flag, sin mutex, asignación, log ni `vTaskDelay`
    dentro de los bloques diag, sin cambios de prioridad, colas ni parámetros, Kconfig en `n` por
    defecto y la variante igual a 2K.1 más una sola opción.
- **Suite completa:** **289 tests OK (5 omitidos)**.
- **S3 con diag apagado** (perfil 2K.1): `3ae88df5…`, mismo tamaño que 2K.1 (2 614 384 B) y
  **tabla de símbolos idéntica**. Los 89 bytes distintos son la fecha/hora y el SHA del ELF en el
  descriptor de la app, el hash final y constantes `__LINE__` de `ESP_ERROR_CHECK`/`assert`
  desplazadas, todas verificadas con addr2line (`tmp/phase2k2-evidence/flag-off-bytediff.txt`).
  **El código de 2K.1 es idéntico.**
- **C3 y P4:** mismo tamaño que en 2K.1 y diff de símbolos vacío. Solo cambian constantes
  `__LINE__` de `ESP_ERROR_CHECK`/`assert` y los metadatos de compilación
  (`regress/{c3,p4}-bytediff.txt`). Hashes nuevos: C3 `fbc3dc5b…`, P4 `dfd0b933…`.
- **Integridad:** `finalize.py` verifica G-O, 2I, 2J, 2J.1, 2K y 2K.1 (artefactos y evidencias
  físicas), la investigación del cierre, Waveshare y que SPuCAssistant sigue limpio.

## 4. Artefacto 2K.2-diag

- `tmp/phase2k2-evidence/artifacts/build/xiaozhi.bin`: **SHA-256
  `623f267e87b26341b7d62519ff2675c8d2078d15c4f22de4c49948d27c3a71da`**, 2 623 312 B (36 % libre).
  Índice completo en `artifacts/sha256.json`.
- **sdkconfig:** el de 2K.1 más `CONFIG_SPUC_DIAG_2K2=y`, y nada más.
- **Iguales a 2J.1/2K.1:** bootloader, tabla de particiones, ota_data, assets y
  `dependencies.lock`.
- **Coste estático** frente a 2K.1:
  - `.flash.text` +7 056 B y `.rodata` +736 B;
  - **RAM interna +2 272 B**: +1 136 en `.data` para los contadores (con umbrales iniciales) y
    +1 136 en `.bss` para el reportero;
  - en ejecución, +6,5 KB de PSRAM (pila y tabla de tareas);
  - se enlazan `vTaskGetInfo` y `uxTaskGetSystemState`, que antes no se usaban.

**Coste dinámico estimado (no medido en el dispositivo):**
- Se registran unas 650 medidas simples por segundo, de ≈ 1–2 µs cada una (`esp_timer_get_time` +
  32 instrucciones atómicas).
- Se registran unas 130 medidas con CPU por segundo, de ≈ 4–6 µs cada una (dos `vTaskGetInfo`).
- Total ≈ 1,5–2 ms/s, es decir **≈ 0,2 % de un núcleo**.
- El reportero imprime ≈ 1,3 KB cada 5 s (≈ 260 B/s, unos 110 ms de UART cada 5 s) a prioridad 0.
  2K.1 en Idle imprimía 94 B/s; 2J.1, 2 745 B/s.
- La línea de calibración del arranque dará el coste real por operación, y `cpu diag=` dará el coste
  del reportero.

**Riesgo residual:** cuando otra tarea quiere escribir en el log mientras `D2K2` tiene tomado el
lock de stdout, espera como mucho una línea (≈ 20 ms) y hereda prioridad. Esto ya ocurre hoy con el
reportero de prioridad 1.

## 5. Plan físico de correlación (requiere autorización independiente)

1. **Preflight e instalación** igual que en 2K.1: identidad, 2K.1 instalada (`6aae9061…`), tabla
   de particiones y otadata en `ota_0`, hashes de NVS/otadata y arranque, puerto libre, y una única
   escritura del artefacto `623f267e…` en `0x20000` verificada. Recuperación: 2K.1 o 2J.1.
2. **Arranque:** comprobar la línea `D2K2 calibration` y que en Idle no aparece ningún warning de
   ring vacío ni `FEED full`, y que `AFE fetch:` mantiene la relación de 2K.1.
3. **Guion** (con marcas de etapa y observación humana con hora):
   - Idle 3 min.
   - Tres cierres por despedida: decir "adiós" y que el servidor cierre.
   - Una conversación larga en realtime, interrumpiendo al asistente.
   - Música 3 min con un "adiós" final.
4. **Firmas que hay que buscar en la ventana de cada cierre:**

   | Hipótesis | Firma esperada |
   |---|---|
   | Llamada del vendor (WakeNet/AEC) en la transición | `afe ctl` ≈ 300 ms con `ing lock` o `wait` ≈ 300 ms y `clat` alto |
   | `reset_buffer` | `afe rst` y `rlat` altos |
   | AEC+SE del feed | `ing feed` alto |
   | Consumidor o cola de encode | `afe voice` alto |
   | Falta de CPU | `ing gap` ≈ 300 ms con picos de etapa bajos o `rt>0`, y en `cpu`: `ing`/`afe` bajos con tareas de prioridad 4–7 altas, `idle0` bajo |
   | Tarea principal o LVGL | `main close`/`cchat` ≈ 280–310 ms con `lvgl` (etiqueta `main`) alto. Explicaría el retraso de Idle, pero es independiente de la ingesta. |

5. **Firmas para los cortes de reproducción:**

   | Señal | Lectura |
   |---|---|
   | `opus dec` alto con `rt=0` | coste de CPU puro |
   | `opus dec` alto con `rt>0` | desalojo |
   | `encw`/`encg` > 120 ms a la vez que `encdrop` | `opus_codec` retrasado |
   | `udpg` con `burst` ≥ 6 seguido de `lost` | receptor local sin CPU (mbox de 6) |
   | `lost` sin ráfaga | pérdida aguas arriba |
   | `wri` máximo alineado con `udpg` | falta de datos |
   | `wri` máximo sin `udpg` | retraso local de decode o salida |

   Además, leer en `cpu` el reparto de `opus`, `udp`, `lvgl`, `tmr` e `idle`.
6. **Hipótesis nueva, a comprobar:** en las cuatro capturas disponibles (2K.1, 2J.1, 2I-b y B),
   el aviso `Encode queue is full` aparece casi siempre en la misma fase del segundo: **14 de 17
   casos entre x188 y x288 ms** (los otros 3 en x168, x908 y x948). Eso son entre 80 y 180 ms
   después del tick de reloj de la tarea principal (`SystemInfo` en x98–x108). Eso apunta a algo periódico a 1 Hz (tick de barra de estado o LVGL, o un timer de
   1 s) que retrasa a `opus_codec`. Con 2K.2-diag se comprueba con:
   - `main tick` y `main lvgl`;
   - la fase de `opus encg`/`encw` y de `dec`;
   - la CPU de `main` y `lvgl`.

   Es una correlación temporal, no una causa demostrada.
7. **Criterios de parada** iguales que en 2K.1. Además, se para si `cpu diag` supera 20 ‰, si el
   reportero no imprime durante 30 s, o si aparecen errores o warnings nuevos atribuibles a la
   instrumentación.
8. **Cierre:** guardar el log íntegro y analizarlo offline, alineando `t=` con la marca de log y las
   etapas.

## 6. Límites

- El host no reproduce las prioridades, la afinidad, el coste del vendor, el LCD ni el Wi-Fi. Su
  papel es demostrar la equivalencia y que los contadores atribuyen bien los bloqueos simulados;
  las causas reales solo saldrán del dispositivo.
- Los picos son por ventana de 5 s. Dos picos en la misma ventana dejan solo el mayor. El par
  valor/marca puede mezclarse si dos picos casi iguales coinciden, lo cual es aceptable para
  diagnóstico.
- `rt` es binario en la práctica (desalojada o no). No da la CPU exacta de una operación.
- El `udpg` del primer paquete tras abrir el canal no se mide, porque el historial se reinicia en
  cada canal. Los huecos de encode e ingesta de 5 s o más se excluyen porque son fronteras de
  sesión.
