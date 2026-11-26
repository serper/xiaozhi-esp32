# SPuC Voice — Expressions 2: ojos ovalados sobre fondo negro

Estado: **implementación y validación offline; sin prueba física.** Rama `dev/spuc-expressions-2`,
desde `esp32s3-voice-v1.2.0-exp.1`. Commit funcional `1ce2f7f7b7c77beded1dae310a546433ff83bcc1`.
El commit `fe5197b` solo cambia la precisión con que el test imprime sus métricas.

Iteración solo estética. El modelo (`ExpressionModel`), sus tiempos y su máquina de estados, el
driver, el regulador de FPS, el audio, la red, los protocolos y el SPI no cambian.

## 1. Primitivas LVGL revisadas para dibujar elipses

LVGL 9.5, con la configuración de esta placa:

| Opción | Resultado |
|---|---|
| Rectángulo con `radius = LV_RADIUS_CIRCLE` | LVGL limita el radio a `min(w, h) / 2`. En un ojo más alto que ancho siempre quedan tramos laterales rectos (el renderer de `expressions-1` tiene 32 filas rectas, sección 5) |
| `lv_arc` / `lv_draw_arc` | Solo arcos de circunferencia |
| Escalar un círculo (`transform_scale_x/y`) | Se dibuja en una capa transformada: un búfer temporal y un remuestreo por píxel en cada fotograma |
| Polígono de triángulos (`lv_draw_triangle`) | El antialiasing de cada triángulo deja costuras en las aristas compartidas, y cada triángulo recorre su caja con máscaras |
| Gráficos vectoriales (ThorVG, `LV_USE_VECTOR_GRAPHIC`) | No están compilados; añadirlos es un componente grande |
| Elipse propia en una imagen RGB565 | **Elegida.** Como el fondo de la escena es siempre negro, cada ojo es una imagen opaca: elipse, pupila y párpados se rasterizan juntos con enteros y LVGL solo copia la imagen |

## 2. Geometría y renderer

`expr::OvalEyesRenderer` (`main/display/expression/oval_renderer.{h,cc}`):

- **Objetos persistentes (3):** un contenedor negro de pantalla completa, detrás de las barras y
  los textos, y un `lv_image` por ojo.
- **Búferes:** dos `lv_draw_buf` RGB565 del tamaño máximo de un ojo (120 × 140, 33 600 B cada
  uno), creados una vez en `Create()` en el heap de LVGL (PSRAM en el dispositivo).
- **Elipse:** ocupa toda la caja del cuerpo (semiejes `eye_w / 2` y `eye_h / 2`). El campo `radius`
  del modelo ya no se usa.
- **Rasterizado:** solo enteros. Por fila se calcula el tramo de la elipse con una raíz entera en
  1/256 px, en 4 subfilas.
  - Antialiasing horizontal exacto (solape de tramos) y vertical por las 4 subfilas.
  - Pupila: disco, mismo método.
  - Párpado superior: semiplano inclinado con rampa de 1 px (la inclinación del modelo).
  - Párpado inferior: corte horizontal.
  - Ruta rápida para los píxeles interiores sin pupila ni párpado.
- **Datos que reutiliza:** pupila, párpados, inclinación, parpadeos y movimientos salen sin cambios
  de `ExpressionModel` y `ComputeEyeLayout`.
- **Cuándo trabaja:** un ojo se vuelve a rasterizar y se invalida solo cuando cambia su
  disposición o su color. Si cambia de tamaño se renueva la cabecera de la imagen
  (`lv_image_set_src`); si no, solo se invalida su caja. Con la cara quieta no hay trabajo.
- **Imagen sin caché:** LVGL usa directamente las imágenes variables sin comprimir y no las guarda
  en su caché de imágenes, así que el contenido nuevo se ve sin vaciar la caché.

Integración:

- **Interfaz común.** `ExpressionDriver` controla ahora una interfaz `FaceRenderer`
  (`face_renderer.h`). `EyesRenderer` (`expressions-1`) la implementa sin cambiar su dibujo.
- **Selección.** `ExpressionDisplay` elige el renderer con `CONFIG_SPUC_EXPRESSIONS_OVAL`.
- **Tristeza.** El driver pasa el humor del modelo al renderer, que tiñe de «triste» los ojos
  cuando hay conversación. La interfaz pública de `ExpressionModel` no cambia.

## 3. Colores (fondo `#000000` fijo, independiente del tema)

| Estado | Color | Contraste WCAG sobre negro |
|---|---|---|
| Reposo | cian `#00E5FF` | 13,7:1 |
| Escuchando | azul vivo `#2979FF` | 5,3:1 |
| Pensando | lavanda `#B388FF` (variante del azul de escucha) | 7,9:1 |
| Hablando | verde luminoso `#00E676` | 12,6:1 |
| Notificación | ámbar `#FFC400` | 13,1:1 |
| Sistema (arranque, conexión…) | gris azulado `#B0BEC5` | 11,0:1 |
| Error | rojo `#FF1744`, ojos aplastados y caídos | 5,5:1 |
| Tristeza (humor en conversación) | azul acero apagado `#7E96C8`, párpados caídos hacia fuera | 7,1:1 |

