# SPuC Voice — validación física de `expressions-1` (ojos animados)

Primera prueba física de la variante experimental
`spuc-s3-n16r8-dualmic-st7789-expressions-1`. Diseño y pruebas offline:
`docs/esp32s3-voice-expressions-design.md`.

| | |
|---|---|
| Rama | `dev/spuc-expressions` (desde `esp32s3-voice-v1.1.0`) |
| Commit funcional | `35f9b11089e79b87173c2b68ac805ed2e0b1c8fa` |
| `xiaozhi.bin` (2 645 328 B) | `aa7b3d930e3b67cb2c53ddb0ed55a7bd77217382aec529023482d2464520c66d` |
| `xiaozhi.elf` (= `app_elf_sha256`) | `deb5dbb4e82ac20b6d0ce2caefa0a80277172c862ef120e98ad61261fc2878f5` |
| `xiaozhi.map` | `c3a48760fba3613d9940ffb50dfc177d34e5bbdc7082078ea37867a4f38a9ee2` |
| Opciones | las de `esp32s3-voice-v1.0` + `CONFIG_SPUC_EXPRESSIONS=y`, `CONFIG_SPUC_EXPRESSIONS_DIAG=y` |
| Firmware anterior en el dispositivo | V1.1.0, `6e10dba783ff7c842728ec93b015d1281982a7469054cc0b38c56beaf97259f1` |

## 1. Instalación y arranque

- Comprobaciones previas: identidad del ESP32-S3, SHA-256 de la candidata y de su ELF, worktree
  limpio y código igual a `35f9b11`. El firmware instalado era la V1.1.0 (`verify-flash` y lectura
  de vuelta `6e10dba7…`).
- Una sola escritura de `xiaozhi.bin` en `0x20000`. `verify-flash` correcto; lectura de vuelta
  `aa7b3d93…`. Arranque, tabla de particiones, NVS, otadata, phy_init y assets idénticos antes y
  después; `ota_0` activo.
- La NVS difería de la copia tomada tras la instalación anterior de la V1.1.0: son escrituras del
  propio firmware durante su uso, no de esta instalación.
- Un único arranque (`rst:0x1 POWERON`, al abrir el puerto), capturado durante 1800 s. El log tiene
  un solo `rst:` y ninguna línea `E (`, Guru, backtrace, panic ni assert.

## 2. Resultados observados por el usuario

Comprobación visual y auditiva, no instrumentada:

- Audio y conversación sin diferencia perceptible respecto a la V1.1.0.
- Animaciones fluidas y reacciones instantáneas.
- Reposo: parpadeo y movimientos de mirada naturales.
- Al decir «Alexa»: reacción inmediata, ojos azules, atentos y centrados.
- Hablando: ojos verdes y medio cerrados.
- Cuando el asistente no puede responder: expresión triste.
- Sin anomalías gráficas apreciables (parpadeos, corrupción, desplazamientos o interferencias con
  textos y barras).

El usuario no menciona expresamente la cara de «pensando». En el log solo una ventana de 10 s se
cerró con la cara en ese estado (120,6 s), lo que confirma que se activó al menos una vez; su
duración y su aspecto no están verificados visualmente.

## 3. Mediciones instrumentadas

Fuente: `D2K2`, `SpucExpr`, `SpucAudio`, `SystemInfo` y la máquina de estados en el log UART. La
captura cubre 1797 s:

- **Arranque:** 0–11,2 s (hasta el primer `idle`).
- **Conversación:** 4 sesiones (63,2–161,5 s, 318,8–338,9 s, 473,6–573,1 s y 1676,9–1698,5 s),
  22 turnos y 22 transcripciones del usuario.
- **Reposo:** el resto.

### 3.1 Audio, comparado con 2K.6f (base de V1.0/V1.1)

Mismo analizador que en 2K.6f (`analyze_boot_v2.py`, copiado sin cambios salvo la comprobación de
directorio). Desde el primer wake word hasta el final:

