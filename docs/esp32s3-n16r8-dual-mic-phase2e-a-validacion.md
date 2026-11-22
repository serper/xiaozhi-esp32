# Fase 2E — Instalación y prueba física A

## Resultado y límites

**A instalada y verificada mediante una única escritura. Ensayo funcional con
reservas; no aceptación completa de continuidad/calidad.** El usuario confirma
interfaz directa, conversación y música funcionales, interrupción y cierre sin
pronunciar END. Aparecen pequeños chasquidos en voz y música. No se reproduce el
entrecortado extremo de 2D bajo esta carga.

La captura principal contiene **4 pérdidas RX aisladas y 18 descartes MMR**,
ningún expired/gap MMR y cero avisos AFE/fetch_waits. El episodio MMR no se
reclasifica como intencionado por coincidir con una transición.

Al prolongar la monitorización después del límite de diez minutos, apareció
un nuevo arranque POWERON coincidiendo con reabrir UART. Se detuvo la continuación.
No hubo llamada de reset en ese lector ni watchdog registrado; su causa eléctrica
no está demostrada. Se separa del ensayo principal, sin ocultarlo ni atribuirlo
como reinicio espontáneo demostrado del firmware.

**A permanece instalada.** No se ha restaurado 2C ni instalado B, modificado
código, recompilado, hecho push/merge o alterado Waveshare. Cualquier nueva
escritura requiere autorización independiente.

## Instalación e integridad

Autorización expresa recibida: «Autorizo», para una única aplicación A después
 del preflight. Worktree `.worktrees/spuc-s3`, rama de desarrollo existente.
Se revalidaron justo antes de escribir:

- USB **1a86:55d3**, serie **<USB_SERIAL>**, puerto `/dev/ttyACM0` libre.
- **ESP32-S3 QFN56 v0.2**, MAC **<MAC_ESP32>**, flash **16 MB**,
  PSRAM integrada **8 MB AP_3v3**.
- Tabla real idéntica a A: **ota_0, 0x20000, 0x3f0000 bytes**.
- Manifiesto, índice completo y archivos de A; SKU normal de 2C y Trace desactivado.
- Aplicación 2C existente mediante verify-flash contra el archivo de recuperación.
- Recuperación 2C y respaldo original de 16 MiB disponibles y hash correcto.

Artefacto escrito, **2.601.408 bytes**:

```text
tmp/phase2e-evidence/a-artifacts/build/xiaozhi.bin
ad09877ff6e7a76213f247eaa0958579dd92cb2dd64228baaaee0a521adb992d
```

Escritura y verificación independiente correctas. Un marcador exclusivo
WRITE_ATTEMPTED impide reintentar automáticamente. Comandos reales con fechas
se conservan en `commands.txt`, bajo el directorio privado de instalación.
Equivalente con ruta relativa:

```sh
python -m esptool --port /dev/ttyACM0 --after no-reset --chip esp32s3 \
  --baud 921600 write-flash --flash-mode dio --flash-size 16MB \
  --flash-freq 80m 0x20000 tmp/phase2e-evidence/a-artifacts/build/xiaozhi.bin
python -m esptool --port /dev/ttyACM0 --after no-reset --chip esp32s3 \
  verify-flash 0x20000 tmp/phase2e-evidence/a-artifacts/build/xiaozhi.bin
```

Los **24.576 bytes NVS/OTA de 0x9000–0xefff**, releídos inmediatamente antes y
después de la escritura y antes del primer arranque, son idénticos. Sólo se
escribió la aplicación. No hubo combinado, erase-flash, escritura de tabla,
bootloader, assets ni datos OTA. Se mantuvieron Wi-Fi y vinculación existentes.

Recuperación conservada: `tmp/phase2d-evidence/installed-2c/build/xiaozhi.bin`,
SHA-256 `7ac9aed35d9f2577abf128647085bc454b198289337ba516d6fd9f7bc25c4925`.

## Captura principal y arranque

Raw UART, texto y timestamps UTC por bloque guardados en
`tmp/phase2e-evidence/physical-a/installation/`. Captura exclusiva 115200 abierta
antes del reset normal: **600,206 s**, **2026-11-18 19:17:49–19:27:49 UTC**,
**20:17:49–20:27:49 Madrid**. Último log a 597,238 s; últimos agregados a 597,218 s.
Estos cortes temporales no se presentan como idénticos.

Arranque confirmado:

- ELF **7e14fa648…**, asociado al hash de A; SKU anunciado
  **spuc-s3-n16r8-dualmic-st7789**, igual al 2C de referencia.
