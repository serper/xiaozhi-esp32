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
