# SPuC Voice V1 — validación del display ST7789VW (giro 180°, SPI 40 MHz, offset Y 80)

Cierre del display de la placa `main/boards/custom/spuc-s3-n16r8-dualmic-st7789`. Parte de la
versión estable de audio `esp32s3-voice-v1.0.0` (ver `docs/esp32s3-voice-v1.0.md`) y cambia solo el
display. Rama `dev/spuc-display-rot180-spi40`; variante de compilación
`spuc-s3-n16r8-dualmic-st7789-display-rot180-spi40` (mismo `BOARD_NAME`/SKU, misma identidad OTA).

## 1. Parámetros definitivos

Fichero `main/boards/custom/spuc-s3-n16r8-dualmic-st7789/config.h`:

| Constante | Valor |
|---|---|
| `DISPLAY_SPI_HZ` | `40000000` |
| `DISPLAY_SPI_MODE` | `3` |
| `DISPLAY_MIRROR_X` | `true` |
| `DISPLAY_MIRROR_Y` | `true` |
| `DISPLAY_SWAP_XY` | `false` |
| `DISPLAY_OFFSET_X` | `0` |
| `DISPLAY_OFFSET_Y` | `80` |
| `DISPLAY_WIDTH` × `DISPLAY_HEIGHT` | 240 × 240 |
| `DISPLAY_INVERT_COLOR` | `true` (sin cambios) |
| Pines (MOSI/CLK/DC/RST/BLK) | 8 / 9 / 12 / 13 / 10 (sin cambios; sin CS) |

Condiciones de la validación física: panel conectado con cables Dupont de unos 20 cm. Funciona a
40 MHz sin corrupción visible. No se ha medido el margen de frecuencia ni se ha probado con un
cableado más largo o una PCB distinta.

## 2. Por qué hace falta el offset de 80 filas

Hechos medidos:

- Con `MIRROR_X = MIRROR_Y = true` y offset 0 (candidata 1) la imagen salía desplazada hacia arriba.
- Con `DISPLAY_OFFSET_Y = 80` (candidata 2) la imagen sale correcta, sin desplazamiento ni
  corrupción.

Explicación (modelo consistente con las dos pruebas; no se ha leído el registro del panel):

- El controlador ST7789 tiene una memoria de imagen de 240 × 320, y este módulo muestra una ventana
  de 240 × 240. Sin espejo, la ventana visible son las filas de RAM 0–239, por eso el offset 0
  servía en la versión estable (sin giro).
- El bit MY de `MADCTL` (0x80, `mirror_y`) invierte el orden de las filas de RAM. La fila `r` pasa
  a mostrarse en la posición `319 − r`, y la ventana visible de 240 filas pasa a ser la de RAM
  80–319.
- Con offset 0 la fila lógica `y` iba a la fila de RAM `y`, se mostraba en `319 − y` y solo caían
  dentro del panel las filas lógicas 80–239: 160 de 240 (la imagen aparecía recortada y movida).
- Con offset 80 la fila lógica `y` va a la fila de RAM `y + 80`, se muestra en `239 − y` y las 240
  filas caen dentro del panel exactamente una vez.
- El bit MX (`mirror_x`) invierte las columnas, pero la RAM tiene 240 columnas, igual que el panel:
  no hay desplazamiento horizontal y `DISPLAY_OFFSET_X` queda en 0.
- `esp_lcd_panel_mirror()` del driver ST7789 solo cambia los bits MX/MY y reenvía `MADCTL`; no
  modifica el gap. Por eso el offset no sale solo del espejo y hay que declararlo.

## 3. Cómo se aplica la compensación

La compensación **no** usa `esp_lcd_panel_set_gap()`. El camino real es:

1. `SpucS3Board` pasa `DISPLAY_OFFSET_X/Y` al constructor de `SpiLcdDisplay`
   (`spuc_s3_board.cc`).
2. `SpiLcdDisplay` entrega `swap_xy`/`mirror_x`/`mirror_y` a `esp_lvgl_port`, que llama a
   `esp_lcd_panel_swap_xy()` y `esp_lcd_panel_mirror()` (`esp_lvgl_port_disp.c`).
3. Si algún offset es distinto de 0, `SpiLcdDisplay` llama a
   `lv_display_set_offset(display_, offset_x, offset_y)` (`main/display/lcd_display.cc`).
