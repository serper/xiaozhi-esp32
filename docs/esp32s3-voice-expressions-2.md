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
`expressions-1`, y `face_oval`, de `expressions-2`). Hay 35 tests; las cifras siguientes son de esa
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

## 9. Primera prueba física (candidata `25a73e46…`)

Instalación única sobre `expressions-1` (lectura de vuelta previa `aa7b3d93…`). Lectura de vuelta
`25a73e46…`. Regiones protegidas idénticas antes y después. Un único arranque, capturado durante
1800 s. El log tiene SHA-256 `92dc5a13faa63eed32e53b5f7c1c4da237854ce1e8b8f7e8b546801dbe2e495d`.

El manifiesto de los 40 ficheros está en `docs/esp32s3-voice-expressions-2/install-1-SHA256SUMS`.
Los ficheros siguen fuera de Git, en `tmp/physical/`. La captura de la conversación aún no se ha
analizado.

- **En el arranque:**
  - ELF `230f9184e...`;
  - SPI a 40 MHz, modo 3, giro de 180° y offset 0,80;
  - `face ready: 3 LVGL objects`;
  - Opus en el núcleo 1;
  - ninguna línea `E (`, panic ni backtrace;
  - SRAM libre 134 323 B, mínimo 33 468 B.
- **En reposo:**
  - Callback del temporizador con rasterizado: p90 ≈ 5–6 ms de tiempo transcurrido, unos 10 700 px
    por fotograma con cambio.
  - Render de LVGL ≈ 5,8–6,1 ms, sin bajar respecto a `expressions-1`.
- **Observación del usuario.** Ojos ovalados y fondo negro correctos, todas las expresiones bien,
  animaciones muy fluidas y audio sin afectación. **Incidencia:** las barras superior e inferior
  conservaban un fondo gris con texto negro, difícil de leer con el brillo al 10 %.

## 10. Corrección: barras y textos claros sobre negro

Commit funcional `3087aa346b1a2fd8957ff2baa8b508449219c29c`.

**Causa.** `LcdDisplay` pinta la barra superior (y, tras `SetTheme`, también la inferior) con el
50 % del color de fondo del tema. En tema claro eso es blanco al 50 % sobre la escena negra, es
decir, gris; el texto es el negro del tema.

**Cambio.** Solo en `ExpressionDisplay` y solo con `CONFIG_SPUC_EXPRESSIONS_OVAL`:

- `ApplyDarkChrome()` se ejecuta al final de `SetupUI()` y después de cada `SetTheme()`, cuando la
  clase base ya ha aplicado los colores del tema.
- Deja en negro opaco `#000000` la pantalla, el contenedor de fondo (sin imagen de fondo) y las
  barras superior e inferior.
- Pone el texto en `#F5F5F5` (contraste 19,6:1 medido en píxeles) en la red, el silencio, la
  batería, el estado, la notificación, el subtítulo y el emoji clásico, que está oculto.
- El aviso de batería baja conserva su fondo rojo y su texto blanco.
- No cambia `LcdDisplay`, ni `expressions-1`, ni otras placas, ni los ojos, los tiempos o el
  regulador.

**Captura** (`docs/esp32s3-voice-expressions-2/chrome-before-after.png`). De izquierda a derecha:
tema claro como en la candidata anterior, tema claro con la corrección y tema oscuro con la
corrección.

**Pruebas de host.**

- La clase base simulada construye ahora las mismas barras y etiquetas que `LcdDisplay` y aplica
  los estilos del tema igual que su `SetupUI` y su `SetTheme`.
- **`chrome`, en las dos variantes**, con temas claro y oscuro, en reposo, escuchando y hablando,
  con subtítulo y con notificación:
  - En `expressions-2`, el fondo dominante de las dos barras es `0x0000` y el texto más claro es
    `#F5F5F5`, con contraste ≥ 15:1 (medido 19,6:1).
  - En `expressions-1`, las barras siguen el tema: blanco con texto negro, o negro con texto
    blanco.
- **Estabilidad.** En 120 fotogramas con la cara animándose y el tema alternando, los puntos de
  control de las dos barras siguen negros.
- **Sin coste repetido.** 20 cambios de tema tras el primero de cada uno no hacen ninguna
  asignación. Con la pantalla asentada, 10 s sin cambios no envían ningún píxel.
