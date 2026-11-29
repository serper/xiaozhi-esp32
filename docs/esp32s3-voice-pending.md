# SPuC Voice — pendientes abiertos

Pendientes independientes registrados al cerrar `esp32s3-voice-v1.2.0-exp.1` (validación física de
`expressions-1`, `docs/esp32s3-voice-expressions-validation.md`). Ninguno está asignado a una
iteración. Para cada uno se separa lo medido de lo no determinado.

## P1. Oscilación del regulador de FPS

- **Medido.** En la captura de 1797 s hubo 22 degradaciones a 10 FPS y 22 recuperaciones.
  - Una fue en el arranque y las demás en conversación: 14 ventanas `(slow)`, 8 hablando y
    6 escuchando.
  - El p90 del refresco (tiempo de reloj de la tarea LVGL, prioridad 1, núcleo 1) pasa de 25 ms.
  - El regulador degrada, reintenta 20 FPS a los 5 s y vuelve a degradarse.
  - Fuera de las sesiones no se degradó.
- **Observado por el usuario.** Animaciones fluidas.
- **No determinado.**
  - Si los periodos a 10 FPS se perciben.
  - Cuánto del tiempo medido es render real y cuánto es tiempo en que la tarea estuvo desalojada:
    `afe_ingress` usa ~74 % de un núcleo en sesión.
- **Opciones, sin decidir:**
  - umbral más alto;
  - espera de recuperación más larga o con histéresis;
  - medir tiempo de CPU de la tarea en lugar de tiempo de reloj;
  - reducir los píxeles por fotograma en conversación.
- **Código afectado:** `main/display/expression/expression_driver.{h,cc}` (`OnRefreshDone`, `Run`,
  `DriverConfig::governor_*`). No afecta al audio.

## P2. Ráfaga `dnspk` de 154 paquetes descartados

- **Medido.** Ocurrió entre 118,8 y 127,9 s de la captura de `expressions-1`.
  - El estado pasó de `speaking` a `listening` 0,95 s después de entrar en `speaking`, tras el
    anuncio de una herramienta del servidor.
  - El audio de la respuesta llegó con el dispositivo en escucha y el filtro original de XiaoZhi lo
    descartó (`dnspk` = decodificación rechazada fuera de Speaking).
  - El subtítulo sí se mostró.
- **Precedente.** El mismo patrón aparece en 2K.6e arranque 5: 171 paquetes, sin el motor de
  expresiones ni el giro del display.
- **Isolación.** Los objetos de audio, aplicación y protocolos de la imagen `expressions-1` son
  idénticos a los de la imagen sin la cara.
- **No determinado.** Qué provoca el paso prematuro a `listening`. Puede ser un mensaje del
  servidor, por ejemplo un fin de TTS tras el anuncio de la herramienta, o el modo de escucha y el
  AEC del dispositivo.
- **Siguiente paso posible, sin decidir.** Registrar los mensajes de control TTS del protocolo
  alrededor de la transición, de forma solo observacional, en una iteración específica de
  audio/protocolo. No forma parte del trabajo de expresiones.

## P4. Caducidad en cascada de bloques MMR / reinicios AFE

Registrado durante la validación de `expressions-2`. El análisis es offline, sobre las capturas
físicas de v1.1.0 (2), `expressions-1` (1) y `expressions-2` (3, imágenes 25a73e46, 69f1891e y
f3fd9871). Herramientas: `tmp/tools/p4_bursts.py` y `p4_onsets.py`, fuera de Git.

- **Mecanismo (confirmado por código y logs).**
  1. Un bloque se extrae de la cola con más de 120 ms (`kMaxAgeUs`) y caduca.
  2. `previous` no avanza, así que el bloque siguiente se detecta como hueco de secuencia.
  3. El hueco provoca un reset de la AFE (`reset_pending_`).
  4. `afe_ingress` espera con `vTaskDelay(1)`. Con `HZ=100` la espera dura hasta el siguiente tick
     (máximo medido ≈ 11 ms). `reset_buffer` solo tarda 40–60 µs y `rlat` ≤ 3 ms.
  5. Al terminar la espera, el bloque ya ha caducado y el ciclo se repite.
  - En la tormenta se procesa un bloque por tick y llega un bloque cada 10 ms, de modo que la cola
    se mantiene llena (11–12 bloques, antigüedad 113–120 ms).
  - Se dan unos 100 resets por segundo, con 0 feeds durante ventanas de 5 s.
  - `expired`, `gaps` y MMR `drop` describen el mismo fallo y no deben sumarse.
