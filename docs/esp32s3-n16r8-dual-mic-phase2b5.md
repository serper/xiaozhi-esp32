# Fase 2B.5 — preparación del diagnóstico de filas

Fecha: 2026-11-17. **Preparación completada; una instalación posterior autorizada y verificada.
Franja fija confirmada entre tamaños y tras ciclo frío; colores y coordenadas exactas pendientes.**
Se parte del [informe 2B.4](esp32s3-n16r8-dual-mic-phase2b4.md), incluida su
corrección visual: líneas negras alternas fijas en aproximadamente 24 filas
superiores, también antes de LVGL. No se supone un defecto físico del módulo.
La variante actualmente instalada y sus artefactos anteriores se conservan.

## Configuración independiente

Variante `spuc-s3-n16r8-dualmic-st7789-row-diagnostic`, del directorio de placa
`custom/spuc-s3-n16r8-dualmic-st7789`, con identidad de familia conservada.
Activa `SPUC_ROW_DIAGNOSTIC`, LCD diagnostic, slow SPI y mode3. No activa
latency diagnostics. Mantiene SPI2 **modo 3, 1 MHz**, MOSI8, CLK9, DC12,
RESET13, BLK10, CS no utilizado, 240×240, RGB565/RGB, inversión activada,
offsets 0,0, sin espejo/rotación y el mismo PWM.

Se conserva exactamente la ruta reset → init ST7789 del SDK → inversión.
Tras restaurar BL se ejecuta la secuencia directa, antes de crear SpiLcdDisplay,
LVGL y las tareas de audio. Después se entrega el panel a la UI habitual.
No se modifican comandos ST7789, GPIO ni parámetros acústicos.

Archivos de esta fase:

| Archivo | Cambio |
| --- | --- |
| Placa: row_diagnostic.h | Generación RGB565, bandas y números 3×5 sin dependencias gráficas |
| Placa: row_diagnostic.cc | Secuencia A–D, memoria DMA y esperas reales |
| Placa: spuc_s3_board.cc | Selección del nuevo diagnóstico antes de LVGL |
| Placa: config.json | Variante independiente con los parámetros ya validados |
| main/Kconfig.projbuild | Una opción dependiente del diagnóstico LCD, modo 3 y 1 MHz |
| scripts/tests/test_spuc_rows.py y fixtures/spuc_rows_driver.cc | Pruebas de código real y DMA diferido |
| scripts/tests/test_spuc_dualmic.py | Expectativa de selección de la sexta variante |
| README de placa e informe | Procedimiento y límites |

La opción Kconfig es la única ampliación de configuración compartida necesaria
para que el build seleccione esta función; está limitada a esta placa. No se
modifican componentes comunes de display, motores AFE, códecs, rutas de audio,
colas, prioridades ni protocolos. Tampoco se modifica el otro patrón RGB.

## Secuencia de patrones

Los tiempos son de **imagen completa estable**, desde READY; al dibujado se
suma el tiempo de transferencia a 1 MHz, alrededor de un segundo por pantalla.
Son estimaciones de preparación, no tiempos físicos medidos en este firmware.
No se imprimen filas: únicamente BEGIN, READY con número de transferencias y
tiempo agregado, errores/omisión y fin de secuencia.

| Paso | Imagen | Transferencias | Tiempo estable |
| --- | --- | ---: | ---: |
| A rojo | F800 en toda la pantalla | 30 × 8 filas | 2 s |
| A verde | 07E0 en toda la pantalla | 30 × 8 filas | 2 s |
| A azul | 001F en toda la pantalla | 30 × 8 filas | 2 s |
| A blanco | FFFF en toda la pantalla | 30 × 8 filas | 2 s |
| A negro | 0000 en toda la pantalla | 30 × 8 filas | 2 s |
| B | Blanco/azul alternados cada ocho filas | 30 × 8 filas | 6 s |
| C | Campo blanco, marcas rojas Y=0,8,…,232 y números Y | 30 × 8 filas | 10 s |
| D1 | Exactamente la imagen C | 240 × 1 fila | 6 s |
| D8 | Exactamente la imagen C | 30 × 8 filas | 6 s |
| D240 | Exactamente la imagen C | 1 × 240 filas, si cabe | 6 s |