4. LVGL suma ese offset al área de cada volcado (`lv_refr.c`: `area->y1 + disp->offset_y`) antes de
   llamar al flush, que acaba en `esp_lcd_panel_draw_bitmap()`.
5. El driver ST7789 suma además su propio `x_gap`/`y_gap` al área, pero aquí valen 0.

El offset se aplica, por tanto, una sola vez. Usar también `set_gap` lo duplicaría (160 filas).
El constructor de `SpiLcdDisplay` rellena de blanco con `esp_lcd_panel_draw_bitmap()` directo, sin
offset; es un relleno previo que LVGL repinta enseguida.

Pruebas de regresión (`scripts/tests/test_spuc_display_rotation.py`, clase
`PanelCompensationTests`): constantes del panel, modelo de filas (con offset 80 las 240 filas caen
en pantalla una vez; con offset 0 se pierden 80), y que el offset pasa por `lv_display_set_offset()`
sin `set_gap`.

## 4. Commits

Rama `dev/spuc-display-rot180-spi40`, sobre `release/esp32s3-voice-v1.0` (`7b04c0d3…`, tag
`esp32s3-voice-v1.0.0`):

| Commit | Contenido |
|---|---|
| `8b7b2b32b9feb2a0435379990cf2ebd2f2de21e5` | giro 180° y SPI 40 MHz; test; mensaje de diagnóstico `SpucLCD` |
| `dbbac31f6ebe7af6b36a1e887a0ee0dd92f06724` | registro de la variante en `config.json`, listas de tests y README |
| `d8f9369386c75dafb8afb6b68de85ea2d57e3171` | `row_diagnostic.cc`: el `static_assert` ya no exige 1 MHz (solo modo SPI 3) |
| `33ed1a169807dfe441efea3dc1de0f71dcf74ee2` | `DISPLAY_OFFSET_Y = 80`; test de compensación del panel |

Los commits no tocan Opus, AFE, AEC, MMR, I²S, prioridades, afinidades ni la red.

## 5. Imágenes e instalaciones físicas

Compilación con `scripts/release/esp32s3_voice_v1.py build` (ESP-IDF v6.0.3
`90f3513994c7109a23f6a60599e340ba9a5e2673`, `dependencies.lock` y `sdkconfig` de la release).

| | Candidata 1 | Candidata 2 (**definitiva**) |
|---|---|---|
| Commit de origen | `d8f9369386c75dafb8afb6b68de85ea2d57e3171` | `33ed1a169807dfe441efea3dc1de0f71dcf74ee2` |
| `DISPLAY_OFFSET_Y` | 0 | 80 |
| `xiaozhi.bin` (2 633 616 B) | `bc49139d6157ca9dedb5906e27d6dafd7b20f442c6f0a843f063971c1d3c9871` | `6e10dba783ff7c842728ec93b015d1281982a7469054cc0b38c56beaf97259f1` |
| `xiaozhi.elf` (= `app_elf_sha256`) | `8fdb80b11c3c9c4635b914a7d855a96493a7dfccd79701354a3a0583845366c3` | `4f56521de05ddef0647bb08beea3f4120a2bdc29554ab89388f91179cea89c99` |
| `xiaozhi.map` | no archivado | `aa53257c5552d0579195c5518c722b905385098ef4c91cd0d2d2018cc8e9246e` |
| Resultado físico | imagen desplazada hacia arriba | pantalla correcta |

Referencia estable: `xiaozhi.bin` `48e274723de9932e9dd6a8161fc1e1e5e5139fcdbfd6ad58c1bc758fbd14eaa9`
(ELF `43f63097f9d3c89764f360160fd62937c4121ac9fdf8c4c5ad70073af21929de`).

Comparación a nivel de función (ELF instalado contra ELF nuevo, 10 706 funciones): los grupos de
audio (173 funciones), kernel (102) y red (259) son idénticos. Entre la estable y la candidata 1
difieren 43 funciones y entre la 1 y la 2, 11: `SpucS3Board::SpucS3Board()` más símbolos del blob
WiFi/PHY y del arranque de ESP-IDF que se desplazan. No se ha confirmado a nivel de objeto que estos
últimos sean solo reubicación.

### Instalación 1 (candidata 1)

- Una escritura de `xiaozhi.bin` en `0x20000` sobre la estable `48e27472…` (comprobada antes con
  `verify-flash` y lectura de vuelta); `verify-flash` correcto; lectura de vuelta con SHA-256
  `bc49139d…`.