Pupila y párpados son negros, como el fondo.

Distancias de color CIE76 (ΔE):

- La pareja más próxima es escuchando–pensando, con 27,9. Después vienen sistema–tristeza (28,2)
  y reposo–sistema (39,5).
- Las parejas que pide el encargo: error–tristeza 101,7 y reposo–escuchando 83,3.
- Además del color, la forma también distingue los estados (pensando lleva la pupila arriba y el
  párpado bajado).

## 4. Capturas del renderer real de LVGL

Las capturas salen del framebuffer de la prueba de host, que usa el renderer real de LVGL 9.5. Las
barras de la clase base son marcos vacíos en esta prueba, así que no aparecen. En cada imagen, a la
izquierda está `expressions-1` y a la derecha `expressions-2`:

- `docs/esp32s3-voice-expressions-2/all-states.png`: todos los estados.
- Un PNG por estado: `1-idle`, `2-listening`, `3-thinking`, `4-speaking`, `5-sad`, `6-angry`,
  `7-error` y `8-notification`.

Sus hashes están en `captures-SHA256SUMS`.

## 5. Validación offline

`scripts/tests/test_expression_renderer.py` compila dos ejecutables con LVGL real (`face`, de
`expressions-1`, y `face_oval`, de `expressions-2`). Hay 37 tests; las cifras siguientes son de esa
ejecución.

- **Curvatura continua.** Se mide el borde con precisión subpíxel por fila, con la cobertura de los
  píxeles del borde, en el 80 % central del ojo en reposo (68 filas).

  | | `expressions-1` | `expressions-2` |
  |---|---|---|
  | Desviación máxima respecto a la elipse ideal | 4,622 px | **0,021 px** |
  | Tramo recto más largo (bordes iguales ± 0,02 px) | **32 filas** | 4 filas (las del ancho máximo) |

  También se comprueba la simetría entre el borde izquierdo y el derecho.
- **Fondo negro.** Se recorren 400 fotogramas con todas las expresiones, transiciones y parpadeos,
  alternando cada 5 fotogramas entre tema claro y oscuro y con redibujados completos. En los 10 puntos
  de muestra de la escena, el píxel es `0x0000` en todos los fotogramas.
- **Colores y expresiones en píxeles reales.**
  - Reposo cian, escuchando azul, pensando lavanda por STT, hablando verde, tristeza en azul acero
    con el párpado bajado, error rojo y notificación ámbar.
  - Donde un rectángulo redondeado aún tendría su lado recto, el óvalo ya es negro.
  - El parpadeo cierra y abre el ojo.
- **Contraste y distinción** (test del código fuente): contraste de al menos 4,5:1 sobre negro y
  ΔE mayor que 25 entre cualquier pareja de colores.
- **Objetos y memoria.**
  - 3 objetos creados una sola vez; un segundo `Init` se rechaza.
  - 0 asignaciones propias en 800 fotogramas con cambios. El heap de LVGL queda igual tras 300
    refrescos.
  - Los búferes y las imágenes se crean solo en `Create()`.
- **Regresión.** La regulación de FPS, la retención del lock, los escritores de `ScreenUpdates`,
  las medidas separadas y la cara quieta (0 propiedades y 0 píxeles en 10 s) pasan en las dos
  variantes. Los tests de `expressions-1` siguen igual.
- **Sensibilidad.** Cinco mutaciones del renderer hacen fallar la suite:
  - tramos rectos en el centro;
  - escena blanca;
  - no invalidar al cambiar el contenido;
  - sin el tinte de tristeza;
  - ruta rápida que ignora pupila y párpados.
- **Suite de host completa:** 424 tests, `OK (skipped=5)`. Son los 5 omitidos de siempre por falta
  de entorno.

## 6. Impacto en el render (host x86, orientativo)

Mismo guion para los dos renderers: 13 s, 260 fotogramas a 50 ms, con reposo y parpadeos,
escuchando, pensando, hablando con pulso y error.

| Por fotograma | `expressions-1` | `expressions-2` |
|---|---|---|
| Píxeles enviados al panel | 5 304 | 6 262 (+18 %) |
| Píxeles rasterizados por nuestro código | 0 | 6 156 |
| Asignaciones internas de LVGL por fotograma dibujado | 19,7 | 11,9 |
| Tiempo de host del temporizador (modelo + rasterizado) | 22,6 µs | 103,2 µs |
| Tiempo de host del render y volcado de LVGL | 121,2 µs | 80,8 µs |

Lectura:

- **Píxeles.** Son un 18 % más porque cualquier cambio de un ojo invalida su caja entera. Antes, por
  ejemplo, mover la pupila solo invalidaba la pupila.
- **Carga de LVGL.** Hace menos trabajo: un blit de imagen en lugar de 9 objetos con máscaras de
  radio y triángulos.
