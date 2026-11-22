# Fase 2D — Instalación y aceptación física

## Resultado

**No aceptada funcionalmente.** La instalación y el arranque son correctos y el
sondeo AFE deja de producir avisos en esta captura. Sin embargo, el usuario
observa audio extremadamente entrecortado tanto en conversación como en música,
peor que 2C. También comunica «END» pronunciado y escucha que no finaliza.
La cancelación y la ausencia de audio antiguo no pudieron validarse.

Se terminó la prueba sin ajustes, reconstrucción, segunda instalación, push ni
merge. El dispositivo conserva **2D instalado**; no se ha restaurado 2C.
Waveshare permanece intacto. Este informe separa medidas, observación humana e
hipótesis; no declara reparada la reproducción ni adjudica una causa única.

## Instalación única y preservación

Fecha 2026-11-18. Worktree `.worktrees/spuc-s3`, rama
`dev/esp32s3-n16r8-dual-inmp441-aec`. Se leyeron los informes 2C,
2C-validacion y 2D y se contrastó el estado local antes de actuar.

- USB **1a86:55d3**, serie **<USB_SERIAL>**, `/dev/ttyACM0`, libre antes de escribir.
- ESP32-S3 QFN56 revisión **v0.2**, MAC **<MAC_ESP32>**.
- Flash identificada **16 MB**, PSRAM integrada **8 MB AP_3v3**.
- Tabla real leída en 0x8000: idéntica a la archivada. ota_0 **0x20000**, tamaño
  **0x3f0000**; ota_1 0x410000, assets 0x800000. OTA coincide con la referencia 2C.
- Respaldo original `tmp/phase2b1-evidence/flash-before.bin`, **16.777.216 bytes**,
  SHA-256 `e216cb7e104eca31e9ada8f59999512638e09f2de7522431825c4f44d77b2a59`, verificado.
- Copia 2C en `tmp/phase2d-evidence/installed-2c/build/xiaozhi.bin`, SHA-256
  `7ac9aed35d9f2577abf128647085bc454b198289337ba516d6fd9f7bc25c4925`, disponible
  y contrastada mediante verify-flash con la aplicación existente antes de escribir.

Variante autorizada `spuc-s3-n16r8-dualmic-st7789-2d`, archivo archivado
`tmp/phase2d-evidence/diagnostic-artifacts/build/xiaozhi.bin`, **2.607.072 bytes**.
SHA-256 obligatorio y comprobado:

```text
8bd6b73f8326dc972c0374cd7e6debb8c100b919d5969490abdb0bbef3bd7d5c
```

Se comprobó también el índice completo de artefactos del manifiesto. Un marcador
exclusivo `WRITE_ATTEMPTED` impide reintentar el script de instalación. Se ejecutó
una sola escritura, cuyo digest y verificación posterior coincidieron:

```sh
python -m esptool --chip esp32s3 --port /dev/ttyACM0 --after no-reset \
  --baud 921600 write-flash --flash-mode dio --flash-size 16MB \
  --flash-freq 80m 0x20000 \
  tmp/phase2d-evidence/diagnostic-artifacts/build/xiaozhi.bin
python -m esptool --chip esp32s3 --port /dev/ttyACM0 --after no-reset \
  verify-flash 0x20000 \
  tmp/phase2d-evidence/diagnostic-artifacts/build/xiaozhi.bin
```

Los scripts usaron la ruta absoluta equivalente. Se guardan los comandos reales
con fecha en `commands.txt`. Los **24.576 bytes de 0x9000–0xefff** leídos antes y
después, antes del primer arranque 2D, son idénticos: NVS y datos OTA preservados.
Sólo se escribió el rango de aplicación; no se escribió bootloader, particiones,
assets ni combinado, y no hubo erase-flash. La conexión Wi-Fi y Xiaozhi siguió
funcionando sin introducir credenciales ni aprovisionar de nuevo.

El dispositivo sólo es visible fuera del sandbox: las operaciones serie se
realizaron con acceso ampliado autorizado, no sobre otro puerto o placa.