| | `expressions-1` (1797 s, 4 sesiones) | 2K.6f arranque 1 (324 s, 1 sesión) |
|---|---|---|
| Decodificaciones Opus | 1 575; **0 lentas** (≥ 20 ms); 22,2 % interrumpidas; máx. de ventana 12,6 ms | 1 281; 1 lenta; 17,3 %; 25,9 ms |
| Codificaciones Opus | 3 856; **0 lentas**; 10,7 % interrumpidas; máx. 11,6 ms | 1 887; 1 lenta; 13,6 %; 24,5 ms |
| Codificación en escucha tranquila | 2,6 % interrumpidas (14 ventanas) | 1,7 % (3 ventanas) |
| Afinidad Opus | `oaff=1`, `chg=0` (dec 1 593 y enc 3 856 operaciones en el núcleo 1, 0 en el 0) | `oaff=1`, `chg=0` |
| `dlk` | máx. 28 µs, 0 ≥ 5 ms | máx. 28 µs |
| `encdrop` / `dfull` / `dstale` | 0 / 0 / 0 | 0 / 0 / 0 |
| MMR | 0 descartes, 4 expirados, edad máx. 120 ms | 0 descartes, 2 expirados, 110 ms |
| Desbordamientos I²S RX | 9 en 4 sesiones (2, 2, 3 y 2, cada vez al abrir la sesión) | 3 en 1 sesión (en el saludo) |
| Fetch Credits | 55 386 intentos, 0 timeouts, 19 `stale` (0,034 %) | 9 451, 0, 3 (0,032 %) |
| UDP perdidos | 2 paquetes | 26 |
| LVGL: timeouts de lock de la tarea principal (`lvto`) | 149 en 1797 s (0,08/s) | 96 en 324 s (0,30/s) |
| Espera máxima del lock LVGL | 44 ms | 1 009 ms (al arrancar) |

Carga mediana en sesión (‰ de un núcleo):

| | `expressions-1` | 2K.6f |
|---|---|---|
| `afe_ingress` | 736 | 779 |
| `opus_codec` | 173 | 256 |
| LVGL | 240 | 351 |
| `idle0` | 154 | 117 |
| `idle1` | 538 | 291 |

Lectura:

- Ningún contador de audio empeora. Opus no tiene operaciones lentas, los descartes y la MMR
  coinciden con la referencia, y la tasa de desbordamientos I²S por sesión es la misma.
- La tasa de interrupciones de Opus y la de la codificación en escucha tranquila son algo
  distintas. Las muestras son de tamaño muy distinto y no se ha comprobado si la diferencia es
  significativa.
- Los cambios de red (menos paquetes perdidos) dependen del router y de la hora; no se atribuyen al
  firmware.
- LVGL usa menos CPU que en 2K.6f (a 1 MHz el volcado hacía espera activa) y el núcleo 1 tiene más
  tiempo libre.

### 3.2 `dnspk`: audio descartado fuera de Speaking (comportamiento previo)

- 154 paquetes entre 118,8 y 127,9 s y 11 sueltos en finales de turno.
- La ráfaga de 154: el estado pasó a `listening` 0,95 s después de entrar en `speaking`
  (118,47 s), justo tras el anuncio de una herramienta del servidor. La respuesta llegó por UDP con el
  dispositivo ya en escucha y el filtro original de XiaoZhi la descartó; el subtítulo sí se mostró.
  Coincide con el momento en que el asistente «no pudo responder».
- El mismo patrón aparece en 2K.6e arranque 5 (171 paquetes, sin la cara ni el giro del display),
  y los objetos de audio, aplicación y protocolos de esta imagen son idénticos a los de la imagen sin
  la cara (sección 5 del diseño). **No se atribuye a esta iteración.** La causa (servidor o modo de
  escucha) queda pendiente y fuera del alcance de la cara.

### 3.3 Coste del display

La línea `SpucExpr: expr …` cubre 10 s cada una (179 ventanas).

- Los percentiles son el límite superior del tramo del histograma.
- Todas las duraciones son de reloj en la tarea LVGL (prioridad 1, núcleo 1). Incluyen el tiempo en
  que tareas de más prioridad la interrumpen (`afe_ingress` usa ~74 % de un núcleo en sesión), así
  que no son CPU pura.
- Los píxeles y refrescos son de toda la pantalla (ojos, subtítulos y barras), no solo de la cara.

| Fase (estado al cerrar la ventana) | Ventanas | Render p90 / máx. | Refresco p90 / máx. | Callback de volcado máx. | Espera de volcado p90 / máx. | Lock fuera de LVGL máx. | Refrescos con dibujo por 10 s | kpx por 10 s |
|---|---|---|---|---|---|---|---|---|
| Arranque | 1 | 6,4 / 14,3 ms | 12,8 / 52,4 ms | 0,8 ms | 2,0 / 2,0 ms | 4,8 ms | 115 | 979 |
| Reposo | 154 | ≤ 19,7 / 59,1 ms | ≤ 31,0 / 77,1 ms | 16,2 ms | 3,2 / 22,4 ms | 1,7 ms | 11 | 94 |
| Escuchando | 12 | ≤ 25,6 / 44,8 ms | ≤ 51,2 / 58,8 ms | 23,1 ms | 3,2 / 23,7 ms | 1,5 ms | 173 | 1 674 |
| Pensando | 1 | 12,8 / 15,1 ms | 25,6 / 31,8 ms | 9,2 ms | 3,2 / 9,3 ms | 0,7 ms | 192 | 1 786 |
| Hablando | 11 | ≤ 25,6 / 47,8 ms | ≤ 51,2 / 72,9 ms | 23,6 ms | 3,2 / 50,5 ms | 1,8 ms | 172 | 1 688 |