- **Sensibilidad.** Dos mutaciones hacen fallar la suite: no reaplicar tras `SetTheme` y dejar el
  subtítulo con el color del tema. Quitar la opacidad completa de las barras no falla, porque con
  todo negro debajo el 50 % de negro sigue siendo negro; es una mutación equivalente.
- **Suite de host completa:** 426 tests, `OK (skipped=5)`.

**Compilación** (mismas opciones que la candidata; `sdkconfig` idéntico; sin warnings):

| Imagen | `xiaozhi.bin` | ELF |
|---|---|---|
| **`expressions-2` corregida (candidata)** | `69f1891eb639694cd56b2680fe65945c699f3bfb42e1131da69b0c5127e8f335` (2 646 096 B) | `6d8bcd69de5fa77126ac49323e5e86264d446e714370622dd83f82aac895242d` |
| `expressions-2` anterior | `25a73e46…` (2 645 776 B) | `230f9184…` |
| `expressions-1` desde este árbol | `ec73d4194c8eea93f87dc4868345fd93c9e5ca9d59af44137b62cf0c9f38d69b` | `4269955072f66b02eeb1b00fc91e5aff12d81332db0db83e60add5e79754d0cf` |

El `map` de la candidata tiene SHA-256 `20d63039ffde0f58d61336d414ec79eddae4eb722d982cf9c7b8f4a21a579012`.

**Alcance frente a la candidata anterior (mismo worktree).**

- **Objetos:** solo difieren `expression_display.cc.obj`, `libmain.a` y los descriptores de app y
  bootloader.
- **Funciones:** solo difieren `ExpressionDisplay::SetupUI()` y `SetTheme()`, y se añade
  `ApplyDarkChrome()`. Lo demás son funciones del blob Wi-Fi/PHY y del arranque que se desplazan.
  Audio (173 funciones), kernel (102) y red (259) son idénticos.
- **Tamaño:** +312 B de código y +320 B de imagen. RAM estática sin cambio.
- **`expressions-1` desde este árbol:** ninguna función propia cambia; solo se desplazan las del
  blob Wi-Fi/PHY.

**Por confirmar en el panel.** La legibilidad con el brillo al 10 % en los dos temas, y que la barra
inferior se vea bien con subtítulos largos (se desplazan en una sola línea).

## 11. Subtítulos con saltos de línea: diagnóstico y corrección

Commit funcional `b963a3c9f612aa1fd9f5ff0de940c0ab3be394c5`.

**Incidencia (observación del usuario).** Durante una búsqueda, una respuesta larga apareció como
puntos blancos aparentemente aleatorios, del color del texto, repartidos en unas dos líneas.

**Evidencia de los logs UART (solo lectura, 144 mensajes de las tres capturas).**

- UTF-8 válido en todos, y ningún carácter sin glifo en `font_noto_sans_basic_16_4`. Los únicos no
  ASCII son `¡¿áéíñóú`.
- El más largo tiene 194 bytes.
- Exactamente 4 mensajes llevan `\n\n`. Son respuestas de la herramienta de búsqueda, y los cuatro
  son los únicos que se recortan en la reproducción.

**Causa (reproducida con LVGL real y la fuente de la placa).**

- El subtítulo del estilo por defecto (`LcdDisplay`, sin multilínea) es un label con
  `LV_LABEL_LONG_SCROLL_CIRCULAR` y altura según su contenido, dentro de una barra de altura fija
  (23 + 16 = 39 px).
- Con `\n\n` el label pasa a tres líneas (69 px), queda centrado en y = −15 y la barra lo recorta.
- Solo quedan visibles el 34 % inferior de la primera línea y el borde superior de la tercera.
- Los 328 píxeles visibles coinciden uno a uno con píxeles del texto completo sin recortar: son
  fragmentos de las letras reales.
- Descartado como causa:
  - **Glifos ausentes:** se dibujan como recuadros vacíos, que tienen otro aspecto.
  - **Buffers:** el texto se copia en cada paso y el label conserva su propia copia; ASan no
    detecta nada.
  - **La cara:** resultados idénticos sin cara, con `expressions-1` y con `expressions-2`.
- Es comportamiento de XiaoZhi base. En host se reproduce igual en `expressions-1`, en
  `expressions-2` y sin cara.

**Corrección (solo `ExpressionDisplay`, solo con `CONFIG_SPUC_EXPRESSIONS_OVAL`).**

- `spuc::ToSingleLine` (`single_line_text.h`) entrega al label una copia en la que cada tramo de
  `\r`, `\n` o tabuladores se convierte en un solo espacio. No añade ninguno al principio, al final
  ni junto a un espacio ya existente.