## Captura y arranque

Captura exclusiva UART a 115200, abierta antes de pulsar EN con HardReset.
**461,235 s (7 min 41 s)**, de **18:04:11 a 18:11:52 UTC**, equivalentes a
**19:04:11–19:11:52 Europe/Madrid**. Monitor cerrado al terminar, puerto libre.
El último log es de 459,238 s desde boot; la última ventana de contadores ronda
457,2 s. No se equiparan esos tres tiempos con precisión ficticia.

Los bytes originales, texto decodificado y timestamps UTC con offsets están en
`tmp/phase2d-evidence/physical/`, ignorado por Git. No se publican NVS ni logs.

Hechos de arranque:

- ELF anunciado **646a6ffd8…**, correspondiente al ELF archivado 2D.
- PSRAM encontrada e incorporada: 8 MB / 8.388.608 bytes; flash 16 MB verificada
  por esptool antes de instalar y por metadatos del artefacto.
- ST7789 SPI2, **modo 3 / 1 MHz**, CS=NC, GPIO originales y RGB565; no hay
  ejecución de patrones. El usuario confirma interfaz directa.
- AFE FD/LOW_COST **MMR, 2 micrófonos + 1 referencia, 16 kHz, AEC/SE/VAD**, modelo
  **wn9_alexa**, geometría **feed 1024×3 / fetch 512×1**.
- `Async MMR` anuncia cola 12×10 ms, 11.880 B, edad límite 120 ms, trabajador
  `afe_ingress` stack 4096, prioridad 3/core 0. El avance de accepted demuestra
  ingreso activo; no hay un listado dinámico de tareas.
- FetchGate está habilitado en sdkconfig del artefacto verificado. No existe un
  mensaje independiente de arranque del gate; su activación se identifica por
  configuración y ELF y se contrasta con el comportamiento medido.
- WakeNet detecta Alexa al comienzo, se abre la conversación y se reconoce la hora
  y la consulta de física cuántica.
- Un solo boot ROM, sin watchdog, excepciones, corrupción de heap o reset inesperado.

## Pruebas y observaciones humanas

| Etapa | Tiempo aproximado desde boot | Evidencia y resultado |
| --- | --- | --- |
| Espera inicial | 16–76 s | WakeNet activo, sin pérdidas MMR |
| Alexa, hora y física cuántica | 76–144 s | Peticiones y respuestas en log; usuario: audio extremadamente entrecortado |
| Despedidas y preparación de música | 144–265 s | Respuestas adicionales; END aparece como texto TTS y el usuario indica que se pronuncia |
| Música solicitada con play_music | 265–337 s | Usuario confirma audio también extremadamente entrecortado |
| Intento de cancelación y petición nueva | 337–395 s | «Dime una palabra» reconocido, pero el usuario no puede completar el procedimiento ni cerrar; cancelación no validada |
| Espera final | 395–461 s | Último estado observado listening, sin nuevos drop/gap RX ni pérdidas MMR |

El usuario confirmó pantalla directa y después señaló: «El sonido ahora es
extremadamente entrecortado». En música repitió la observación y añadió que dice
END y no finaliza la escucha. En la última prueba indicó que los cortes impiden
entender lo que dice. Las observaciones originales se guardan en
`human-observations.json`; no se cuenta cada corte ni se inventa su instante exacto.

«Dime una palabra» se reconoce a 369,628 s y recibe respuesta a 370,208 s; eso
**no prueba una interrupción correcta ni ausencia de muestras antiguas**. No hay
nueva detección WakeNet inequívoca durante esa última prueba, y el usuario no
confirma el criterio. Queda fallido/pendiente, sin darlo por superado por las
transiciones de generación.

END se registra a 142,738; 216,758 y 352,218 s, y embebido en una despedida a
202,798 s. No hay `Received goodbye` en la captura; el último estado sigue siendo
listening. El firmware local no se ha modificado para interpretar esa palabra
como cierre. Su origen y relación con 2D quedan pendientes: texto TTS y mensaje
protocolario goodbye no son equivalentes. No se cambia el protocolo para ocultarlo.