- PSRAM detectada e inicializada **8.388.608 B**; flash 16 MB identificada.
- ST7789 SPI2 **modo 3 / 1 MHz**, CS=NC, GPIO originales; sin patrones. El usuario
  confirma interfaz directa.
- AFE **MMR, 2 micrófonos + referencia**, AEC/SE/VAD, 16 kHz, **wn9_alexa**;
  feed **1024×3**, fetch **512×1**.
- Ingreso asíncrono: cola **12×10 ms**, 11.880 B, edad límite 120 ms;
  trabajador stack 4096, prioridad 3/core 0. Accepted avanza.
- FetchGate habilitado y Trace desactivado por el artefacto verificado;
  no hay registros StreamTrace. No existe una línea independiente de arranque
  que lea el estado interno de Gate en ejecución.
- **Un solo boot ROM en esta captura**, sin watchdog, excepciones ni reinicios.

## Pruebas reales y observaciones

| Etapa | Tiempo aproximado desde boot | Resultado |
| --- | --- | --- |
| Espera inicial | 16–145 s | RX/MMR sin pérdidas, AFE sin avisos |
| Conversaciones breves/hora | 145–187 s | Usuario confirma audio correcto y pantalla; dos goodbye/idle observados |
| Espera | 187–300 s | Sin incrementos sostenidos de pérdidas |
| Respuesta larga | 300–389 s | Historia divertida, no física cuántica; voz generalmente buena, chasquidos esporádicos y cierre correcto |
| Espera | 389–500 s | Se observa el episodio de 18 drop MMR en la ventana 382–392; luego estable |
| Búsqueda y reproducción musical | 500–576 s | Usuario confirma música, interrupción y finalización; pequeños chasquidos |
| Espera final principal | 576–600 s | Idle, contadores de pérdida estables |

La respuesta larga real fue un cuento sobre un pingüino. El contenido y la
duración difieren de las explicaciones cuánticas 2C/2D; no es un ensayo de
idéntico texto. El usuario comunica «En general se escucha bien aunque van
apareciendo algunos chasquidos esporádicos. Termina correctamente».

Sobre música/interrupción: «Se ha reproducido la música, la he podido interrumpir
y finalizar correctamente», con pequeños chasquidos tanto en voz como en música,
y cierre sin END. Se conservan las respuestas originales completas con fecha
 de recepción. No hay instante/frase exactos para cada chasquido.

Los logs muestran goodbye MQTT y retorno a idle aproximadamente a 156,648;
187,178; 389,398 y 576,408 s. No se registra END como texto TTS en la captura
principal. La interrupción musical está confirmada por el usuario; no se asigna
un instante de WakeNet que no esté inequívocamente registrado. La ausencia de
fragmentos antiguos no fue respondida explícitamente y queda sin certificar.
No se solicitó otra prueba después de detener la continuación.

## Contadores y comparación

| Medida | 2C original, 415,983 s | A principal, 600,206 s |
| --- | ---: | ---: |
| Avisos Ringbuffer of AFE is empty | 14.848 | **0** |
| fetch_waits final | 14.706 | **0** |
| RX bloques DMA | 39.646 | **58.155** |
| RX drop / gap | 2 / 2 | **4 / 4** |
| RX bad / timeout / errors | 0 / 0 / 0 | **0 / 0 / 0** |
| RX enable / disable | 1 / 0 | **1 / 0** |
| RX consumidor máximo | 52.437 µs | **52.251 µs** |
| RX wait / read / DMA máximos | 24.301 / 24.522 / 10.080 µs | **24.743 / 24.925 / 10.075 µs** |
| MMR accepted | 39.497 | **57.876** |
| MMR drop / expired / gaps | 0 / 0 / 0 | **18 / 0 / 0** |
| MMR rejected / flushed | 23 / 32 | **42 / 68** |
| MMR profundidad máxima / final | 9 / 1 | **12 / 0**, capacidad 12 |
| MMR edad máxima a dequeue | 83.019 µs | **82.869 µs** |
| Descarte inactivo / warm-up, frames/canal | 15.360 / 3.840 | **28.480 / 7.680** |

A contiene más espera y cuatro conexiones independientes, frente a dos en 2C.
No se comparan tasas brutas como si la carga fuese idéntica. En ambas hubo
pérdidas RX aisladas, no la pauta recurrente anterior a 2C; A no demuestra cero
pérdida RX. Los primeros incrementos de A aparecen en snapshots a **152,228;
162,218; 302,248 y 502,228 s**, en ventanas de nuevas sesiones. No hay marca por
bloque en A para fijar una causa o timestamp exactos.

### Episodio MMR real

