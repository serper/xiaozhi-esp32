# Fase 2F — Instalación y validación física controlada

## Resultado

**No aceptada funcionalmente.** La instalación y el arranque son correctos, pero la primera conversación reproduce audio totalmente entrecortado según el usuario. Se detuvieron las pruebas funcionales, sin respuesta larga, música ni interrupción TTS. Pantalla directa y cierre de sesión correctos.

Se conserva **2F instalada**. No hay rollback, segunda escritura, reconstrucción, modificación de código/prioridades/afinidades/buffers/acústica, push, merge ni cambios en Waveshare. La instrumentación proporciona evidencia de servicio tardío de Opus y de una espera de control que satura MMR. No se declara una causa única de la regresión ni un underrun DMA demostrado.

## Instalación única y preservación

Se leyeron íntegramente el informe 2F y su manifiesto, procesando y contrastando sus 1903 entradas. Se comprobó el hash del informe, la fuente del monitor y todos los artefactos indexados, no sólo el nombre del archivo. No se usó el preliminar.

| Verificación previa | Resultado |
| --- | --- |
| Puerto | /dev/ttyACM0 libre antes de mantenimiento/escritura |
| USB | 1a86:55d3, serie <USB_SERIAL> |
| Chip | ESP32-S3 revisión v0.2, MAC <MAC_ESP32> |
| Memoria identificada | Flash 16 MB, PSRAM integrada 8 MB |
| Firmware B previo | verify-flash independiente correcto, SHA c35d316f7a6524016355d297ce97c03d7d64e743c0469e756d3078fc4fe2bfe7 |
| Tabla real | Leída en 0x8000; idéntica a la compilada |
| Aplicación activa prevista | ota_0, offset 0x20000, tamaño 0x3f0000 |
| Recuperación 2C | Disponible, SHA 7ac9aed35d9f2577abf128647085bc454b198289337ba516d6fd9f7bc25c4925 |
| Respaldo original | 16.777.216 B, SHA e216cb7e104eca31e9ada8f59999512638e09f2de7522431825c4f44d77b2a59 |

Único artefacto utilizado:

```text
tmp/phase2f-evidence/diagnostic-artifacts/build/xiaozhi.bin
2611312 bytes
SHA-256 360d632e9d6ea9beaae811c0029f6a5d953d3e984d4f5ff4df804237dafcd086
```

Se escribió sólo la aplicación y se verificó mediante otra llamada independiente. NVS/OTA, los 24.576 bytes de 0x9000–0xefff, se leyeron inmediatamente antes y después de escribir, antes del arranque: **idénticos**. OTA también coincide con la referencia B. No se escribieron tabla, bootloader, assets o combinado; no hubo erase-flash ni reintento.

Comandos equivalentes (en los logs están las rutas absolutas, fechas y salida completa):

```sh
python -m esptool --port /dev/ttyACM0 --after no-reset flash-id
python -m esptool --port /dev/ttyACM0 --after no-reset read-flash 0x8000 0x1000 partitions-device.bin
python -m esptool --port /dev/ttyACM0 --after no-reset read-flash 0x9000 0x6000 persistent-before.bin
python -m esptool --port /dev/ttyACM0 --after no-reset verify-flash 0x20000 B-archivada.bin
python -m esptool --chip esp32s3 --port /dev/ttyACM0 --after no-reset --baud 921600 \
  write-flash --flash-mode dio --flash-size 16MB --flash-freq 80m 0x20000 2F-final-archivada.bin
python -m esptool --chip esp32s3 --port /dev/ttyACM0 --after no-reset verify-flash 0x20000 2F-final-archivada.bin
python -m esptool --chip esp32s3 --port /dev/ttyACM0 --after no-reset read-flash 0x9000 0x6000 persistent-after.bin
```