## Comparación cuantitativa con 2C

| Medida | 2C, captura de 415,983 s | 2D, captura de 461,235 s |
| --- | ---: | ---: |
| Avisos Ringbuffer of AFE is empty | 14.848 | **0** |
| fetch_waits final | 14.706 | **0** |
| RX drop / gap | 2 / 2 | **1 / 1** |
| RX bad / timeout / errors | 0 / 0 / 0 | **0 / 0 / 0** |
| RX enable / disable | 1 / 0 | **1 / 0** |
| Pausa máxima consumidor RX | 52.437 µs | **49.592 µs** |
| MMR accepted | 39.497 | **44.046** |
| MMR drop / expired / gaps | 0 / 0 / 0 | **0 / 0 / 0** |
| MMR rejected / flushed | 23 / 32 | **34 / 46** |
| MMR profundidad máxima / final | 9 / 1 | **6 / 4**, capacidad 12 |
| MMR edad máxima | 83.019 µs | **64.353 µs** |
| Descarte inactivo / warm-up, frames/canal | 15.360 / 3.840 | **7.200 / 1.920** |
| Percepción | Microcorte inicial TTS; música correcta | **Cortes extremos en voz y música** |

2D dura un 10,9 % más, pero las peticiones, respuestas, despedidas y cancelaciones
no son idénticas. El ruido AFE pasa de aproximadamente 35,69 avisos/s a cero;
fetch_waits de 35,35/s a cero, normalizando por duración de captura completa.
RX pasa de 0,481 a 0,217 descartes por 100 s; con dos eventos frente a uno y carga
distinta **no se demuestra una mejora estadística de RX**.

No hubo aviso vacío ni durante warm-up ni en transiciones de esta captura.
Eso respalda la corrección del sondeo bajo esta carga, sin afirmar que todo fallo
vendor futuro deba desaparecer. No se silenció el vendor.

**Límite de observabilidad:** este binario no publica contadores de llamadas feed
ni fetch exitosas ni de reset_buffer efectivo. No se pueden entregar números
exactos de esas llamadas sin otra instrumentación. Accepted no equivale a feeds,
fetch_waits sólo cuenta fallos, y los resets pueden agruparse. Sí se midieron
**35 marcas InputGeneration** y **16 cambios de generación de reproducción**
en agregados, con máximo de control de entrada 36; son marcas de control, no un
contador vendor. No se sustituyen por una estimación presentada como medición.

## Incidencia RX localizada

Un único episodio al conectar por primera vez. Timestamps monotónicos del
registrador, estado numérico y generación de reproducción:

| Evento | us | gen / estado | Valor |
| --- | ---: | --- | --- |
| RxStall | 76.621.187 | 0 / connecting=4 | 27.238 µs entre entradas Read |
| RxDrop | 77.013.652 | 0 / connecting=4 | Secuencia del bloque nuevo 6134 que provoca descarte |
| RxStall | 77.021.148 | 0 / listening=5 | 49.592 µs entre entradas Read |
| RxGap | 77.021.208 | 0 / listening=5 | Recibida 6131, pendiente previa 6129 |

La transición de log connecting→listening se registra a 77,178 s de boot; el
reloj monotónico de eventos y el log tienen un desfase aproximado de 162 ms.
No se usa la hora de impresión tardía del evento como hora del descarte.
6134 es la secuencia nueva que provoca drop-oldest, no la secuencia perdida.

El contador RX sigue en 1/1 hasta la última ventana. No hay reinicios periódicos
ni pérdidas sostenidas anteriores a 2C. La cola MMR mantiene cero pérdidas y gaps;
rejected/flushed acompañan transiciones de sesión, pero no reclasifican este
RxDrop como intencionado. La asociación con conexión es temporal; no se dispone
de duración feed/mutex/CPU en ese instante para asignar la causa concreta.

