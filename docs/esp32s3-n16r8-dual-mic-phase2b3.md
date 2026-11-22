# Fase 2B.3 — medición audio y diagnóstico SPI GMT130-V1.0

Fecha: 2026-11-17. **Una instalación de latencias 2B.2 completada tras autorización expresa;
mediciones físicas recogidas. Variantes LCD compiladas, sin instalar.**

La preparación descrita primero quedó bloqueada por aprobación. La sección
final documenta su resolución y los resultados posteriores; las referencias
a ausencia de escritura en la preparación no describen el estado final.

## Preflight e instalación de audio

Se leyó íntegramente el informe 2B.2 y se revisó el estado local sin descartar
los cambios anteriores. Se validaron todos los artefactos archivados en
`tmp/phase2b2-evidence/diagnostic-artifacts/` contra su SHA-256. No se recompiló
la variante de latencias ni se repitieron los 189 tests y regresiones C3/P4
válidos de 2B.2. Se conserva la imagen exacta prevista:

- Variante: `spuc-s3-n16r8-dualmic-st7789-latency`.
- Aplicación: `3006654ad0a0125a2c712ef26a6ec5e435f9715394a609ab91f2754b43d7b766`.
- Combinado: `d17d59795d41683789e7f91fbcea6b0ef79de9e4432a160058faa1da1e635eae`.

Inicialmente `/dev/ttyACM0` estaba ocupado por `esp_idf_monitor`, PID 222474,
configurado con target P4 y ELF del checkout original. No se detuvo ese proceso.
Tras encontrar el puerto libre, se verificó USB `1a86:55d3`, serie `<USB_SERIAL>`;
esptool confirmó ESP32-S3 v0.2, MAC `<MAC_ESP32>`, flash 16 MB y PSRAM
integrada 8 MB AP_3v3. Se leyó la tabla desde `0x8000`, longitud `0x1000`:
los bytes de la tabla coinciden con la compilación 2B.2. El respaldo anterior
sigue teniendo SHA-256 `e216cb7e104eca31e9ada8f59999512638e09f2de7522431825c4f44d77b2a59`.

La revisión automática rechazó el comando que iba a escribir sólo la aplicación
en `0x20000`. Motivo comunicado: el encargo pide preparar la instalación y
medir, pero exige autorización específica para cada variante y no expresa
explícitamente permiso de escritura de 2B.2. **El comando rechazado no llegó
a ejecutarse**, tampoco las lecturas NVS incluidas en él. No hay un intento
parcial de escritura que deba recuperarse ni un segundo intento autorizado.

Se devolvió el dispositivo desde bootloader al firmware anterior mediante EN,
con 15,16 s de captura serie. Este reinicio no instala la variante diagnóstica.
Se conserva raw, texto y timestamps en `normal-resume/`. La validación de NVS
de esta fase se basa en no haber ejecutado escritura alguna; no se presenta
como realizada la comparación NVS antes/después prevista en el comando rechazado.

La siguiente instalación requiere permiso explícito para **una escritura de
la aplicación archivada de latencias en este S3**, conservando NVS, assets,
registro y datos OTA. La variante LCD queda expresamente excluida.

## Resultados físicos del audio

| Etapa | Estado de esta fase |
| --- | --- |
| Identidad y particiones reales | Verificadas |
| Reinicio del firmware anterior | Capturado sin instalar otro firmware |
| Idle con instrumentación 2B.2 | Pendiente de autorización de instalación |
| Listening y conversación instrumentados | Pendiente |
| Música e interrupción instrumentadas | Pendiente |
| Correlación RX/AFE/mutex/CPU | Sin datos nuevos; no se atribuye causa |
| Correlación TX/Opus/colas/DMA cero | Sin datos nuevos; underrun no demostrado |

Los 101 bloques RX perdidos y los 404.859 µs de pausa son resultados anteriores
2B.1-R, no mediciones 2B.3. No se ajustaron buffers, timeouts, prioridades,
MMR, AEC ni ganancias. Tras instalar, seguir las ventanas y unidades descritas
en el [informe 2B.2](esp32s3-n16r8-dual-mic-phase2b2-latencias.md):