Los nombres cortos son referencias explicativas, no otra selección de artefacto. El helper operacional privado tiene marcador exclusivo WRITE_ATTEMPTED y no contiene bucle de reintento; FLASH_VERIFIED sólo se crea tras verificar aplicación y persistencia. Las aperturas de mantenimiento esptool preceden a la ventana UART; no se confunden con reconexiones dentro de esa ventana.

## Monitor y arranque

Se ejecutó `scripts/spuc_uart_capture.py` con output `tmp/phase2f-evidence/physical/capture`, max-seconds 1200, authorize-port-open y allow-planned-reset. Un propietario, una apertura de monitor, **descriptor 7 durante toda la captura**, un cierre. No se lanzó capture_follow ni otro monitor.

| Evento | UTC, 19 noviembre 2026 |
| --- | --- |
| Apertura | 00:41:43.325 |
| Primer boot POWERON observado | 00:41:43.525, antes de arm |
| Reset normal deliberado, inicio/fin | 00:42:00.584 / 00:42:00.688 |
| Boot de referencia | 00:42:00.888, antes de arm |
| Arm y marca voz breve | 00:43:23.332 |
| Stop por observación humana | 00:45:07.475 |
| Cierre | 00:45:07.484 |

Hora Madrid: UTC+1. Duración total del monitor **204,180 s**; último log del boot de referencia a **186,768 s**. Los contadores finales publicados son anteriores a ese último log. Dos boots conservados en el raw completo y **ninguno después de arm**. Sólo uno fue un reset deliberado; el POWERON al abrir queda registrado sin asignar un mecanismo eléctrico no medido. No hubo watchdog, excepción, error de lectura o reconexión.

El análisis principal selecciona explícitamente el primer boot posterior a planned_reset_end (boot número 2); no selecciona a ciegas el último ni elimina eventos del original.

Arranque confirmado:

- ELF anunciado `c667da9c4...`, correspondiente al ELF archivado SHA c667da9c431f0fd0d4c7707a4eb19edf793ea5eec71038571818bc28416578a9.
- SKU `spuc-s3-n16r8-dualmic-st7789`, igual a 2C/B.
- PSRAM 8.388.608 B inicializada; flash de 16 MB identificada antes de escribir.
- SpucLCD SPI2, modo 3, 1 MHz, sin CS, GPIO originales, RGB565/inversión/gap originales. Usuario confirma interfaz directa, sin patrones.
- AFE FD/LOW_COST MMR 2 micros+referencia, AEC/SE/VAD y wn9_alexa. Feed 1024×3, fetch 512×1, 16 kHz.
- Ingreso asíncrono de 12×10 ms, 11904 B con metadata diagnóstica, edad máxima 120 ms, stack 4096/prioridad 3/core 0. No reinicios periódicos RX.
- Publicación SchedTrace/SchedSpan/SchedTask/SchedHeap, perfiles de tareas y dos circulares activos. Gate y trazas 2D desactivados según el artefacto verificado.

## Etapas y observación humana

La revisión inicial mostró 18 tareas, slots disponibles, margen de memoria/stack y ausencia de pérdidas; se permitió **sólo voz breve**. Se advirtió un coste apreciable del publicador y que el circular TX ya estaba congelado por el sonido local de arranque.

El log registra Alexa (~100,788 s), hora (~109,688 s), respuesta, Adiós (~121,138 s), goodbye MQTT (~125,108 s) y retorno a idle (~125,248 s). El usuario respondió:

> La interfaz sale directamente. El sonido es totalmente entrecortado. Cierra correctamente.

Esto activa el criterio de parada. No se solicita explicación larga, música o interrupción; no se certifican cancelación TTS ni ausencia de fragmentos antiguos. No aparece END en el texto registrado, y el cierre está confirmado por usuario y protocolo; no se dispone de grabación externa del altavoz.

No se añadió espera después de recibir el aviso de cortes extremos. Sin embargo, entre el cierre real de la conversación y el último log hay aproximadamente **61,5 s de idle**, transcurridos mientras llegaba la observación humana: permitieron drenar los registros congelados. Esa lectura continua ya capturada no se presenta como una nueva prueba funcional.