## TX: medidas y cronologías conservadas

Agregados de todas las ventanas publicadas hasta aproximadamente 457 s. Ventanas
reales de unos 5 o 10 s: el timer existente limita además la frecuencia mediante
un guard de 5 s. No se presupone una cadencia exacta de publicación.

| Señal | Observaciones |
| --- | --- |
| Receive | 2.898 intentos de entrada; incluye sonidos locales que usan esa misma API |
| Decode | 2.448 llamadas; media **31,537 ms**, máximo **118,695 ms** |
| PCM enqueue / pop | 2.448 / 2.448; profundidad tras encolar 1–2, tras retirar 0–1 |
| Output | 2.448 entregas, 960 PCM16 mono cada una: 60 ms a 16 kHz |
| Write | 14.688 llamadas; máximo **11,374 ms**, media aproximada 5,22 ms |
| WriteInterval | 14.672 intervalos; máximo **154,949 ms** |
| FirstPcm | 16 observaciones; 3,188–58,356 ms; incluye sonido local inicial |
| DmaZeroIdle / DmaZeroBusy / DmaNonzero | **29.436 / 1.864 / 14.191** callbacks |
| Sobrescrituras del circular | **766** al final |

Decode mide tiempo de pared dentro de la llamada, incluyendo desplanificación;
no es tiempo CPU puro. WriteInterval incluye pausas deliberadas si las hubiese
dentro de la misma generación. FirstPcm termina al entregar al códec, no en el
altavoz. Los eventos conservados son 903; el buffer sigue limitado a 128 y sus
sobrescrituras no afectan a los agregados. No se reconstruye cada corte individual.

### Explicación de física cuántica, generación 4

La petición se registra a 93,238 s y el primer texto de respuesta a 93,648 s.
La serie conservada contiene las primeras 16 entregas Output de esta generación:

| Monotónico, us | Evento | Evidencia |
| --- | --- | --- |
| 93.481.467 | Receive | Primer paquete, cola decode previa 0 |
| 93.512.613 | FirstPcm / Output | 31.146 µs desde primera entrada, 960 muestras |
| 93.512.703 | Write | Llamada de 31 µs, 640 bytes |
| 94.029.164 | Decode completado | Duración 5.835 µs |
| 94.030.134 / 94.030.148 | PcmPop / Output | Cola PCM queda en 0 |
| 94.037.799 | Receive | Cola decode previa 2 |
| 94.087.149 | Receive | Cola decode previa 3 |
| 94.149.633 | Decode completado | Duración 6.490 µs |
| 94.150.530 / 94.150.545 | PcmPop / Output | Cola PCM otra vez 0 |

Entre las dos entregas indicadas pasan **120.397 µs** para bloques de 60 ms.
Hay paquetes esperando decode durante ese hueco. La siguiente llamada decode
empieza aproximadamente a 94.143.143 µs: gran parte del hueco queda **antes de
entrar en decode**, no dentro de I²S ni de ese decode de 6,49 ms. Es evidencia
más específica que atribuirlo todo al máximo global de decode.

En las ventanas completas contenidas en esa respuesta (aproximadamente 97,07–
132,06 s monotónicos, 35 s), se registran **583 Receive frente a 391 Decode**.
En todas ellas la cola PCM sólo alcanza 1 tras encolar y queda 0 tras cada pop.
La cola decode tiene capacidad 20 y la API registra Receive **antes** de rechazar
por saturación. El desbalance de 192 supera ampliamente la reserva: respalda
saturación/rechazos y producción PCM insuficiente. No existe un contador directo
de retorno false en esta traza y no se certifican 192 paquetes rechazados exactos.

### Música, generación 10

Se registra play_music y el inicio de su texto a 265,478 s. Primer Receive
monotónico 265.319.911 µs y primera entrega PCM 265.328.102 µs (**8.191 µs**).
Las primeras 16 entregas conservadas incluyen el salto de **266.098.430 a
266.211.758 µs: 113.328 µs** entre bloques de 60 ms. Esto es compatible con la
misma discontinuidad de alimentación PCM que en voz. La observación humana
confirma cortes extremos en música; no hay una marca audible exacta por corte.