- **Inicio.**
  - Solo se produce con reproducción continua (≥ 70 frames decodificados por ventana) y con el
    núcleo 0 al 95–99 % (`idle0` 6–50 ‰).
  - El inicio va precedido de una antigüedad máxima de 108–120 ms. No lo precede ningún hueco de
    RX ni pérdida de I²S.
  - No hay tormentas en ventanas de escucha pura.
- **Final.** 11 de las 12 tormentas terminan en la transición `speaking → listening`
  (`ResetInputSession` vacía la cola y cambia la generación). Una terminó sin transición.
- **Comparación normalizada en reproducción continua.**

  | Captura | Proporción de bloques ≥ 60 ms | Bloques/s que llegan a la AFE |
  |---|---|---|
  | v1.1 | 0,11–0,15 | 99,8–99,9 |
  | exp1 | 0,20 | 99,6 |
  | exp2 | 0,40–0,58 | 42,9–91,7 |

  - Tormentas: v1.1 y exp1 ninguna; exp2a 4, exp2b 1 y exp2c 2, que suman 31, 10 y 67 s.
  - El mayor intervalo sin ningún feed es ≥ 10,2 s (exp2c).
  - exp1 tuvo 4 ventanas cerca del umbral sin desencadenar tormenta.
- **Causalidad (no demostrada).**
  - La cascada ya existía en el código de audio compartido.
  - Lo que cambia en `expressions-2` es la probabilidad de iniciarla, que aumenta junto con:
    - el coste de CPU de los feeds más lentos (+4–9 %);
    - la actividad de LVGL en el núcleo 1.
  - Los píxeles rasterizados no muestran relación dosis-respuesta (r = −0,18).
  - 2 de las 7 tormentas empezaron con un rasterizado por debajo de la mediana.
  - No se descarta el efecto del cambio de ubicación del código de ESP-SR entre imágenes
    (+0x1DC a +0x418 B respecto a exp1), porque la cola larga del feed también sube en reposo con
    LVGL ≤ 2 %.
  - Ambas cachés del ESP32-S3 se comparten entre núcleos. La AFE (`MORE_PSRAM`), la cola MMR y la
    pila de `afe_ingress` están en PSRAM, igual que el heap de LVGL y las imágenes de los ojos.
- **Impacto percibido.** El usuario no aprecia cambios. Durante una tormenta la AFE no recibe audio
  (VAD, AEC e interrupción por voz), pero la tormenta acaba con la transición a escucha.
- **Siguiente paso propuesto, sin implementar.** Prueba A/B en una sola imagen:
  - las sesiones alternan automáticamente entre cara normal y rasterizado congelado mientras
    `speaking`;
  - las métricas se normalizan por segundos de reproducción continua.
- **Política original** sin cambios mientras las opciones P4 estén desactivadas (por defecto).
- **Fase A, solo host (abierta).**
  - Simulador en tiempo virtual (`tmp/p4/sim/`, fuera de Git). Compila los métodos reales de ingesta,
    feed y reset.
  - Con el código actual, la cascada se reproduce y es absorbente: solo termina cuando se vacía la
    cola.
  - Un prototipo sin integrar se recupera en ≤ 1 tick, sin concatenar PCM:
    - un reset por episodio;
    - reanudación desde un bloque reciente;
    - espera por notificación con límite de tiempo.
  - Por desensamblado, `reset_buffer` de ESP-SR 2.4.7 solo llama a `sr_rb_reset`. No reinicia AEC,
    SE, VAD ni WakeNet.
- **Fase B, candidata experimental.**
  - Rama `dev/spuc-p4-afe-recovery`, variante `spuc-s3-n16r8-dualmic-st7789-expressions-2-p4`.
  - Primer ensayo físico de `fc3d2096…` (una sesión): 33 episodios, 33/33 resets, 0 tormentas y
    98,7 bloques/s con reproducción continua. Se detuvo porque `Tmr Svc` llegó a 48 B libres de pila.
  - Candidata `ecc8dcb` / `6ffc3e0c…` (pila de `Tmr Svc` 3072 B), instalada y capturada (p4c), y
    base de las variantes de diagnóstico de barge-in r1–r3.
  - Opciones Kconfig desactivadas por defecto: E, W, P (60 ms) y T (100 ms).
  - Detalle y resultados en `docs/esp32s3-voice-p4-afe-recovery.md`.