## Seguridad, recursos y coste del observador

18 tareas por inventario, capacidad 64; `registry_full=0`, `packet_lost=0`. No se observa una tarea interna ESP-SR independiente inequívocamente identificada: la ausencia de un nombre separado no prueba que no haya trabajo privado ejecutándose dentro de las llamadas vendor.

| Recurso / medida | Resultado 2F |
| --- | --- |
| SRAM final / menor muestra libre | 131275 / 123975 B |
| Mínimo histórico SRAM publicado | 33468 B |
| DMA-capable final / menor muestra libre | 123503 / 116203 B (solapa SRAM, no sumable) |
| PSRAM final / menor muestra libre | 3570380 / 3560968 B |
| hook_max_us, cuerpo bajo lock | 3 µs |
| hook_sum_us / llamadas, último reporte | 598854 µs / 433587 |
| record_max_us final | 52001 µs |
| inventory_us | Hasta 4775 µs en las primeras muestras revisadas; detalle completo en análisis JSON |

HWM mínimos publicados: audio_input **4668 B**, afe_ingress **1868 B**, audio_afe **1868 B**, opus_codec **4392 B**, audio_output **2672 B**, sched_report **2480 B**. Son valores de esta instalación, no de B ni del frame estático del compilador. No hay fallo de memoria observado.

El publicador consume aproximadamente **4,8–12,6 % de un núcleo** entre muestras; en ventanas de conversación, ~6,3–9,8 %. Los hooks suman una cota parcial de ~0,32 % de un núcleo sobre ~185,9 s: excluye espera de lock y entrada/salida. No es el coste total del perfilador; Record y spans se cargan a las propias tareas de audio.

**record_max=52,001 ms no demuestra un lock del perfilador retenido durante 52 ms.** Su pared comienza antes de las secciones críticas y puede incluir preempción. Tampoco se debe interpretar como tiempo de CPU puro. El inventario de tareas suspende/protege el kernel durante su snapshot; la publicación UART y el flood AFE pueden alterar planificación. La degradación confirma que 2F no es un observador neutral para este ensayo; no se atribuye todavía toda la regresión a una única pieza del perfilador.

## TX: CPU frente a pared y servicio de colas

Agregados hasta la última ventana publicada:

| Operación | n | Media pared / ejecutándose | Máximo pared / ejecutándose |
| --- | ---: | ---: | ---: |
| Decode | 197 | 28,644 / 5,830 ms | 116,114 / 8,403 ms |
| Encode | 325 | 23,852 / 6,695 ms | 118,090 / 8,876 ms |
| Edad hasta inicio de decode | 197 | 771,284 ms | 1852,649 ms |
| Feed | 2689 | 40,848 / 39,133 ms | 80,140 / 52,448 ms |
| I²S write | 1182 | — | 10,208 / 0,111 ms |
| Output | 197 | 36,562 / 0,635 ms | 59,895 / 0,918 ms |
| audio_queue_mutex, spans | 1497 | — | 52,855 / 0,087 ms |
| decoder_mutex, spans | 198 | — | 0,168 / 0,042 ms |

Los máximos de pared y ejecutándose **no tienen por qué pertenecer a la misma llamada**. El tiempo ejecutándose incluye ISR y coste del observador; la edad de paquete comienza en AudioService y no en recepción física de red. No se cuentan como CPU los 1,85 s de espera en cola.

La diferencia entre 116 ms de pared y menos de 8,5 ms ejecutándose, junto con edades grandes y 67 descartes encode acumulados en los avisos, respalda servicio tardío local y competencia/bloqueo. No respalda que una escritura I²S individual bloquee 100 ms. No prueba una inversión de prioridad concreta ni identifica todo el tiempo Blocked/Ready, pues sólo hay muestras de estados y máximos de despertar.