Los huecos observados y la cola PCM casi vacía respaldan la hipótesis de falta
de alimentación oportuna de TX. DmaZeroBusy la acompaña, pero un descriptor cero
puede contener silencio legítimo y no prueba por sí solo un underrun. No se ha
medido una señal eléctrica ni un contador de underrun inequívoco del driver.

### Hipótesis y límites causales

1. **Respaldada:** el camino local entre paquetes disponibles y PCM no mantiene
   la cadencia en intervalos de TTS/música. Hay trabajo pendiente en decode,
   huecos antes de su ejecución y poca reserva PCM; las escrituras I²S individuales
   no explican los huecos de 100–155 ms mediante bloqueo dentro de write.
2. **Pendiente:** distinguir espera de mutex, trabajo de codificación en la misma
   tarea Opus y desplanificación/competencia con AFE. Eliminar el sondeo/log cambia
   el reparto temporal, y se habilitan trazas a la vez. No se dispone de CPU por
   tarea, tiempos de encode/loop completos ni perfil de mutex para aislarlo.
   No se demuestra que FetchGate sea la única causa.
3. **No respaldada como explicación única:** falta de llegada desde servidor;
   en el episodio mostrado llegan paquetes y crece la cola previa a decode.
   Esto no excluye otros huecos de red en momentos sin traza detallada.
4. **Pendiente:** efecto observador de la instrumentación (locks, lectura DMA,
   publicación). No se puede excluir con una única variante instalada.
5. **Incidencia aparte:** END audible/cierre de sesión. No se adjudica al
   scheduler ni se cambia el transporte sobre esa suposición.

También aparecen avisos de cola de codificación llena. Sus descartes son de otra
cola, no RxDrop ni pérdidas MMR; se conservan en el log como incidencia de
procesamiento/backpressure adicional. No se ocultan sumándolos a descartes
intencionados de warm-up.

## Recursos y límites de aceptación

En **esta instalación**, SystemInfo informa SRAM libre final **136.403 B**;
mínimo histórico **33.468 B**. Menor muestra de SRAM libre observada **131.019 B**.
No se detecta fallo de memoria. PSRAM detectada 8 MB; **PSRAM libre/mínima,
CPU por núcleo/tarea y stack high-water marks no se publican en este binario**.
No se atribuyen al dispositivo valores de otras versiones ni las cifras estáticas
del mapa como si fueran heap medido. Las profundidades y sobrescrituras anteriores
sí son mediciones de 2D.

Aceptados: identidad, escritura única/verificación, preservación, pantalla y
arranque, geometría MMR, actividad de ingreso, ausencia de flood AFE en la captura,
ausencia de saturación/pérdidas MMR sostenidas. No aceptados: calidad TX, cierre
de sesión y verificación completa de interrupción/audio antiguo. Persiste un
descarte RX aislado y faltan contadores efectivos vendor y perfil CPU/stack.

Siguiente paso recomendado, **no ejecutado**: dada la regresión audible, considerar
restaurar el binario 2C ya identificado mediante una autorización independiente.
Para investigar una siguiente variante, aislar espera antes de decode/encode/CPU
y separar gate de trazas en una comparación controlada; no aumentar buffers ni
prioridades a ciegas. No se ha realizado ningún ajuste exploratorio en esta fase.

## Evidencias

Directorio privado `tmp/phase2d-evidence/physical/`: preflight y particiones reales,
identidad/USB, comandos, flash y verify, persistencia antes/después, bytes originales,
texto UART, timestamps y marcas, observaciones humanas, análisis por ventanas,
cronologías por generación y manifiesto con hashes. Los scripts de captura/análisis
no son cambios de firmware. Las fuentes del artefacto y los cuatro archivos
protegidos de Waveshare se vuelven a contrastar al finalizar.