- **Rasterizado.** Es trabajo nuevo y se ejecuta en el temporizador, dentro de la tarea LVGL y con
  su lock tomado.
- **Total en host:** 184 µs por fotograma frente a 144 µs. Son tiempos de x86 y no se pueden
  trasladar al ESP32-S3.
- **Hipótesis para el dispositivo, sin medir:**
  - El rasterizado de un fotograma con los dos ojos cambiando costaría del orden de 1–3 ms.
  - El render de LVGL (5–6 ms medidos en `expressions-1`) debería bajar.
  - La línea `SpucExpr` (`cb` incluye ahora el rasterizado; el campo nuevo `rast=` da los píxeles
    rasterizados por ventana) lo medirá.

## 7. Compilación (ESP-IDF v6.0.3, opciones de `esp32s3-voice-v1.0`)

| Imagen | Opciones extra | `xiaozhi.bin` | ELF |
|---|---|---|---|
| **`expressions-2` (candidata)** | `EXPRESSIONS`, `EXPRESSIONS_DIAG`, `EXPRESSIONS_OVAL` | `25a73e463521f34431c8f8ea4cbceae2732e0f4941ea1b74430e4a4cfd9a357e` (2 645 776 B) | `230f9184ee35d5651342f2e8e3a0bb19a1401ca052018c1dc1704b863c0989e3` |
| `expressions-1` desde este árbol | `EXPRESSIONS`, `EXPRESSIONS_DIAG` | `36c52eb0368219272ed5a35fc42758a901aa0a73a3aad8e8aedb7ee267f92b0e` | `0060972fb6c7b07d14a195e58a40aa6224bb82060f67c8fea55f18a9e1f6e183` |
| Sin cara, desde este árbol | — | `0f898243f42c9eaacc1fd97ade624a992967104ecce84446d740dfffb1bbaa4d` | — |

El `map` de la candidata tiene SHA-256 `461327b3542d6222e53e79abe9908b5435ad54ee80b9f9a211772a86a31db0b7`.
La compilación no da warnings. El `sdkconfig` de la candidata solo añade las tres opciones.

**Reproducibilidad de la versión anterior:**

- Recompilar `expressions-1` desde el tag `esp32s3-voice-v1.2.0-exp.1` da `xiaozhi.bin`
  `aa7b3d930e3b67cb2c53ddb0ed55a7bd77217382aec529023482d2464520c66d` y su ELF `deb5dbb4…`, idénticos
  a los de la imagen validada.
- La variante `expressions-1` sigue en `config.json` y sigue compilando desde este árbol. Su imagen
  difiere de la validada porque `EyesRenderer` se llama ahora a través de la interfaz
  `FaceRenderer`; su dibujo no cambia.

**Aislamiento:**

- **Objetos (mismo árbol):** entre `expressions-2` y la imagen sin cara solo difieren
  `spuc_s3_board.cc.obj`, `expression_display.cc.obj`, `libmain.a` y los descriptores de app y
  bootloader. Entre `expressions-2` y `expressions-1` difieren además `oval_renderer.cc.obj`.
  Todos los objetos de audio, Opus, AFE, AEC, I²S, FreeRTOS, red y protocolos son idénticos byte a
  byte.
- **Funciones (sin cara contra V1.1.0, ELF `4f56521d…`):** solo difiere
  `SpucS3Board::SpucS3Board()`, por números de línea. Audio (173 funciones), kernel (102) y red
  (259) son idénticos.

**Memoria y flash:**

| | `expressions-2` frente a `expressions-1` validada | frente a la imagen sin cara |
|---|---|---|
| Flash, código | +384 B | +11 168 B |
| Flash, datos | +64 B | +992 B |
| RAM estática | 0 | 0 |
| Objeto `ExpressionDisplay` (heap) | 2 440 B (antes 1 392 B; se suman dos tablas de 512 B) | — |
| Heap de LVGL de la cara (host de 64 bits) | 68 064 B, de ellos 67 200 B de búferes | — |

`ota_0` tiene 4 128 768 B, así que quedan libres 1 482 992 B.

## 8. Riesgos y pendientes

1. **Coste en el dispositivo sin medir.** El rasterizado alarga la retención del lock por la tarea
   LVGL. En conversación el regulador ya oscilaba (pendiente P1 de `docs/esp32s3-voice-pending.md`).
2. **Más píxeles por fotograma (+18 %).** Toda la caja de un ojo se invalida en cada cambio.
3. **Búferes en PSRAM.** El blit de LVGL lee 2 × hasta 33,6 KB de PSRAM por fotograma con cambios.
4. **Contraste del texto en tema claro.** La barra superior, al 50 % del fondo del tema, queda ahora
   sobre negro, con texto oscuro sobre gris. No se ha probado en el panel.
5. **Párpado inferior plano**, como en `expressions-1` (se nota en notificación y alegría).
6. **Sin validación física.** Faltan el aspecto en el panel, la fluidez, el coste real y el audio.
