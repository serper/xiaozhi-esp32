# Fase 2E — Validación física de B

## Estado de la operación

Instalación única autorizada y completada. Captura cerrada por límite de 1200 segundos. Prueba breve satisfactoria según el usuario. Una segunda captura autorizada completó respuesta larga y música/cierre, con un pequeño corte de voz observado; véase el resultado separado al final. No se ha restaurado A/2C, recompilado ni cambiado firmware funcional.

## Preflight e instalación

Dispositivo: ESP32-S3 revisión 0.2, MAC `<MAC_ESP32>`, USB `1a86:55d3`, serie `<USB_SERIAL>`, `/dev/ttyACM0`. Flash 16 MiB, PSRAM 8 MiB. Puerto libre antes de la operación. Identidad contrastada con evidencias anteriores.

Binario exclusivo: `tmp/phase2e-evidence/b-artifacts/build/xiaozhi.bin`, 2.606.640 bytes; SHA-256 `c35d316f7a6524016355d297ce97c03d7d64e743c0469e756d3078fc4fe2bfe7`. Índice y manifiesto contrastados. SKU normal idéntico a 2C, FetchGate desactivado, trazas activadas. La tabla real coincide con la archivada: `ota_0` en `0x20000`, tamaño `0x3f0000`.

Antes de escribir se verificó independientemente A instalada (`ad09877ff6e7a76213f247eaa0958579dd92cb2dd64228baaaee0a521adb992d`). Recuperación 2C disponible (`7ac9aed35d9f2577abf128647085bc454b198289337ba516d6fd9f7bc25c4925`) y respaldo original de 16 MiB disponible (`e216cb7e104eca31e9ada8f59999512638e09f2de7522431825c4f44d77b2a59`).

Una única llamada `write-flash` sobre la aplicación a `0x20000`; posteriormente `verify-flash` independiente correcto. No se utilizó imagen combinada ni erase global. Lectura de NVS/otadata (`0x9000`, longitud `0x6000`) inmediatamente antes/después: idéntica. No se escribieron bootloader, tabla, OTA ni assets. Evidencias, comandos íntegros y timestamps en `tmp/phase2e-evidence/physical-b/installation/`, incluido marcador exclusivo de intento y de verificación.

## Captura UART

Monitor preparado `scripts/spuc_uart_capture.py`, un propietario, una apertura y descriptor 7. Captura iniciada 2026-11-18 23:19:38 UTC (19 de noviembre 00:19:38 en Madrid), límite 1200 segundos. No se emplea capture_follow ni otro monitor. El control por archivos cambia etapas sin abrir UART.

Se observaron dos arranques antes de armar la ventana: uno al abrir (23:19:38.669 UTC) y otro tras el único reset normal deliberado autorizado (inicio 23:19:46.489, fin 23:19:46.593, boot 23:19:46.794 UTC). El primero no se oculta ni se atribuye a una causa eléctrica demostrada. Los eventos DTR/RTS registran peticiones/ioctls del host, no voltajes EN medidos. Los dos boots se conservan en raw y texto; los contadores principales se analizan desde el segundo boot explícitamente identificado.

Arranque: ELF B `b6c5e7caa8f0033d1ff60ff760e4e6215643acb410d8202108ae63fc8297f21c`, SKU normal; ST7789 modo 3, 1 MHz, sin patrón; AFE MMR dos micrófonos y referencia, AEC/SE/VAD/WakeNet, tarea ingress asíncrona. FetchGate está desactivado por diseño experimental.

## Interpretación prevista

Los avisos AFE vacío son esperables al recuperar el sondeo 2C. Decode mide pared, no CPU. Receive precede al rechazo por cola llena e incluye sonidos locales. Un descriptor DMA cero no demuestra underrun; FirstPcm no mide sonido analógico. Las trazas son acotadas y muestreadas; sus sobrescrituras deben cuantificarse. B no instrumenta tiempos internos completos de reset/feed/control ni un perfil scheduler completo. No se atribuirá una causa única a la regresión 2D sólo por este ensayo.

## Resultados medidos y observación humana

Captura: 1200,175 s, cierre normal por `time_limit` a las 23:39:38.563 UTC. Una apertura, un descriptor (7), un cierre y un reset deliberado; dos boots anteriores a arm y ninguno durante la ventana armada. Sin reaperturas ni monitores adicionales. Ventana armada desde 23:20:32.917 UTC; idle inicial hasta marca voz breve de 23:28:07.839 UTC. La actividad real de conversación llegó mucho después de esa marca: no se confunde la espera humana con reproducción activa.