En las ventanas de voz, decode produce, por ejemplo, 30, 27 y 50 bloques por ventanas de aproximadamente cinco segundos (incluyen límites de saludo/escucha); **no se presupone TTS continuo en cada ventana completa**. La cola decode permanece con trabajo: el circular MMR conserva a ~124,935 s monotónicos PCM encolado con **18 paquetes aún en decode**, y edades de ~1,08–1,16 s. No hay un contador exhaustivo de intentos/rechazos Receive fuera del circular congelado: no se inventa un total de paquetes perdidos.

Ejemplo del final de despedida, generación de reproducción 4:

| Monotónico µs | Evidencia |
| ---: | --- |
| 124926063 | DecodeStart id 179, edad 1082666 µs |
| 124934507 | PCM enqueue, profundidad 1; decode pendiente=18 |
| 124934679 | PCM pop, profundidad restante 0 |
| 124934714 | Output de 960 muestras, fuente no completamente cero |
| 125023942 | DecodeStart id 180, edad 1160391 µs |
| 125029832 | Decode termina: 5867 µs pared / 5330 µs ejecutándose |
| 125030553 | PCM enqueue, profundidad 1; decode pendiente=17 |
| 125030741 | PCM pop, profundidad restante 0 |
| 125030771 | Siguiente Output: **96057 µs** después del anterior, para bloques de 60 ms |

Hay paquetes pendientes durante el hueco, y el decode al que se llega dura ~5,9 ms: el retraso no está explicado por esa llamada ni por I²S exclusivamente. El circular no cubre toda la conversación ni el instante audible de cada corte. No hay detector inequívoco de underrun DMA y no se declara uno demostrado.

## Hallazgo de planificación: afinidad efectiva Opus

El inventario muestra `opus_codec` inicialmente con afinidad libre (`2147483647` en este SDK), y **afinidad 0 en la muestra de 104390594 µs**, al comenzar la conversación. Antes conserva ejecución en ambos núcleos; después comparte núcleo 0 con `afe_ingress` y captura.

- afe_ingress: prioridad base/efectiva 3, core 0; ~58–74 % de un núcleo en ventanas de voz.
- opus_codec: prioridad base/efectiva 2, afinidad efectiva 0; ~11–15 % de un núcleo en esas ventanas, sin poder usar libremente el otro núcleo.
- audio_input: prioridad 8/core 0, ~3,2–3,8 %.
- audio_afe: afinidad efectiva 1 observada, prioridad 3. Las declaraciones de creación sin fijar no garantizan esa libertad en ejecución.

El SDK local, `components/freertos/FreeRTOS-Kernel/portable/xtensa/portasm.S`, líneas ~748–756, fija la tarea al núcleo actual al usar operaciones de coprocesador cuando procede. **Inferencia respaldada por código:** el auto-pinning de coprocesador/FPU es compatible con el cambio observado. No hay evento FPU que identifique la instrucción/librería exacta ni prueba de cuál fue la afinidad de Opus en B/2C/2D. Por tanto, no se demuestra que ésta sea la única diferencia causal entre variantes.

Este dato refuerza la hipótesis de competencia en el núcleo 0 frente a un productor PCM de menor prioridad. No autoriza mover tareas ni copiar prioridades de SPuCAssistant. Tampoco se observó herencia de prioridad anómala de Opus: las muestras base/efectiva coinciden para él. Una muestra de mqtt_task pasa base 5/efectiva 18 durante arranque; es un hecho aislado, sin asociación demostrada al corte ni identificación de dueño de mutex.

## MMR: pérdidas reales y cronología del control

Últimos reportes MMR/RX a ~182,218/182,228 s:

| Contador | Resultado |
| --- | ---: |
| RX blocks / drop / gap | 16892 / 2 / 1 |
| RX bad / timeout | 0 / 0 |
| RX enable / disable | 1 / 0 |
| Máximo consumidor / wait / read / DMA | 57390 / 28108 / 28293 / 12406 µs |
| MMR accepted / drop / expired / gaps | 16826 / 1 / 2 / 0 |
| MMR rejected / flushed | 10 / 7 |
| MMR profundidad final / máxima | 1 / 12 |
| MMR edad máxima a Pop | 117615 µs |
| Descarte inactivo / warm-up | 6240 / 1920 frames por canal |
| Avisos AFE vacío / fetch_waits | 5893 / 5732 |

RX pasa a 2 drop/1 gap en la conexión inicial y permanece estable. No se reinicia periódicamente el periférico. Los eventos RX detallados de B no existen en este perfil, por lo que su instante se acota por snapshots; no se mezclan con el descarte MMR posterior. Ninguna pérdida se reclasifica automáticamente como intencionada.

El circular MMR está completo: **384 registros conservados**, ordenados por tiempo original, de 124919297 a 125147295 µs. Contiene antes y después del disparo en 125104395 µs. El contexto es el fin de la despedida y la transición speaking/listening/idle.

| Monotónico µs | Evento y significado |
| ---: | --- |
| 124937615 | Feed comienza, seq 11180, generación de cola 11; mantiene input_buffer_mutex |
| 124952655 | ResetRequest de control/cola 12, flushed acumulado 1 |
| 124964210 y posteriores | Try_lock falla mientras feed mantiene mutex; fetch sigue drenando |
| 124993586 | Fetch entra; terminará tras **97679 µs pared / 816 µs ejecutándose** |
| 125017755 | Feed termina: **80140 µs pared / 48615 µs ejecutándose** |
| 125017888 | Ingress extrae seq 11183, nueva generación 12; EOF 124956909 |
| 125017903 | Empieza ControlWait; el bloque ya no ocupa la cola pero aún no llega a AFE |
| 125091266 | Fetch anterior finalmente termina, después de haber acabado feed |
| 125091328–125091351 | Reset vendor efectivo: **23 µs**, no decenas de milisegundos |
| 125091413–125091436 | Control efectivo: ~22 µs |
| 125104389 | MmrLost: bloque antiguo **11184**, generación 12, EOF 124966906, retirado por saturación |
| 125104490 | ControlWait termina: **86586 µs pared / 204 µs ejecutándose** |
| 125104506 | Bloque ya extraído 11183 no está fresco y se descarta |
| 125104595 en adelante | Se reanuda el procesamiento de bloques posteriores de generación 12 |

Se observa, por tanto, **un mecanismo proximal concreto en 2F**: ingreso deja de drenar mientras un bloque espera control/reset, precedido por un feed largo; la cola de captura continúa llenándose y pierde un bloque. La demora principal no es computación dentro de reset_buffer. Fetch tardío y vuelta de despacho del trabajador contribuyen a la espera; sus tiempos de pared no son CPU consumida.

La edad del bloque 11183 al salir de ControlWait es ~147,6 ms, mayor que 120 ms. El siguiente bloque 11184 es el perdido por drop, con ~137,5 ms de edad al observarlo. Los dos expired y el salto de secuencias quedan separados del drop y de los siete flushed acumulados. El contador expired agrupa rutas distintas; la segunda expiración es compatible con el siguiente bloque antiguo retirado al hacer Pop, pero no se le asigna una secuencia como medición si no existe su evento específico.

Falta separar dentro del fetch de 97,7 ms cuánto corresponde a espera interna vendor, desplanificación o logging. El código privado del vendor y las muestras de scheduler no reconstruyen esa división. La ventana posterior termina ~43 ms después del disparo por su cuota de 96 eventos; solicitudes posteriores y el siguiente feed pueden quedar sin su final. Haber drenado los 384 registros **no equivale a historia ilimitada o completa de toda la transición**.

Los contadores dejan de crecer después del episodio. Que gaps sea cero no invalida drop/expired, y la falta de nuevas pérdidas RX en ese cierre no exime al tramo ingress/control.

## Cobertura y perturbación del registro