- El resto de bytes no cambia, así que se conservan el UTF-8 y el orden de las palabras.
- Un texto sin saltos se devuelve tal cual, con el mismo puntero y sin copia. El texto del llamante
  no se modifica.
- La copia vive en `chat_line_`, protegida por el lock del display. Conserva su capacidad, así que
  no vuelve a asignar memoria cuando ya ha alojado el texto más largo. No añade trabajo por
  fotograma.
- `RemoveChatMessage` normaliza igual antes de comparar, de modo que la retirada sigue coincidiendo.
- Un texto formado solo por saltos queda vacío y la barra se oculta, igual que con `""`.
- `Application`, `ScreenUpdates`, `LcdDisplay`, los protocolos, el audio y `expressions-1` no
  cambian.
- El desplazamiento horizontal de los textos largos se mantiene.

**Pruebas.**

- **Unitarias** (`test_chat_label.SingleLineTextTests`): `\n`, `\r\n`, `\r`, tabuladores, párrafos
  vacíos, espacios existentes y UTF-8 con acentos, cirílico, chino y emoji. También que la entrada
  no se modifique, que la función sea idempotente y que no asigne memoria tras calentarse.
- **Barra real** (`chat_label`, en base, `expressions-1` y `expressions-2`):
  - matriz de ASCII, acentos, Unicode y emoji de 100 a 2000 caracteres, con y sin saltos;
  - `fragments`, que prueba que los puntos son píxeles de las letras;
  - `normalized`: todos los casos quedan en una línea visible al 100 % con los mismos caracteres en
    el mismo orden, y un texto sin saltos se dibuja con píxeles idénticos.
- **`ExpressionDisplay`** (`subtitles`):
  - en `expressions-2`, el label recibe la línea normalizada y la retirada con el texto original
    coincide;
  - en `expressions-1`, el texto llega sin cambios.
- **Captura:** `docs/esp32s3-voice-expressions-2/subtitles-before-after.png`. De arriba abajo: la
  incidencia a los 0 s y a los 2,5 s, la corrección a los 0 s y a los 2,5 s (desplazándose), y un
  texto UTF-8 normalizado.
- **Sensibilidad:** cuatro mutaciones hacen fallar la suite: sin normalizar al mostrar, retirar
  comparando con el texto sin normalizar, conservar `\r` y meter dobles espacios.
- **Suite de host completa:** 433 tests, `OK (skipped=5)`.

**Compilación** (mismo `sdkconfig` que la candidata anterior, sin warnings):

| Imagen | `xiaozhi.bin` | ELF |
|---|---|---|
| **`expressions-2` (candidata)** | `f3fd98717f8c659af7d8877dd4953a3f814d2aafc060e0773527e544cba0a1e1` (2 646 352 B) | `9935907cfda746e926f08585222ebfc7c8f8c04c12bf1edc9434caf3cdda306e` |
| `expressions-1` desde este árbol | `725a9d1dbbc86c0eaa84997f58a1f65eea28e7794bc5fe79f3fc748c3e643959` | `49efaf6a35ee5779dfad12f44d5eaa18bb3aef5b7f1dc0900f7ebf7d1c9a605c` |

El `map` de la candidata tiene SHA-256 `c4928b057411987f7fe87d37c1e4095794f4b821107b6909384f7b674cebf459`.

**Alcance frente a `69f1891e…`.**

- **Objetos:** solo difieren `expression_display.cc.obj`, `spuc_s3_board.cc.obj` (porque cambia el
  tamaño de `ExpressionDisplay`), `libmain.a` y los descriptores.
- **Funciones:** se añaden `ToSingleLine` y `RemoveChatMessage`. Las funciones de `ExpressionDisplay`
  cambian por el desplazamiento de sus miembros. Audio (173 funciones), kernel (102) y red (259) son
  idénticos.
- **Tamaño:** +260 B de código.
- **`expressions-1` desde este árbol:** 0 funciones distintas.

**Hallazgo secundario, sin corregir.** XiaoZhi pide la duración del desplazamiento con
`lv_anim_speed_clamped(60, 300, 60000)`, pero LVGL limita esa codificación a 10 230 ms. Un subtítulo
muy largo se desplaza entonces demasiado rápido para leerse: 2000 caracteres van a unos 1 500 px/s.
En los logs, el subtítulo más largo es de 194 bytes.