En C/D las etiquetas 000,008,…,232 se dibujan con dígitos 3×5, a X=4…14,
dos filas debajo de cada marca. Su altura de cinco píxeles cabe dentro de la
banda de ocho filas. Son pequeñas: las marcas sirven para contar las filas
intermedias si no se leen todos los dígitos. Sólo los dígitos introducen negro
a la izquierda; no hay franjas negras intencionadas de ancho completo en C/D.
Las coordenadas son lógicas del panel, referidas a su borde superior.

La secuencia suma 44 s de retención más aproximadamente diez segundos de
transferencias. Si el cuadro completo se omite, son 38 s más nueve dibujados.
No hay repetición automática: después arranca la UI. Un reinicio o ciclo de
alimentación futuro repetirá la secuencia sin requerir otra instalación.

## DMA y límites de memoria

A–C y D1/D8 reutilizan un buffer **DMA interno de 3.840 B**, suficiente para
ocho filas RGB565. D1 utiliza sólo sus primeros 480 B. Se libera antes de
intentar un buffer interno DMA de **115.200 B** para D240. No se mantienen ambos
a la vez, no se requiere un framebuffer en PSRAM ni se aumenta un buffer de audio.

Si D240 no puede reservarse, se registra `SKIP D FULL FRAME`, tamaño requerido
y mayor bloque DMA disponible, y se continúa a LVGL. Eso es una comparación
parcial documentada, no un éxito del cuadro completo. Un error de transferencia
detiene el arranque mediante ESP_ERROR_CHECK para conservar evidencia del fallo.

Cada draw_bitmap se sigue de `esp_lcd_panel_io_tx_param(io,-1,nullptr,0)`, la
barrera de finalización ya verificada en IDF 6.0.3. Sólo entonces se modifica o
libera su buffer. No se registra un callback que compita con LVGL; LVGL todavía
no existe. Todas las ventanas son [0,240) × [y,y+count), nunca incluyen Y=240.

## Verificación local

Se ejecutó el código real de la secuencia con I/O simulado cuyo DMA sólo lee
el buffer al llegar a la barrera. Los tests verifican:

- Los cinco colores RGB565, alternancia de ocho filas, marcas y bits del número.
- Todos los píxeles de 240×240; conversión de bytes y posiciones válidas.
- Cobertura ordenada sin huecos/solapes ni coordenadas fuera del panel.
- Guardas antes/después de cada reserva y tamaños 3.840/115.200 B.
- Prohibición de reutilizar/liberar buffers con DMA pendiente.
- La misma huella de imagen C en D1/D8/D240, cambiando sólo el tamaño de región.
- 10 pantallas completas, 2.400 filas, 481 transferencias y tiempos de retención.
- Fallo simulado de reserva D240: nueve pantallas, 2.160 filas y 480 transferencias,
  sin fugas ni una falsa transferencia de cuadro completo.

Suite afectada `test_spuc*.py`: **5 tests, sin fallos ni omisiones**, 3,870 s.
Incluye los 23 escenarios de códec existentes, GPIO/modos previos, selección
de seis variantes y el test nuevo con dos rutas de memoria. C++23, UBSan,
-Wall/-Wextra/-Werror y comprobaciones de guardas activos. No sustituye una
medición eléctrica ni una observación física del panel.

No se repite la suite global ni C3/P4: no cambió runtime compartido; las
regresiones anteriores se conservan y no se presentan como nuevas ejecuciones.
Los C/C++ tocados se formatean con .clang-format; se comprueba git diff --check.