- Circular TX: **366 registros**, disparado durante sonido local de arranque a 13212613 µs por edad hasta decode (`reason=3`). Se drenó todo lo retenido. No cubre el inicio de la conversación; no se rearma ni se reinicia el dispositivo para obtener otro.
- Circular MMR: 384 registros, disparo posterior descrito; tampoco se rearma.
- Última publicación r=0: overwritten_pre=160135, omitted_frozen=83595, suppressed=1. r=1: overwritten_pre=0, omitted_frozen=243748, suppressed=205.
- overwritten_pre es historia reemplazada; omitted_frozen es actividad posterior fuera del episodio congelado, **no desbordamiento de cola PCM ni bytes perdidos UART**. La ausencia de una traza extensa de TTS limita las cronologías.
- Los snapshots de estado no cubren cada Ready/Blocked. El máximo de despertar tampoco mide cada preempción.
- Las pequeñas muestras donde ejecutándose supera pared por unos µs son efecto de bordes/overhead de medida; no se convierten en CPU negativa ni se usan para justificar una causa.

## Comparación con las referencias y conclusión causal

| Referencia | Observación física relevante |
| --- | --- |
| 2C original | Audio funcional, microcorte inicial aislado; RX 2/2, MMR 0/0/0, ~416 s |
| A | Chasquidos, cierre correcto; RX 4/4, MMR 18/0/0, ~600 s |
| B segunda captura | Explicación limpia, pequeño corte en voz previa a música; RX 3/2, MMR 0/0/0, ~340 s |
| 2D | Cortes extremos en voz y música, cierre fallido; RX 1/1, MMR 0/0/0, ~461 s |
| 2F, este ensayo | Cortes extremos ya en voz breve, **cierre correcto**; RX 2/1, MMR 1/2/0; ~204 s de monitor y 186,8 s de log principal |

No son cargas/duraciones idénticas ni una comparación estadística controlada. Frente a B, 2F cambia la instrumentación y activa el campo de inventario coreID; conserva SKU, AEC, buffers y prioridades declaradas. La severidad vuelve sin FetchGate, de modo que Gate no es condición necesaria para el entrecortado extremo. **No se declara que las trazas 2D o el SKU hayan quedado exonerados en todos los contextos.**

Respaldado: producción PCM local tardía pese a paquetes pendientes; gran diferencia pared/ejecución en encode/decode; afinidad efectiva Opus 0 y carga de ingress en ese núcleo; atasco MMR por espera de control pendiente y feed en curso. No respaldado como explicación única: reset vendor lento o escritura I²S individual de 100 ms. Abierto: causa exacta de la fijación de Opus, reparto de CPU entre librerías/ISR/observador, esperas internas fetch y efecto del logging.

No se atribuye el deterioro sólo al publicador de prioridad 1, ni se propone subir prioridades como reparación demostrada. No se han medido señalamientos eléctricos I²S o un underrun inequívoco. **2F no cumple aceptación de calidad de audio y no se continúa el protocolo escalonado.**

## Evidencias y siguiente decisión

Directorio privado e ignorado `tmp/phase2f-evidence/physical/`: instalación, NVS/OTA, comandos con UTC, raw/texto y eventos del monitor, observación humana, análisis por epoch, agregados CPU/spans, circular MMR completo conservado y extracto del SDK de auto-pinning. Los hashes de main/scripts y los cuatro archivos protegidos de Waveshare se contrastan al finalizar; informe y evidencias tienen manifiesto independiente. No se sobrescribe el manifiesto offline de preparación.

Siguiente investigación propuesta, **no ejecutada**: aislar el núcleo efectivo de Opus antes/después del primer encode y el efecto del observador, con una carga idéntica y mediciones más selectivas; abordar la espera de control detrás de feed/fetch usando esta cronología, sin ampliar buffers ni ocultar drop/expired. Una restauración de B/2C o cualquier otra instalación requiere decisión y autorización explícita. **2F permanece instalada y UART está cerrada.**