- **Estado (29/11/2026): cerrada funcionalmente. Validación de release pendiente.** Ver
  `docs/esp32s3-voice-p4-afe-recovery.md` §12.
  - Con pila de 3072 B: 39 006 s capturados, 27 sesiones y 264 episodios, todos confirmados.
  - 0 timeouts, 0 ventanas en cascada y 0 panics.
  - **Sigue abierta la causa inicial:** la saturación original del núcleo 0 durante la
    reproducción, con bloques ≥ 60 ms en una proporción de 0,28–0,42 frente a 0,11–0,15 en v1.1.
    Está ligada a P1 y a `expressions-2`. EPWT60 elimina la cascada, no esta causa.
  - **Validación de release pendiente**, con autorización aparte: una imagen sin diagnóstico y una
    captura de control con al menos una respuesta continua de 2 min o más.
  - En r3 boot 2 hubo dos episodios en Idle, cada uno unos 18–19 s después de una reconexión
    Wi-Fi/MQTT. Uno vino con 15 descartes I²S. Ambos se recuperaron en ≤ 5,9 ms. La relación es
    solo temporal; no está demostrada la causa.
- Las incidencias acústicas pasan a P5 (exceso transitorio y falsos barge-in) y P6 (incidencia L6).

## P5. Exceso transitorio de la salida del AFE y falsos barge-in

- **Origen.** Cortes espontáneos `speaking → listening` por `tts stop` del servidor, con sospecha
  de eco. Ya aparecían en v1.1 y `expressions-1`, antes de P4.
- **Herramienta.** Variante de diagnóstico `expressions-2-p4-bi`
  (`docs/esp32s3-voice-bargein-diag.md`):
  - r1: `1b84321`, `ea3fc87c…`;
  - r2: `112524d`, `6ef54331…`; estimador agrupado en +35..+41 muestras;
  - r3: `74c6d1d`, `244bb6d1…`, instalada; ventanas de comienzo de reproducción.
- **Medido** (§10 del documento de barge-in).
  - Campaña L/S cerrada con 6 parejas, de las que 1 se excluye. En las 5 limpias, L − S tiene
    mediana +0,9 dB y signo positivo en 3 de 5.
  - La hipótesis del reposo largo como causa exclusiva queda debilitada, no refutada.
  - Los excesos ≥ +10 dB se concentran en las dos primeras sesiones del arranque que además tenían
    reposo largo (3 de 3), con un contraejemplo tardío. Con 2 arranques no se separan los dos
    factores.
- **Decisión vigente.** Sin evidencia suficiente para ajustar AEC, NLP, SE/BSS, VAD ni
  `AUDIO_REFERENCE_DELAY_US`.
- **Siguiente paso, sin decidir.** Si se retoma, hacen falta varios arranques controlados con la
  primera sesión de reposo corto y la segunda de reposo largo, y al revés. Necesita autorización de
  reinicios.

## P6. Reconocimiento inesperado en la sesión L6 (incidencia aislada)

- **Hechos.** Un STT de 8 bytes llegó 1,29 s después del fin natural de una respuesta.
  - m1 subió a −33..−37 dBFS; m2 no subió (−51..−56).
  - VAD local 0.
  - Según el usuario, la respuesta no correspondía a nada de lo que se dijo, y la primera pregunta
    de la sesión no se entendió.
- **No se atribuye al eco.** Hipótesis abiertas: un sonido cercano a m1, acoplamiento mecánico del
  altavoz a m1, o interpretación del servidor sobre ruido débil.
- **Privacidad.** No se recuperan ni registran transcripciones.
- Un solo caso. Se vigila si se repite.

## P7. `EspUdp: Send failed errno=12` en la ráfaga de la palabra de activación (incidencia aislada)

- **Hecho.** Ocurrió 1 vez en 27 aperturas de sesión con EPWT60, durante el envío seguido de los
  33 paquetes Opus de la palabra de activación. Se perdió como mucho un paquete y la sesión siguió
  con normalidad.
- **Sin indicio de presión de heap.** El mínimo de SRAM interna no cambió desde el arranque.
- **Hipótesis no confirmada.** Recursos de transmisión agotados por la ráfaga: los buffers TX
  dinámicos del Wi-Fi (32) o la cola ARP. El log no permite distinguirlos.
- **Mitigación posible, sin decidir.** Ritmo o reintento con un tick de espera al recibir ENOMEM en
  `ContinueWakeWordInvoke`. Afecta a código compartido de XiaoZhi.