1. Dos ventanas idle, una conversación y retorno a idle, con marcas humanas.
2. Reproducción continua conocida a volumen fijo y una interrupción separada.
3. Contrastar incremento de drop con input_work, read, feed, afe_mutex y
   afe_feed; comparar runtime de tareas, CPU IDLE por núcleo y heap mínimo.
4. Contrastar microcortes con Opus, playback/decode, tx_write y DMA cero. Un
   descriptor cero durante silencio o cancelación no prueba underrun.
5. Detener ante excepción, watchdog, falta de memoria o degradación sostenida.

## Investigación GMT130-V1.0 e inspección previa

Antes de cambiar código se comprobó `spuc_s3_board.cc`: SPI2, modo 0, 20 MHz,
CS `GPIO_NUM_NC`, DC GPIO12 y RESET GPIO13. MOSI8, CLK9 y BLK10 permanecen.
Secuencia: reset de panel, init ST7789 del SDK, inversión y creación del
SpiLcdDisplay; éste activa DISPON. La variante de patrón ya dibuja y drena
DMA antes de crear LVGL. No hay ausencia demostrada de DISPON ni fallo de LVGL.

La [ficha del fabricante Golden Morning](https://goldenmorninglcd.com/tft-display-module/1.3-inch-240x240-st7789-gmt130-v1.0/)
identifica el modelo GMT130-V1.0 de 240×240 como ST7789. No se encontró en esa
página una secuencia de comandos ni una exigencia explícita de modo SPI que
permita afirmar que todos los módulos con esa serigrafía necesitan lo mismo.

Un [programa de prueba publicado para GMT130-V1.0](https://github.com/pitetche/teste-display-gmt130-v1.0-driver-TFT-ST7789-com-ESP32-WROOM-NodeMCU/blob/main/TEST240X240_ESP321_copy_20240620222716.ino)
inicializa Adafruit_ST7789 con SPI_MODE3. Es evidencia primaria de esa prueba,
no garantía del lote del usuario. Su rotación e inversión no se copian.
El recuerdo del proyecto Raspberry Pi es contexto humano, no identificación
eléctrica del controlador actual ni prueba de una secuencia distinta.

Modo 0 usa reloj en reposo bajo; modo 3 en reposo alto, con distinta fase.
En un módulo sin CS accesible importa también cómo se sincroniza el primer
bit tras reset. La hipótesis es de transporte/sincronización SPI, pendiente de
patrón y analizador; no se sustituyen el driver ni sus comandos por conjetura.

## Configuraciones aisladas

| Variante, sufijo | Modo | Hz | Patrón antes de LVGL |
| --- | ---: | ---: | --- |
| normal / latency | 0 | 20.000.000 | No |
| lcd-diagnostic anterior | 0 | 20.000.000 | Sí |
| lcd-mode0-1mhz | 0 | 1.000.000 | Sí |
| lcd-mode3-1mhz | 3 | 1.000.000 | Sí |

Las dos nuevas variantes comparten inicialización, panel, GPIO, CS deshabilitado,
RGB565/RGB, inversión, offsets, orientación, PWM y patrón. Sólo el modo difiere
entre ellas. Comparar modo 3/1 MHz con la normal 0/20 MHz no aislaría modo y
frecuencia; por eso se prepara el control 0/1 MHz. No se instala ninguna LCD.

Los cambios se limitan a constantes seleccionadas por Kconfig en el config.h
propio, uso de DISPLAY_SPI_MODE y log efectivo en el board, dos opciones Kconfig
dependientes de LCD diagnostic y dos identidades de variante en config.json.
Los tests comprueban GPIO, modo/frecuencia en las tres configuraciones,
patrón RGB565 y vida de buffers DMA. La UI y secuencia ST7789 permanecen iguales.

Para una comparación física futura: autorizar cada variante por separado,
comprobar patrón al arrancar y capturar RESET/DC/CLK/MOSI. A 1 MHz un analizador
modesto debe mostrar los comandos y píxeles; verificar reloj idle bajo/alto,
ventanas RAMWR y ausencia de cambios de orientación o offsets. Si ambas fallan,
medir alimentación real del módulo, RESET y selección interna CS antes de
alterar inicialización. No se prescribe un cambio de alimentación a ciegas.

## Evidencias y estado de validación

Directorio ignorado `tmp/phase2b3-evidence/`, con hashes, identidad USB/chip,
tabla real, logs de builds, pruebas nuevas y arranque del firmware anterior.
La aprobación rechazada no generó un flash.log ni WRITE_ATTEMPTED.
Los artefactos 2B.2 se conservan aparte y no se sustituyen por los LCD.

Se ejecutaron únicamente los tests afectados: `test_spuc_lcd_diagnostic.py`
(2 tests, tres configuraciones de bus) y `test_spuc_dualmic.py` (2 tests,
incluye selección de cinco variantes y los 23 casos de códec), todos correctos.
No se repitió la suite completa ni las regresiones comunes no modificadas.

Ambas compilaciones LCD completadas correctamente con IDF 6.0.3, es-ES,
Alexa y AEC local. Aplicaciones de 2.599.120 B; caben en slot 0x3f0000,
con 37 % libre. No hay warnings C/C++ en los logs finales. Se compararon los
cinco segmentos de cada combinado contra sus archivos y offsets generados.

| Artefacto | Bytes | SHA-256 |
| --- | ---: | --- |
| Modo 0, xiaozhi.bin | 2,599,120 | `49ec90535534109051be86134df6b446c0d29056db41c256d3de7ed0579552d2` |
| Modo 0, merged-binary.bin | 9,603,124 | `24e12b8789de75cee2737b056c2525638407ebe888aaad00b222226ddcd2005b` |
| Modo 3, xiaozhi.bin | 2,599,120 | `c15474ac3cc327ef01f0bd6403079b4e4d412e3fe05343e503d65886dbfccad7` |
| Modo 3, merged-binary.bin | 9,603,124 | `1778b599a457f787cf2569e7e14c635a0c7255863092eaab498a1a0f19878c2b` |

Logs: build-lcd-mode0.log y build-lcd-mode3.log. Las copias estables y sus
sdkconfig/locks/mapas están en lcd-mode0-1mhz-artifacts/ y
lcd-mode3-1mhz-artifacts/. `build/` queda con **modo 0 a 1 MHz**, no con el
firmware de latencias: para audio sólo se debe seleccionar el archivo archivado
2B.2 identificado al comienzo de este informe. No se debe flashear build/ por
costumbre ni instalar una variante LCD al autorizar únicamente la de audio.

Los hashes de Waveshare permanecen intactos. El código de audio instrumentado
no se ha cambiado en esta fase. Las nuevas opciones sólo dependen del diagnóstico
LCD de esta placa. El manifiesto registra fuentes, artefactos y logs; los datos
serie y la identidad quedan en el directorio privado ignorado por Git.

**Acción pendiente al terminar la preparación (ya autorizada posteriormente):** obtener autorización explícita de una única instalación
de la aplicación 2B.2 de latencias en el S3 verificado. Después repetir identidad
si ha cambiado la conexión y recoger las ventanas físicas. Las dos LCD quedan
compiladas, sin instalar, a la espera de permisos independientes. No se da por
completada la medición física del audio ni se propone un ajuste definitivo.



## Instalación posterior expresamente autorizada y mediciones físicas

El usuario autorizó expresamente una sola escritura de la aplicación 2B.2 con
SHA `3006654ad0a0125a2c712ef26a6ec5e435f9715394a609ab91f2754b43d7b766`.
No se recompiló ni modificó código. El archivo empleado procede exclusivamente
de `tmp/phase2b2-evidence/diagnostic-artifacts/`, no de build/ (que contiene LCD).

Se revalidaron puerto libre, USB/serie, MAC, ESP32-S3, flash 16 MB, todos los
hashes del archivo y tabla real idéntica. El offset generado sigue siendo
0x20000. Se ejecutó una sola vez:

```sh
python -m esptool --chip esp32s3 --port /dev/ttyACM0 --after no-reset \
  --baud 921600 write-flash --flash-mode dio --flash-size 16MB \
  --flash-freq 80m 0x20000 \
  tmp/phase2b2-evidence/diagnostic-artifacts/build/xiaozhi.bin
python -m esptool --chip esp32s3 --port /dev/ttyACM0 --after no-reset \
  verify-flash 0x20000 \
  tmp/phase2b2-evidence/diagnostic-artifacts/build/xiaozhi.bin
```

Hash de escritura y verificación independiente correctos. Se leyeron 24.576 B
entre 0x9000 y 0xefff antes y después de escribir, **idénticos byte a byte**:
se preservan NVS y datos OTA. No se escribió bootloader, assets, tabla ni el
combinado. No hubo erase-flash, reintento o segunda instalación.

Captura real desde EN: **21:32:06–21:38:13 UTC** (22:32:06–22:38:13 Madrid),
366,865 s. Se conservaron bytes originales y timestamps de recepción con offsets.
El arranque informa ELF `36c70207f...`, correspondiente al archivado de latencias,
MMR 3 canales, SE/AEC, feed 1024×3 y fetch 512×1. Wi-Fi y MQTT recuperados sin
aprovisionamiento. No hay excepción, watchdog ni reinicio inesperado. El puerto
quedó libre al cerrar el monitor; el S3 sigue con el firmware de latencias.

### Secuencia y observaciones humanas

| Prueba | Evidencia temporal desde boot | Observación |
| --- | --- | --- |
| Espera | Antes de 50,738 s y entre sesiones | Ventanas de referencia con WakeNet |
| Conversación | 50,738–88,318 s | Consulta de hora y tiempo; usuario: «Hecho» |
| Música | Petición desde 123,538 s; playback desde aproximadamente 143 s hasta 201,738 s | Usuario: no notó microcortes; audio bien todo el tiempo |
| Interacción posterior | 268,068–330,208 s | Usuario confirma «Sí, interrumpe correctamente» |

La confirmación de interrupción es humana. Los logs registran transiciones y
19 cancelaciones acumuladas, pero esos contadores también incluyen resets;
no se convierten en 19 interrupciones ni en una medida de su latencia. No hay
una marca precisa que identifique el instante de corte audible. No se recibieron
marcas de microcortes porque el usuario no los percibió en esta prueba.

No se invocaron herramientas de automatización desde Codex. Los mensajes del
servidor incluyen búsquedas de tiempo y música solicitadas por voz por el usuario.
La pantalla sigue fuera de esta instalación; no se empleó ningún patrón LCD.

### RX: resultado y causa que permiten sostener los datos

Último informe (365,518 s): **35.442 bloques DMA, drop=977, gap=857,
bad=0, timeout=0, errors=0, qmax=4, enable=1/0**, req=480 y dma_bytes=1280.
RX nunca se desactiva/reinicia; las pérdidas son bloques sobrescritos de su cola.
La máxima separación EOF fue 12.811 µs; no es cadencia perfectamente constante,
pero está muy lejos de las pausas de cientos de milisegundos del consumidor.

| Métrica, máximo por estado | Idle | Listening | Speaking |
| --- | ---: | ---: | ---: |
| ReadAudioData, µs | 22.929 | 11.372 | 12.650 |
| Feed del servicio, µs | 49.978 | 52.037 | 71.065 |
| Mutex de entrada AFE, µs | 30.537 | 181 | 2.235 |
| ESP-SR feed, µs | 49.890 | 51.962 | 70.847 |
| input_work, µs | 59.919 | 61.838 | 80.889 |
| input_cadence, µs | 80.887 | 452.292 | 71.515 |

En speaking, 1.952 de 2.053 llamadas ESP-SR feed superan 40 ms; media de
48,96 ms. En listening son 402 de 637; media de 42,55 ms. Las llamadas ocurren
síncronamente en el consumidor RX y exceden sus cuatro bloques de 10 ms.
**Se identifica un mecanismo causal concreto para las pérdidas recurrentes:**
la tarea no puede drenar RX mientras ejecuta ese feed largo. La espera del
mutex no explica las pausas repetidas de escucha; tampoco los resets/controles
AFE, cuyos máximos son de microsegundos en estas ventanas.

La pausa máxima de **452.398 µs** del códec no debe atribuirse al feed: ninguna
llamada instrumentada se acerca a ese valor. Los máximos de cadencia de 384 y
452 ms aparecen en ventanas que incluyen conexión/reactivación. Las transiciones
connecting→listening duraron 370 y 440 ms. El código detiene WakeNet tras detectar
y puede dejar AudioInputTask esperando bits fuera de input_work hasta iniciar
la escucha: es una explicación compatible con los datos y el código. Falta una
sonda específica de espera waitBits para demostrar su duración individual;
no se afirma un bloqueo interno ESP-SR de 400 ms ni una espera de mutex de ese tamaño.

Las pérdidas se estabilizan en idle y vuelven a crecer al procesar conversación
y música. No se declara validada captura continua, aunque el reconocimiento y
las respuestas funcionen. No se aumentaron colas, timeouts ni prioridades.

### TX, Opus y microcortes

En cinco ventanas estables de música, terminadas a 155,938, 166,278, 176,628,
186,968 y 197,308 s, hay 1.034–1.035 descriptores TX no cero por ventana y
**ningún descriptor totalmente cero**. Decode Opus máximo en esas ventanas:
9,822 ms; cada escritura TX máximo 14,644 ms. Profundidades observadas decode
y playback: máximo 2. No se demuestra underrun en esas ventanas y concuerda
con la ausencia de microcortes percibidos por el usuario.

En la sesión completa, Opus encode máximo 10,340 ms y decode 11,030 ms;
TX write máximo 32,226 ms (19,479 en idle, 32,226 listening, 18,388 speaking).
El tiempo bloqueado incluye el ritmo normal DMA y planificación; no significa
por sí mismo un retraso anómalo. No hubo errores TX ni escrituras parciales.

Sí hay DMA cero en otros intervalos y hay peticiones fuente totalmente cero.
Los ceros en silencio, transiciones y cancelaciones no se clasifican como
underruns. Sin señal continua conocida ni marcas de microcortes, no se descarta
un fallo esporádico en otra sesión, ceros parciales dentro de un descriptor o
una anomalía analógica. Estas mediciones no demuestran que el problema TX esté
corregido, sólo que no se reprodujo perceptiblemente en esta prueba.

### CPU, stacks y memoria reales

Rangos de runtime por tarea en ventanas con base válida, porcentaje de un núcleo:

| Tarea | CPU mín.–máx. | Afinidad / prioridad | Stack libre mínimo, B |
| --- | --- | --- | ---: |
| audio_input | 57,78–72,95 % | core 0 / 8 | 4.684 |
| audio_afe | 1,41–19,13 % | core 1 / 3 | 1.900 |
| opus_codec | 0–24,99 % | libre / 2 | 4.492 |
| audio_output | 0–1,42 % | libre / 4 | 2.772 |
| audio_latency | 2,08–5,10 % | libre / 1 | 2.624 |

CPU ocupada derivada de IDLE: core 0 **60,94–79,12 %**, core 1
**19,79–52,91 %**. No se observa saturación media sostenida de ambos núcleos;
esto no excluye ráfagas de desplanificación. El snapshot llegó a 9.216 µs:
la propia instrumentación tiene coste medible y puede perturbar intervalos RX.
No se confunden sus promedios con tiempos de CPU exclusivos dentro del feed.

Mínimos de heap observados: interno 33.468 B, DMA-capable 25.696 B y PSRAM
3.588.592 B. Las capacidades se solapan y no se suman. No hubo fallo de memoria.
Los valores son mínimos históricos y las métricas son agregadas por ventana;
no hay una traza de cada instrucción ni de cada sample.

### Evidencias finales y siguiente acción

`tmp/phase2b3-evidence/latency-install/` conserva identidad revalidada, tabla,
persistencia antes/después, flash y verificación, raw serie, texto, timestamps,
marcas de solicitudes/observaciones humanas, metadata de captura, análisis
por ventanas y hashes. Los binarios de persistencia están en el directorio
privado ignorado por Git. `WRITE_ATTEMPTED` y `FLASH_VERIFIED` documentan la única
instalación; la denegación previa de preparación permanece en la cronología.

No hubo cambios de fuentes, recompilaciones, push, merge ni instalación LCD
tras la autorización de escritura. Waveshare mantiene los hashes protegidos.

Recomendación: en una fase nueva, separar el drenaje RX de la llamada síncrona
costosa al AFE mediante una interfaz/cola acotada y medir su latencia y coste.
Añadir temporización específica de la espera de activación para explicar el
máximo de 452 ms sin mezclarlo con escucha estable. No ajustar prioridades ni
buffers a ciegas. Para TX, repetir sólo si reaparece el síntoma, con marca
humana precisa y señal continua conocida, antes de tocar reproducción.
Las variantes LCD siguen compiladas y requieren autorización independiente.