El contador del último log del segundo arranque alcanza 1191,938 s; último reporte periódico RX/MMR a 1187,278/1187,258 s. Estos contadores no cubren necesariamente los últimos segundos sin publicación. Estado idle desde 11,638 hasta 1107,938 s, conversación hasta 1128,858 s y espera final de unos 63 s. No se solicitaron las etapas larga, música e interrupción al agotarse la ventana. No se reabrió UART para continuarlas.

Observación literal del usuario sobre la prueba breve: «Todo ha funcionado como se espera, sin ningún chasquido ni microcorte. Ha finalizado correctamente». El log confirma Alexa, pregunta de hora, respuesta, adiós, goodbye MQTT y retorno a idle. Esta observación acredita esa conversación, no música, interrupción ni ausencia de microcortes en una respuesta larga. No hay un instante audible de corte que correlacionar. La respuesta de hora del servidor y la fecha quedan en la evidencia; su exactitud no forma parte del ensayo.

| Métrica B | Resultado publicado |
| --- | --- |
| RX drop / gap / bad / timeout | 2 / 1 / 0 / 0 |
| RX bloques / máximo consumidor | 117527 / 58955 µs |
| RX máximo DMA / read / wait | 10086 / 24582 / 24374 µs |
| RX enable / disable | 1 / 0 |
| MMR accepted / drop / expired / gaps | 117469 / 18 / 1 / 0 |
| MMR rejected / flushed | 8 / 26 |
| MMR profundidad final / máxima | 2 / 12 |
| MMR edad máxima | 118773 µs |
| Avisos AFE vacío / fetch_waits | 36911 / 36759 |
| SRAM libre final publicada / mínimo | 140123 / 33468 bytes |
| Trace sobrescrituras acumuladas | 160 |
| Excepciones / watchdog / boot después de arm | 0 / 0 / 0 |

No se dispone de perfil CPU por tarea, HWM, PSRAM mínima ni tiempos internos completos de reset/feed/control en esta variante. El arranque sí identifica PSRAM de 8 MiB y AFE MMR 16 kHz, feed 1024×3, fetch 512×1, AEC/SE/VAD y `wn9_alexa`.

## Episodios RX y MMR

Antes de conectar, la espera mantenía RX/MMR drop, expired y gaps a cero. Los eventos monotónicos RX son: RxStall 1107791204 µs (28488 µs, gen 0, estado 4), RxDrop 1108112415 y 1108122408 µs (gen 0, estado 4), RxStall 1108130113 µs (58955 µs, gen 0, estado 5) y RxGap 1108130172 µs (secuencia 109632 frente a 109629). Los estados 4/5 corresponden a connecting/listening; la generación de reproducción aún era 0. No son pérdidas intencionadas demostradas. Conversión aproximada de evento a log: sumar 165,918 ms a `event_us/1000`; se conserva el timestamp original y no se ordena por la impresión tardía.

La saturación MMR aparece entre reportes 1127,468 y 1132,408 s: accepted +492, drop +18, expired +1, flushed +15, rejected +3, profundidad 0→2. Balance de ocupación según `mmr_ingress.h`: **456–457 extracciones válidas inferidas** (`492−18−15−2−expired_en_Pop`). La saturación retira el bloque antiguo ya accepted, por lo que se restan los 18 drop. El contador expired mezcla rechazos en Push (antes de accepted) y retiradas en Pop; no permite saber cuál de ambos produjo el único incremento. Esto no equivale a feeds efectivos del vendor ni demuestra su duración.

En esa ventana: speaking→listening 1128,748 s; goodbye MQTT 1128,748; cierre de canal 1128,848; idle 1128,858. Se observan InputGeneration con valores 12, 13 y 15 y generación de reproducción 4 en eventos cercanos; la traza circular ha perdido eventos y no aporta un epoch por cada descarte MMR. Los 15 flushed superan capacidad 12 y son compatibles con varias limpiezas, sin demostrar cuántos resets ESP-SR efectivos se ejecutaron. RX no presenta nuevas pérdidas en ese cierre. Los contadores de saturación dejan de crecer en los siguientes reportes y se recupera el consumo. No hubo crecimiento sostenido durante dos ventanas consecutivas.

Se registraron además tres avisos Encode queue full a 1118,208, 1120,238 y 1125,228 s. No se observaron avisos de cola decode llena. La saturación MMR es real, incluso sin FetchGate: Gate no es condición necesaria para que ocurra. La coincidencia con controles/cierre orienta la investigación, pero bloqueo de control, feed lento, backpressure y desplanificación siguen sin distinguirse. No se declara causa única ni se reclasifica drop/expired como flush o warm-up.