```sh
source $IDF_PATH/export.sh
python scripts/build.py custom/spuc-s3-n16r8-dualmic-st7789 \
  --name spuc-s3-n16r8-dualmic-st7789-row-diagnostic --language es-ES \
  --wake-word wn9_alexa --build-options-json '{"aec_mode":"device"}'
PATH=/tmp/spuc-host-tools/bin:$PATH python3 -m unittest discover \
  -s scripts/tests -p 'test_spuc*.py' -v
```

**Compilación final correcta con ESP-IDF 6.0.3**, build canónico y empaquetado
sin warnings C/C++. Una fábrica create_board; image-info confirma ESP32-S3,
checksum y hash válidos. Los cinco segmentos del combinado coinciden byte a
byte con flasher_args. La aplicación cabe en el slot 0x3f0000, con 37 % libre.

| Archivo archivado | Bytes | SHA-256 |
| --- | ---: | --- |
| xiaozhi.bin | 2600080 | `8c2d8d171f45099a8b5e3734480d73fd484f6aea764735cd17fb21e693aa073d` |
| merged-binary.bin | 9603124 | `965414654779b9a4bc18e90117c846d5c0566687bdc1f77f12e66a1b5015b269` |
| xiaozhi.elf | 29739440 | `bba248b59c680aca2b873084faa9cc79af275a7f0e959558ff2acccb027b6f7d` |

Copia estable: `tmp/phase2b5-evidence/row-artifacts/`, con ELF/map, sdkconfig,
lock, bootloader, tabla, assets y argumentos. El build actual representa esta
variante de filas; el firmware instalado sigue siendo el de fase 2B.4.
No se debe usar el combinado para una futura actualización que preserve NVS.

DIRAM enlazada: 152.465 B de 341.760 B, igual a la variante LCD anterior;
189.295 B restantes en mapa, no equivalentes a heap libre. Los 3.840/115.200 B
DMA del diagnóstico se reservan durante boot y su disponibilidad real sigue
pendiente de ejecución. Los artefactos archivados 2B.2 y las dos variantes LCD
2B.3 se revalidaron contra sus índices y permanecen intactos.

Logs: build.log, host-tests.log, rows-tests.log, image-info.log, symbols.txt
y size.log. El manifiesto final registra fuentes, metadatos y hashes; no contiene
resultados físicos inventados. No hubo ninguna llamada al puerto serie.


## Procedimiento físico pendiente de autorización

Primero autorizar expresamente **una instalación de esta variante concreta**.
Antes de escribir, revalidar S3/MAC/USB y puerto libre, manifiesto y tabla real;
escribir únicamente aplicación en el offset generado, conservando NVS, registro,
Wi-Fi, assets, bootloader y OTA. No usar combinado ni erase-flash. No se ejecuta
nada de esto en la preparación.

Con el usuario preparado para mirar, capturar raw con timestamps y reiniciar.
Solicitar una hoja de observación para cada paso:

| Paso | Filas negras exactas / rango Y | ¿Alternan? | ¿Mismo lugar? | Observaciones |
| --- | --- | --- | --- | --- |
| A rojo / verde / azul / blanco / negro | Pendiente | Pendiente | Pendiente | En negro pueden quedar ocultas |
| B ocho filas | Pendiente | Pendiente | Pendiente | Comparar transiciones cada 8 filas |
| C números | Pendiente | Pendiente | Pendiente | Contar desde 000 y marcas 008/016/024 |
| D1 / D8 / D240 | Pendiente | Pendiente | Pendiente | Verificar READY o SKIP en log |
| Ciclo completo de alimentación | Pendiente | Pendiente | Pendiente | Mismo cableado y voltajes |

La respuesta humana se debe asociar al nombre del patrón y su ventana, no sólo
al estado final LVGL. Si resulta difícil observar todo de una pasada, repetir
mediante reinicio sin reflashear, con autorización/observación coordinada.
Después apagar todas las fuentes que mantengan alimentado al módulo y al S3,
incluido USB cuando corresponda, y volver a alimentar con exactamente la misma
configuración. Este paso humano se realizará en la prueba posterior; no se ha
simulado un apagado completo con un simple reset EN.