- Arranque, tabla de particiones, NVS/otadata/phy_init y assets idénticos antes y después.
- Un arranque (`rst:0x1 POWERON`, al abrir el puerto). Líneas del log: `ELF file SHA256: 8fdb80b11...`;
  `SpucLCD: SPI2 mode=3 hz=40000000 … offset=0,0 mirror_x=1 mirror_y=1 swap_xy=0 rotation=180`;
  `opusp oaff=1 chg=0`; sin errores ni panic.
- Artefactos (fuera de Git, `tmp/physical/` del worktree): log
  `boot-1/capture/uart-001.log`, `fresh-preflight.json`, `post-write.json`, lecturas de vuelta.
  Manifiesto: `docs/esp32s3-voice-display-validation/install-1-SHA256SUMS` (38 ficheros).

### Instalación 2 (candidata 2)

- Una escritura de `xiaozhi.bin` en `0x20000` sobre la candidata 1 (comprobada antes con
  `verify-flash` y lectura de vuelta `bc49139d…`); lectura de vuelta `6e10dba7…`.
- Regiones protegidas idénticas a las que dejó la instalación 1 y entre antes y después.
- Un arranque (`rst:0x1 POWERON`, al abrir el puerto), captura de 1800 s con 614 796 B de UART.
  Líneas del log: `ELF file SHA256: 4f56521de...`;
  `SpucLCD: SPI2 mode=3 hz=40000000 … offset=0,80 mirror_x=1 mirror_y=1 swap_xy=0 rotation=180`;
  171 muestras `opusp oaff=1 chg=0` (más 2 con `oaff=-2` antes de crear el hilo); sin `E (`, Guru,
  backtrace ni panic. El log contiene 5 líneas de transcripción del usuario (`>>`) y 11 frases del asistente (`<<`).
- Artefactos (fuera de Git, `tmp/physical2/`): log `boot-1/capture/uart-001.log`
  (`b4cac95172a824d144a5cd1b6db8412ef7b0e886212029d6f43431360fe9b8b7`), `fresh-preflight.json`,
  `post-write.json`. Manifiesto: `docs/esp32s3-voice-display-validation/install-2-SHA256SUMS`
  (38 ficheros). Resumen de hashes: `docs/esp32s3-voice-display-validation/SHA256SUMS`.

### Validación del usuario

Pantalla correcta, sin desplazamiento ni corrupción visible; conversación y reproducción de audio
correctas. Los cortes ocasionales se atribuyen a la red (router DIGI, pendiente de sustituir por
un MikroTik); no son de esta iteración. No se han comparado los contadores de audio de forma
cuantitativa con 2K.6f en esta fase.

## 6. Efecto en otras variantes

Todas las variantes de la placa comparten `config.h`: heredan 40 MHz, el giro y el offset 80. La
variante `-row-diagnostic` sigue compilando (solo exige el modo SPI 3) y se cubre con
`test_spuc_rows` en host; no se ha compilado ni probado en la placa con estos parámetros.

## 7. Tests

Suite de host completa en el commit `33ed1a1`: 383 tests, `OK (skipped=5)` (cJSON ×2, OpenSSL,
numpy/Pillow ×2, por falta de entorno). Se ejecutó con `PATH` de las herramientas de host y
`SPUC_LVGL_HOST_BUILD`; sin ellas los tests se omiten en silencio.

## 8. Reproducción

```sh
git checkout dev/spuc-display-rot180-spi40      # o el tag propuesto en la sección 9
source <esp-idf v6.0.x>/export.sh
python3 scripts/release/esp32s3_voice_v1.py build
sha256sum build/xiaozhi.bin                      # 6e10dba7… para la candidata 2
```

El descriptor de la imagen incluye hora de compilación, así que una recompilación puede diferir
en el descriptor y en el hash del ELF; se verificó que dos compilaciones consecutivas del mismo
commit dan el mismo `xiaozhi.bin`.

## 9. Punto de referencia propuesto

Tag anotado `esp32s3-voice-v1.1.0` sobre el commit documental de esta fase, sin tocar
`esp32s3-voice-v1.0.0` ni `release/esp32s3-voice-v1.0`. El código de firmware de ese commit es el de
`33ed1a1` (solo cambian documentos). Ver el informe de la fase para el comando exacto; no se ha
creado el tag ni se ha publicado nada.