## TX: datos disponibles

220 Receive y Decode, Decode de pared máximo 55296 µs (media agregada ~8138 µs); PCM enqueue profundidad 1–2 y pop 0–1. Output 220 bloques; Write 1320 operaciones, máximo 12592 µs; intervalo máximo entre escrituras dentro de generación 12639 µs. FirstPcm: 4 registros, rango 3224–9691 µs (incluye sonido local, no sólo TTS). DMA: 117179 cero idle, 39 cero busy y 1279 no cero. Cero busy no demuestra underrun, y la enorme cuenta idle procede principalmente de la larga espera. Los 160 eventos sobrescritos y el muestreo impiden reconstruir íntegramente todas las generaciones.

En la carga breve observada no reaparecen intervalos de 100–155 ms ni decode de 118,7 ms registrados en 2D. Eso respalda el resultado auditivo de este tramo, sin demostrar que B sea inmune bajo música, respuesta larga o interrupción.

## Comparación y conclusiones limitadas

| Versión | Carga/duración de referencia | RX drop/gap | MMR drop/expired/gaps | Calidad humana |
| --- | --- | --- | --- | --- |
| 2C original | conversación/música/interrupción, 415,983 s | 2/2 | 0/0/0 | funcional, corte inicial aislado |
| 2D | voz/música deterioradas, 461,235 s | 1/1 | 0/0/0 | entrecortado extremo, cierre fallido |
| A | voz larga/música/interrupción, 600,206 s | 4/4 | 18/0/0 | chasquidos, cierre correcto |
| B, este ensayo | mayormente idle y voz breve, ~1191,938 s de log | 2/1 | 18/1/0 | breve sin cortes, cierre correcto |

AFE vacío: 2C 14848, 2D 0, A 0, B 36911. Sus tasas globales aproximadas son 35,69/s, 0, 0 y 30,97/s respectivamente, **sin igualar carga/estado**; no son una medida comparable de rendimiento de conversación. B recupera los avisos del sondeo y no elimina el problema AFE.

A usa Gate on/trazas off y B Gate off/trazas on; ambos SKU normal de 2C. La ausencia de extremos en una prueba breve B debilita la idea de que las trazas por sí solas produzcan siempre el fallo, pero no descarta su coste bajo carga. Interacción Gate×trazas, planificación encode/decode y diferencias del SKU/carga de 2D siguen abiertas. END no se reprodujo en esta conversación; no se le asigna una causa protocolaria.

## Integridad y siguiente ensayo (estado tras la primera captura)

Se conservan raw, texto, eventos UTC/monotónicos, resumen del monitor, instalación, observación humana y análisis derivado en `tmp/phase2e-evidence/physical-b/` (ignorado por Git). Análisis principal desde el segundo marcador ROM fijo, sin eliminar ninguno del original. Fuentes main/scripts y cuatro archivos protegidos Waveshare verificados sin cambios por SHA-256. No hubo compilaciones, cambios funcionales, push ni merge.

**Estado al cierre de la primera captura: B permanece instalada y la validación completa queda pendiente**, no aprobada ni rechazada por calidad de música todavía. Para continuar hace falta autorización de una nueva apertura UART y, si se desea arranque, reset normal; **no hace falta reinstalar B**. En la siguiente ventana, tener al usuario listo antes de iniciar el límite y capturar brevemente idle, respuesta larga, música, interrupción (preguntar expresamente por fragmentos antiguos), cierre e idle final con el mismo descriptor. Parar ante extremos, watchdog, fallo de sesión o pérdidas sostenidas. No restaurar automáticamente.


## Segunda captura autorizada: respuesta larga, música y cierre

El usuario autorizó expresamente otra captura. **No hubo otra instalación**, verify por esptool ni reset deliberado. Puerto libre comprobado con fuser e identidad USB por udev (`1a86:55d3`, serie `<USB_SERIAL>`). La vista restringida no mostraba `/dev/ttyACM0`; udev en el host sí confirmó el dispositivo esperado. Se conserva esa diferencia en `capture2-preflight/preflight.json`; no fue una desconexión física demostrada.

Se ejecutó la misma herramienta sin `--allow-planned-reset`:

```sh
$IDF_PYTHON_ENV_PATH/bin/python -B scripts/spuc_uart_capture.py --port /dev/ttyACM0 --output tmp/phase2e-evidence/physical-b/capture2 --max-seconds 1200 --authorize-port-open
```