Criterio de interpretación: dependencia del color, tamaño de región o ciclo
frío respalda mecanismos distintos y debe conservarse como observación, no
como diagnóstico automático de panel dañado. Si persisten las mismas filas
con todos los tamaños y colores, capturar CLK/DC/MOSI/RESET y comparar bytes y
ventanas antes de atribuirlo al hardware. No cambiar init, offsets o SPI durante
esta comparación. No declarar reparación hasta observar una imagen uniforme.

## Estado

**Preparación y compilación completadas; autorización recibida e instalación única verificada.**
Las cinco conclusiones
físicas exigidas (Y exactas, color, tamaño SPI, ciclo frío e hipótesis respaldadas)
permanecen pendientes: aproximadamente 24 filas no equivale a una medida exacta.
Durante la preparación no se accedió a /dev/ttyACM0 ni se escribió flash.
La instalación posterior autorizada se documenta abajo. Sin push/merge ni cambios en Waveshare.
Evidencias, artefactos y manifiesto se guardan en `tmp/phase2b5-evidence/`,
ignorado por Git; los informes y tests son fuentes, no evidencias binarias.


## Instalación y primera ejecución posteriores a la preparación

Tras autorizar el usuario la variante, se verificaron puerto libre, USB
1a86:55d3/serie <USB_SERIAL>, ESP32-S3 y MAC <MAC_ESP32>, flash 16 MB,
PSRAM integrada 8 MB, hashes archivados y tabla real idéntica. Aplicación en
0x20000 según mapa, con SHA 8c2d8d171f45099a8b5e3734480d73fd484f6aea764735cd17fb21e693aa073d.

Se escribió una sola vez la aplicación de row-artifacts y se verificó su digest
independientemente. Los 24.576 B entre 0x9000 y 0xefff leídos antes/después
coinciden byte a byte: NVS y datos OTA preservados. Sin escribir assets,
bootloader, tabla o combinado, sin erase-flash, recompilar o repetir la escritura.
El usuario respondió «listo» antes del reinicio normal coordinado.

Captura desde EN: 22:21:18–22:23:07 UTC del 17 de noviembre de 2026
(23:21:18–23:23:07 Madrid), 109,199 s, con raw y timestamps. ELF de arranque
bba248b59..., configuración modo 3/1 MHz confirmada. Diez READY de patrón:

| Paso | READY, ms desde boot | Transferencias | Tiempo de dibujado, µs |
| --- | ---: | ---: | ---: |
| A rojo | 1.298 | 30 | 937.080 |
| A verde | 4.228 | 30 | 937.032 |
| A azul | 7.158 | 30 | 937.030 |
| A blanco | 10.088 | 30 | 937.031 |
| A negro | 13.018 | 30 | 937.031 |
| B bandas | 15.948 | 30 | 938.215 |
| C números | 22.898 | 30 | 955.349 |
| D filas individuales | 33.898 | 240 | 1.005.554 |
| D grupos de ocho | 40.848 | 30 | 955.334 |
| D cuadro completo | 47.788 | 1 | 948.470 |

El cuadro completo obtuvo memoria y se ejecutó; no hubo SKIP. Fin de secuencia
a 53.788 ms; MQTT conectado e idle a 67.928 ms. No hay excepción ni watchdog.
Estos logs prueban ejecución/transferencias, no uniformidad visual.

Se cerró la captura y se comprobó puerto libre. Se solicitó al usuario cortar
todas las fuentes, esperar unos diez segundos y reconectar igual, sin abrir
el monitor ni emitir EN durante esa segunda pasada. La observación de color,
coordenadas, bloques y ciclo frío se incorporará con sus respuestas. No se
presenta el reset inicial como apagado completo.


### Punto de espera de observaciones

Se han solicitado las observaciones de colores y coordenadas Y, comparación
D1/D8/D240 y persistencia después de cortar todas las fuentes de alimentación.
Al cierre de esta actualización aún no se han recibido esas respuestas.
No se da por realizado el ciclo frío ni por medidas las filas exactas.
El diagnóstico y su criterio de aceptación siguen pendientes de esa evidencia;
no se declara ni reparación ni defecto físico del panel.