A 382,228 s, drop=0 y profundidad máxima=10. A 392,218 s, **drop=18 y máximo=12**;
rejected pasa 29→33 y flushed 44→59. Esa ventana contiene la última despedida
 del relato y goodbye a 389,318 s. RX drop permanece en 3, sin nuevo salto de
hardware. Drop MMR sigue en 18 hasta el final, incluso tras la prueba musical.

Es evidencia de saturación de la cola entre captura y procesamiento/control,
no una pérdida RX de I²S en ese instante. Los 18 bloques equivalen nominalmente
a 180 ms de PCM descartado acumulado, no a un hueco acústico de duración demostrada
ni necesariamente contiguo. No se atribuyen todos los chasquidos a esa ráfaga.

Que gaps=0 y expired=0 **no anula drop=18**. Una transición de generación puede
vaciar acumulación antes de observar el salto de secuencia. La edad máxima sólo
incluye bloques dequeue registrados; no demuestra que ningún bloque descartado
o trabajo posterior haya esperado más. Sin trazas de feed/mutex/control no se
puede distinguir bloqueo vendor, planificación o control de sesión como causa.
No se cambian ni maquillan contadores.

## Incidencia al continuar UART

La primera captura terminó por su límite de 600 s. A **19:27:50,860 UTC** se
abrió un lector de continuación, sin llamada HardReset y sin enviar datos al
firmware. Su primer contenido fue un nuevo ROM boot, **rst:0x1 (POWERON)**,
seguido del ELF A y del SKU normal. Se cerró a **19:28:19,765 UTC**, 28,906 s,
en cuanto se revisó y decidió detener esa continuación.

La reapertura no resultó una operación neutra para la observación. Es compatible
con un efecto de las líneas del puente USB o del cierre/apertura, pero no se
midieron eléctricamente DTR/RTS/EN y tampoco se excluye otra perturbación de
alimentación. No se demuestra un fallo espontáneo del scheduler ni watchdog;
**sí queda registrado un segundo arranque en el conjunto de evidencias**.

Los nuevos contadores tras ese boot están separados bajo `continuation/`; no se
suman, restan ni usan para hacer desaparecer las pérdidas de la captura principal.
Hubo aproximadamente 1,54 s entre lectores; no se presume continuidad UART en
ese intervalo. No se escribieron flash ni órdenes de reset para prolongarla.
No se realizan más reaperturas o pruebas. Puerto libre al finalizar.

## Interpretación y aceptación

Hechos medidos: Gate aislado con SKU normal no produjo avisos AFE en el ensayo;
RX no se reinició periódicamente; hubo pérdidas aisladas RX y una ráfaga de
saturación MMR. Audio funcional, pequeños chasquidos y cierre correcto son
observaciones humanas, no una medición eléctrica TX.

**La regresión extrema de voz/música y el END audible de 2D no se reprodujeron
con A bajo esta carga.** Eso reduce el respaldo a Gate por sí solo como explicación
suficiente, pero no lo exonera en toda circunstancia. Quedan las trazas, el SKU
2D y posibles interacciones/cargas externas. No se ha instalado B ni probado una
misma señal de entrada/servidor idéntica.

A no tiene trazas TX por diseño. No se entregan intervalos Write/Decode, CPU por
tarea o contadores de underrun inventados ni tomados de 2D. SRAM final medida:
**144.299 B libres**, mínimo histórico **35.712 B**, menor muestra libre observada
**138.999 B**. PSRAM detectada 8 MiB; espacio libre, CPU y stack HWM no disponibles.

La prueba queda **con reservas y sin aceptación completa**: chasquidos audibles,
18 drop MMR y una incidencia de monitor/reinicio que impide afirmar ausencia
 de resets en toda la operación. Las funciones de conversación/música/cierre sí
han sido confirmadas. No se declara resuelta la continuidad ni eliminado el corte.

Siguientes pasos propuestos, no ejecutados: investigar el atasco de ingreso/control
 alrededor del cierre y estudiar la interacción del puerto sin contaminar otro
ensayo. Una futura comparación con B requiere autorización separada; no se
compensa el problema con buffers, prioridades o AEC. A sigue instalada y 2C de
recuperación sigue archivada, sin restauración automática.

## Evidencias

Directorio privado e ignorado `tmp/phase2e-evidence/physical-a/installation/`:
preflight fresco, USB/MAC/particiones, comandos, marcador de única escritura,
flash/verify, NVS/OTA antes/después, raw/log/timestamps, análisis, observaciones
humanas y continuación separada con su causa de parada. Manifiesto de integridad
independiente; el preflight anterior se conserva como evidencia histórica.