Una apertura a las 23:42:57.295 UTC del 18 de noviembre, descriptor 7 durante toda la sesión, un cierre a las 23:48:37.402 UTC; duración 340,140 s. Se observó un boot POWERON al abrir, antes de arm, sin haber enviado reset. El ELF es el de B. Esto refuerza la asociación temporal apertura/arranque del puente, **sin demostrar el mecanismo eléctrico**. Los contadores reinician: esta sesión es un epoch independiente, no una continuación numérica de la primera. Cero boots posteriores a arm, watchdog, excepciones o errores del lector.

Marcas host: arm/respuesta larga 23:43:32.061; música/interrupción 23:45:53.701; idle-final 23:48:29.775 UTC. El dispositivo ya estaba en idle desde 279,888 s y el cierre llegó a 340,078 s de log: unos 60 s reales de espera final, aunque la marca se publicó después. No se interrumpió la lectura para esperar respuestas humanas.

### Observaciones humanas y ejecución real

- Explicación de física cuántica: «Hecho, no he notado ningún microcorte. Se cierra correctamente sin pronunciar END». El log confirma la consulta, respuesta larga y goodbye. Speaking principal 62,708→100,508 s, despedida 111,638→115,318 s, idle 115,428 s.
- Música/interrupción/cierre: «Hecho. Si que se ha escuchado algún pequeño corte del sonido en la voz antes de la música. El resto todo bien y finalización correcta sin pronunciar END». No se obtuvo frase ni timestamp exactos del pequeño corte. El log confirma una solicitud de música pop a 209,078 s, anuncio previo, reproducción desde ~224,908 s, pregunta **de hora** (en vez de la frase corta propuesta) a 266,638 s, respuesta y goodbye a 279,818 s, idle 279,888 s.
- La valoración general de la interrupción fue buena. No hay respuesta separada explícita sobre fragmentos antiguos, ni un marcador detallado que permita asegurar que la consulta entró antes del final natural de música: speaking→listening a 265,088 s, consulta a 266,638 s. Por ello, no se certifica con esta traza la ausencia de audio antiguo ni una cancelación TTS independiente.

### Métricas de la segunda captura

| Métrica | Valor publicado |
| --- | --- |
| Último log / últimos contadores RX y MMR | 340,078 / 337,368 y 337,348 s |
| RX bloques / drop / gap / bad / timeout | 32294 / 3 / 2 / 0 / 0 |
| RX máximo consumidor / wait / read / DMA | 58132 / 24172 / 24401 / 10089 µs |
| RX enable / disable | 1 / 0 |
| MMR accepted / drop / expired / gaps | 32189 / 0 / 0 / 0 |
| MMR rejected / flushed | 19 / 36 |
| MMR profundidad final / máxima / edad máxima | 3 / 9 / 98335 µs |
| Avisos AFE vacío / fetch_waits | 11455 / 11360 |
| Receive / Decode / Output | 1852 / 1852 / 1852 |
| Decode máximo de pared / media agregada | 82876 / ~8419 µs |
| Write operaciones / máximo | 11112 / 11859 µs |
| WriteInterval máximo | 782303 µs |
| PCM enqueue / pop profundidad | 1–2 / 0–1 |
| FirstPcm muestras / rango | 8 / 3285–12489 µs |
| DMA cero idle / cero busy / no cero | 22391 / 321 / 10782 |
| Sobrescrituras de eventos | 249 |
| SRAM final / mínimo publicado | 140183 / 33468 bytes |

Los contadores periódicos no cubren necesariamente los últimos segundos. No se suman estas cifras a las del primer epoch como si fueran una sola sesión. Las pérdidas RX no se sostienen: dos al primer connecting y una al segundo. Los eventos originales se conservan en `analysis-capture2/analysis.json`: RxDrop 54073042/54083037 µs, gen 0, estado 4; RxGap 54089346 µs, gen 1, estado 5. Segundo RxDrop 199203039 µs, gen 4, estado 4; RxGap 199212439 µs, gen 4, estado 5. Stalls máximos asociados 58132 y 51198 µs. Las marcas de reproducción no sustituyen una generación propia por cada pérdida de captura.

Los 19 rejected, 36 flushed, 10880 discard_inactive_frames y 3840 warmup_frames permanecen separados de drop/expired/gaps; no se usan para reclasificar las tres pérdidas RX. Se observan siete descartes acumulados de cola encode. No aparecen avisos de cola decode llena. La falta de saturación MMR en esta sesión no invalida los 18 drop y una expiración de la primera captura B.

### Cronología del pequeño corte e interpretación TX