- **En reposo** el display está casi parado: unos 11 refrescos con dibujo y 94 000 píxeles cada 10 s
  (parpadeos y miradas), frente a unos 170 refrescos y 1,7 millones de píxeles cada 10 s en
  conversación.
- **Retención del lock** por tareas distintas de LVGL: máximo 4,8 ms (arranque) y 1,8 ms en sesión.
  La tarea LVGL mantiene el lock durante cada refresco (hasta 73 ms); la tarea principal no espera
  por ello gracias al modelo 2K.4/2K.5, y sus `lvto` bajaron respecto a 2K.6f.
- **Volcado:**
  - La duración de la callback de volcado es el tiempo de encolar la transferencia; no es la
    latencia del DMA.
  - La espera del volcado anterior (p90 ≤ 3,2 ms) es lo único observado del coste de transferencia.
  - La duración del DMA no se ha medido. Estimación teórica: unos 11 000 píxeles de un fotograma
    de ojos son 176 000 bits, ≈ 4,4 ms a 40 MHz.

### 3.4 Regulador de FPS

- 22 degradaciones a 10 FPS y 22 recuperaciones en toda la captura; 1 en el arranque y el resto en
  sesiones (14 ventanas marcadas `(slow)`: 8 hablando, 6 escuchando).
- Patrón: en conversación el p90 del refresco pasa de 25 ms, el regulador baja a 10 FPS, a los 5 s
  vuelve a intentar 20 FPS y vuelve a degradarse. Es el comportamiento diseñado, pero oscila
  durante toda la conversación. Fuera de las sesiones (y de los segundos finales de cada una) no
  hubo degradaciones.
- El usuario percibió las animaciones fluidas. No se sabe si notó los periodos a 10 FPS.

### 3.5 Memoria

- SRAM interna libre: 201 815 B al arrancar; entre 129 763 y 133 811 B después (162 muestras).
  Estable en las 3 últimas cuartas partes de la captura (±50 B): sin indicios de fuga.
- Mínimo histórico de SRAM: 33 468 B, alcanzado en el arranque. Es el mismo valor que en 2K.5 y
  2K.6f.
- **No medido:** la memoria DMA y la PSRAM libres. Esta variante no las registra por separado.

## 4. Conclusión

- Instalación y arranque correctos, sin errores. La cara se creó con 9 objetos LVGL.
- El SPI sigue a 40 MHz, modo 3, con giro de 180° y offset Y de 80.
- Opus fijado al núcleo 1.
- Ningún contador de audio empeora respecto a 2K.6f, y el usuario no percibe diferencias en audio.
- Los resultados visuales observados son los esperados del diseño.
- Pendiente para una iteración posterior, sin cambios en esta:
  1. La oscilación del regulador en conversación: subir el umbral, alargar la espera de
     recuperación o medir CPU en lugar de tiempo de reloj.
  2. Registrar DMA y PSRAM libres.
  3. Confirmar visualmente la cara de «pensando».
  4. Investigar aparte la ráfaga `dnspk`, que es previa a esta iteración.

## 5. Registros y hashes

Los registros están fuera de Git, en el worktree `.worktrees/expressions`:

- `tmp/physical/` contiene instalación, arranque, análisis y manifiesto.
- `tmp/build/on/` y `tmp/build/off/` contienen las imágenes.

| Fichero | SHA-256 |
|---|---|
| `tmp/physical/boot-1/capture/uart-001.log` | `48c5787b5c9d392c82fb3a43a1757feee06d9be9d4fac2b7a73ad624baeb59bd` |
| `tmp/physical/boot-1/capture/summary.json` | `1b20199a85f1f56421964c56aa2f416fc4624893a3f45a73a8ad89eaff3f6826` |
| `tmp/physical/fresh-preflight.json` | `22e70cc476ac3ea533f51986ca3ddfd0910fcaf10c4436a912accff5246808d8` |
| `tmp/physical/post-write.json` | `c04743b31f957c545eaa1d6f14320eeaad2f654469e725f87c7f93a5709fe021` |
| `tmp/physical/app-readback.bin` | `aa7b3d930e3b67cb2c53ddb0ed55a7bd77217382aec529023482d2464520c66d` |
| `tmp/physical/comparison/boot-1-analysis-v2.json` | `855c18987266a56973ab432d80d3e70069c416851e200232b8b2faab4ff586a8` |
| `tmp/physical/analysis-expressions.json` | `90dd8ba203edcd6c575716920c5f64cc6d419d9127949550401ca6bbd1b89070` |

Manifiestos completos en Git:

- `docs/esp32s3-voice-expressions-validation/install-SHA256SUMS`: los 43 ficheros de
  `tmp/physical/`.
- `docs/esp32s3-voice-expressions-validation/images-SHA256SUMS`: imágenes ON y OFF.

El log contiene el texto de las conversaciones y no se copia a Git.