## Observaciones humanas recibidas después de la captura

El usuario comunica:

- «Las líneas aparecen hasta la que pone 040, el número ya sale bien».
- En D1/D8/D240: «La franja está siempre exactamente igual, como si esas
  líneas estuviesen muertas».
- Tras el ciclo completo de alimentación solicitado: «Es exactamente igual
  que antes».

Esto amplía la estimación inicial de unas 24 filas: el límite se sitúa ahora
cerca de la marca 040. **No se establece Y=39 ni Y=40 como última fila negra**:
los dígitos 040 se dibujan en Y=42…46, mientras la marca roja está en Y=40.
Que el número se lea bien no confirma por sí solo que la marca ni todas las
filas anteriores estén bien. Primera fila, última fila y paridad exactas siguen
sin medirse. Se solicitó aclaración de marca frente a dígitos y de colores.

La invariancia visual entre 1, 8 y 240 filas, cuyas transferencias se verificaron
en el log, no respalda que el tamaño de transferencia sea la causa del defecto.
La persistencia tras cortar alimentación no respalda una anomalía transitoria
que se elimine con un arranque frío. Estas comparaciones no descartan todos los
fallos SPI ni la configuración interna ST7789: se conserva la misma inicialización
en todas las pruebas. La descripción «como muertas» es una observación humana,
no una confirmación de daño físico.

El defecto anterior a LVGL, fijo respecto a las filas y estable entre métodos
orienta el siguiente diagnóstico hacia direccionamiento/configuración interna
panel y hardware, contrastando primero el bus y las ventanas escritas. No se
cambia código, cableado, voltaje, offsets o comandos ni se realiza otra instalación.
La dependencia del color y las coordenadas exactas permanecen pendientes; no
se declara corregido ni completamente cerrado el diagnóstico.


### Límite inferior precisado por el usuario

Nueva observación: «La línea roja sobre el 040 tiene justo despues la última
línea negra, después ya todo está bien». Puesto que esa marca roja es Y=40,
se identifica visualmente **Y=41 como última fila negra**, con imagen normal
desde Y=42. Esta precisión sustituye la incertidumbre anterior sobre el límite
inferior. No se han medido aún la primera fila afectada, la paridad de todas
las filas ni la dependencia del color. Se trata de identificación visual con
la regla del patrón, no de una captura digital/eléctrica. No hubo nuevo reset,
flasheo ni cambio de configuración para registrar esta observación.


### Color y detalle de la marca 040 confirmados

El usuario confirma que las mismas líneas negras aparecen sobre **rojo, verde,
azul y blanco**. La dependencia del color no se observa en esos cuatro fondos;
el fondo negro no permite discriminar una fila negra defectuosa.

Precisa además que las filas inmediatamente anterior y posterior a la marca
roja 040 son negras, mientras los dígitos se ven perfectos. Con la geometría
del patrón, son **Y=39 e Y=41**, alrededor de la marca Y=40; los dígitos ocupan
Y=42…46. Esto refuerza la identificación visual de Y=41 como última fila negra,
según la observación previa de imagen normal después de ella. No establece
que todas las filas impares de 0…41 estén afectadas ni fija la primera fila.

Balance actualizado: sin dependencia visible de los cuatro colores claros,
sin cambio entre transferencias de 1/8/240 filas y persistente tras apagado
completo. No se respalda una explicación basada sólo en LVGL, segmentación
de transferencias o un estado transitorio que desaparezca con alimentación.
Continúan abiertas la configuración/direccionamiento interno del controlador,
el bus y el módulo físico; no se demuestra daño físico ni se declara reparación.
Para completar el criterio de coordenadas queda identificar la primera fila
negra y comprobar la paridad del resto. No se ha realizado otra operación
sobre el dispositivo ni cambio de firmware.