Las marcas se ordenan por tiempo de evento, no por cuándo UART imprimió el circular. La conversión aproximada al reloj de log en este epoch suma 161,808 ms a `event_us/1000`. El usuario sólo localizó el corte **en la voz anterior a la música**: puede abarcar el saludo de 199,7–203,9 s o el anuncio desde 209,1 s. No se asigna a una sílaba ni evento concreto.

Ejemplo conservado del comienzo del anuncio, generación 7:

| Evento | Tiempo monotónico original (µs) | Detalle |
| --- | --- | --- |
| Generation | 209000905 | gen 7 |
| Receive | 209510016 | primer paquete de esta generación |
| Decode | 209515727 | pared 5329 µs |
| PcmEnqueue | 209516702 | profundidad 1 |
| PcmPop | 209516831 | profundidad restante 0 |
| FirstPcm / Output | 209516847 | 6831 µs desde primer Receive |
| Write | 209516934 | duración 36 µs, arranque de DMA |

El agregado terminado en 212068424 µs conserva WriteInterval máximo 10163 µs y Decode máximo 10261 µs. El siguiente, terminado en 222100307 µs (todavía antes de la música), registra **WriteInterval máximo 782303 µs**, Decode máximo 10948 µs y escritura máxima 10136 µs; también 55 DMA cero busy y 100 cero idle. Esta ventana contiene el anuncio, pausas entre frases y mensajes de búsqueda. **El intervalo largo es compatible con falta de PCM, silencio de origen, separación de frases o servicio tardío, pero no distingue entre ellos**. No hay timestamp del máximo individual ni cobertura completa de Receive/cola en ese instante: las muestras de primeros eventos y las 249 sobrescrituras impiden una cronología exhaustiva. Que decode y write individuales fueran cortos en esa ventana no demuestra servicio puntual de Opus entre llamadas.

Durante la explicación escuchada sin cortes, los agregados ya registraron WriteInterval máximos 88631, 98008 y 151951 µs; Decode de pared máximo 82876 µs. Por tanto un intervalo largo aislado no es criterio suficiente de microcorte percibido. Los descriptores cero tampoco prueban underrun. No se demuestra si el pequeño corte procede de red, silencio legítimo, planificación compartida encode/decode, contención de trace o I²S analógico. Los tiempos de CPU, espera de mutex y fases internas de AFE siguen pendientes.

## Resultado final y comparación actualizada

**B queda funcional con reservas**: consulta breve y explicación sin microcortes percibidos; música y cierre valorados positivamente, con un pequeño corte de voz antes de la música. No se declara eliminado el microcorte ni aceptada sin reservas la continuidad RX. No se reproduce el entrecortado extremo ni el fallo END de 2D en las dos capturas B.

La segunda sesión (340,140 s, más carga que la primera) es más pertinente para contrastar con A y 2D que la espera larga inicial. MMR 0/0/0 en ella frente a A 18/0/0 y 2D 0/0/0 no establece por sí solo causalidad: la primera B también sufrió saturación. B presenta 3 RX drop/2 gaps; 2C original 2/2, A 4/4, 2D 1/1, con duraciones y cargas distintas. Los 11455 avisos AFE en ~340,078 s de log (~33,68/s globales) son compatibles con el sondeo restaurado. No son una tasa homogénea de carga activa comparable con los ceros de Gate en A/2D.

A y B, por separado y con SKU normal, no reprodujeron el deterioro extremo de 2D en los ensayos disponibles. Pierden fuerza las hipótesis de que **Gate solo** o **trazas solas** produzcan inevitablemente esa regresión. Permanecen abiertas su interacción, la competencia encode/decode, el SKU distinto de 2D y las diferencias de carga/red. No se adjudica END al SKU ni a otra causa no demostrada.

B permanece instalada; no se hizo rollback ni otra escritura. Las dos capturas tienen autorizaciones independientes y cada una conserva un único descriptor durante su ventana; la segunda no es una reconexión oculta de la primera. Toda apertura/cierre queda documentada. Fuentes y Waveshare permanecen intactos y `git diff --check` se ejecutó al finalizar.

Siguiente trabajo recomendado: revisar la saturación durante controles/cierre reproducida sin Gate y diseñar una medición acotada de servicio de Opus (CPU frente a pared, encode, mutex y ready/blocked), junto a eventos de disponibilidad PCM y tiempos internos de control AFE. Requiere encargo separado para modificar/instrumentar; no se cambian ahora prioridades, buffers ni firmware. Una cancelación inequívoca durante TTS y confirmación explícita de ausencia de audio anterior siguen sin quedar demostradas en esta captura.
