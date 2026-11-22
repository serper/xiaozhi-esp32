# Fase 2E — Análisis posterior a A

## Resultado y alcance

**A no demuestra la regresión extrema de 2D, pero sí una saturación MMR real que
queda sin causa única identificada. B está íntegra y conserva la dimensión
experimental prevista. No se recomienda iniciar su instalación sin acordar antes
una captura continua que no reabra UART durante el ensayo.**

Este trabajo es exclusivamente offline: lectura de evidencias, fuentes y
bibliotecas instaladas. No se abrió ni consultó el dispositivo, no se ejecutaron
fuser/udevadm/stty sobre el puerto, no se flasheó, recompiló ni modificó código,
prioridades, buffers o protocolos. Sólo se añaden este informe y evidencias de
análisis privadas. A permanece instalada según el último estado conocido; no
se ha intentado confirmarlo mediante acceso al dispositivo. Sin push/merge ni
cambios en Waveshare.

Fuente principal: `esp32s3-n16r8-dual-mic-phase2e-a-validacion.md` y su manifiesto,
raw/log, snapshots, timestamps y scripts conservados. Todos los archivos de
la instalación A y el reporte coinciden con su manifiesto al iniciar este análisis.
Evidencias derivadas: `tmp/phase2e-evidence/post-a-analysis/`, ignorado por Git.

## 1. Los 18 descartes: cronología con resolución limitada

Los tiempos siguientes son **milisegundos del log de la captura principal A**.
No son timestamps de ejecución interna del feed ni del reset:

| ms | Hecho registrado |
| ---: | --- |
| 382.228 | MMR accepted=36.458, drop=0, flushed=44, rejected=29, depth=0, high-water=10 |
| 382.238 | RX drop/gap=3/3; consumidor máximo acumulado 52.251 µs |
| 382.258 | Códec: cancel=13 |
| 382.408 | RTT UDP 234,766 ms; es RTT de red, no tiempo de CPU/AFE |
| 385.608 | Reconocimiento de «Adiós» |
| 385.638 | listening → speaking para reproducir la despedida |
| 385.928 | Cola encode llena, descartes acumulados de esa cola=11 |
| 386.108 | Texto TTS de despedida |
| 389.318 | speaking → listening y recepción MQTT goodbye |
| 389.388 | Cierre de canal; cambio Wi-Fi a LOW_POWER / MAX_MODEM |
| 389.398 | listening → idle |
| 392.218 | accepted=37.453, **drop=18**, flushed=59, rejected=33, depth=0, high-water=12 |
| 392.218–392.238 | RX sigue 3/3 y mismo máximo de consumo; cancel=14 |
| 397 s–fin | drop MMR permanece 18; no crecimiento sostenido posterior |

El inicio exacto de la saturación sólo está acotado entre los snapshots de
**382,228 y 392,218 s**. La ventana incluye tanto empezar la despedida como
terminarla/cerrar sesión; no permite afirmar que el drop ocurrió exactamente
al recibir goodbye o ya en idle. El anterior informe lo ubicó en esa ventana,
no en una instrucción concreta.

### Balance de cola e ingreso

Deltas de esa ventana:

| Campo | Delta |
| --- | ---: |
| accepted | +995 |
| drop | **+18** |
| flushed | +15 |
| rejected | +4 |
| expired / gaps | 0 / 0 |
| profundidad inicio y fin | 0 / 0 |

En la implementación archivada, sólo Push aceptado añade a count; drop-oldest,
Reset y Pop lo reducen. Por conservación de esa cola:

```text
extracciones Pop exitosas = 995 - 18 - 15 - (0 - 0) = 962
```

**Inferencia de código + contadores:** `afe_ingress` realizó 962 extracciones en
la ventana. No estuvo bloqueado o muerto durante los diez segundos completos.
No son 962 feeds vendor: después de Pop puede esperar controles, invalidar el
bloque o acumular varios bloques para un feed de 1024 frames.

RX DMA avanzó 998 bloques, sin nuevos RX drop/gap ni errores, mientras accepted
avanzó 995. Los snapshots no son simultáneos y hay controles/rechazos; no se
atribuyen los tres de diferencia a pérdidas de hardware nuevas. El cuello de
botella que llenó esta cola está después de consumir RX: servicio de ingreso,
control, feed o su planificación. RX sano no excluye que una tarea de prioridad
3/core 0 se desplanifique mientras captura de prioridad 8 continúa.

Los **18 drop son pérdidas reales por saturación**, distintas de los 15 flushed
por reset. Su equivalencia nominal es 180 ms de PCM descartado acumulado, no una
pausa de 180 ms de CPU ni necesariamente un hueco contiguo o audible. No se
suman indiscriminadamente los dos tipos de descarte ni se oculta uno con el otro.

## 2. Generaciones, controles y FetchGate

A desactiva Trace. No hay IDs de generaciones ni eventos de entrada/salida de
feed, fetch, mutex o reset_buffer. Los contadores sí permiten límites:

- `flushed` sólo aumenta en Queue::Reset, que vacía como máximo 12 bloques e
  incrementa la generación de captura. **+15 flushed implica al menos dos resets
  de cola y dos avances de su generación**. Pueden haber ocurrido más resets con
  cola vacía. No se conocen sus valores ni instantes.
- ResetInputSession incrementa además control_generation y marca reset_pending.
  Esas solicitudes pueden agruparse: dos resets de cola no prueban dos llamadas
  efectivas a reset_buffer del vendor.
- `cancel=13→14` mide una invalidación de salida. El código CancelOutput recibe
  playback_generation y sólo la almacena/incrementa su contador. Es compatible
  con ResetDecoder al pasar a speaking; no hay una marca de generación de
  reproducción explícita que permita alinear una muestra PCM concreta.
- No se identifica qué generación contenía cada bloque descartado. Un cierre
  correcto no demuestra que la ráfaga fuese intencionada ni que no se perdiesen
  muestras útiles.

Cadena revisada en fuentes, idénticas a las archivadas para A:

1. En speaking se llama ResetDecoder: invalida ingreso y reproducción.
2. En idle se deshabilita procesamiento de voz y se habilita WakeNet. Cada
   UpdateActiveState llama ResetInputSession, incluso aunque el AFE siga activo
   mediante otra capacidad. Esto puede generar varias solicitudes próximas.
3. `afe_ingress` hace Pop y luego espera con vTaskDelay(1) si reset_pending o
   afe_control_dirty siguen pendientes y la generación continúa vigente.
4. `audio_afe` aplica reset/controles con try_lock de input_buffer_mutex. Si feed
   lo mantiene ocupado, conserva trabajo pendiente y sigue drenando fetch.
5. Gate da indicaciones antes del feed y notifica también al terminar; mientras
   feed está en curso permite fetch aunque se agoten o se desactive la sesión.
   El fetch vendor recibe hasta 100 ms, frente a 20 ms de 2C.
6. reset_buffer se ejecuta con el mutex de entrada tomado; después se limpian
   indicaciones Gate. No hay una llamada SDK bajo ingress_lock.

Estos caminos explican **dónde podría dejar de drenar** una tarea que sigue
viva: dentro de feed, esperando trabajo de control, dentro de un reset/control
vendor o por falta de CPU. Una solicitud pendiente no implica que se esté
consumiendo CPU durante toda su pared. No se puede elegir un camino con el log.

El cambio de ahorro registrado es **Wi-Fi**: la implementación local llama
esp_wifi_set_ps(WIFI_PS_MAX_MODEM). No establece una frecuencia CPU. Además
CONFIG_PM_ENABLE está desactivado en el artefacto A. No hay base para afirmar
que una bajada DFS de frecuencia CPU causase la ráfaga. La operación y sus
mutex/interrupciones siguen siendo contexto temporal, no causa demostrada.

### Por qué expired=0, gaps=0 y edad 82,869 ms no exoneran el atasco

`max_age_us` se actualiza en Pop **antes** de las esperas de control y del feed;
no es latencia total hasta AFE. Drop elimina el más viejo antes de Pop. Reset
vacía cola y cambia generación; un bloque ya extraído puede rechazarse por
cambio de generación en vez de caducar. La detección de gaps compara bloques
procesados de la misma generación: un corte de generación puede impedir ver ese
salto en ese contador. Por tanto los tres valores son compatibles con drop=18;
no se usan para reclasificarlo o declarar continuidad perfecta.

### Qué falta para distinguir las causas

En otra fase autorizada harían falta timestamps acotados de solicitud/inicio/fin
 de reset y controles; espera de input_buffer_mutex; feed/fetch inicio/fin;
generación/seq del bloque y estado de flags; ejecución CPU de las tareas y edad
hasta feed. Un disparo de evidencia al saturar MMR sería más útil que sólo los
primeros segundos TTS. Nada de eso se ha implementado ni medido en este trabajo.
B actual ofrece marcas de generación, pero **no** esos spans completos ni un
evento por drop de la cola MMR: no promete resolver por sí sola este episodio.

## 3. Reapertura UART y POWERON

### Hechos conservados

- Captura principal: 19:17:49,146–19:27:49,319 UTC; un reset EN explícito mediante
  HardReset al inicio. Un boot ROM durante los 600,206 s principales.
- El supervisor espera el archivo de fin. Al ver stop_reason=duration y no
  END_TEST, crea **otro proceso y otro descriptor serie**. No reutiliza el abierto.
- Continuación: started_utc=19:27:50,860 UTC; primer bloque recibido a
  19:27:51,067 UTC, cuyo primer texto es ROM y `rst:0x1 (POWERON)`.
- Continuación detenida a 19:28:19,765 UTC, tras 28,906 s; sin watchdog ni comando
  HardReset en ese lector. Sus contadores arrancan desde cero y están separados.
- Metadatos de los lectores separados por aproximadamente 1,54 s; los bloques
  UART recibidos, por 4,37 s. Esta última diferencia incluye silencio previo y
  no prueba 4,37 s de bytes perdidos. Los relojes no localizan el flanco de EN.

Estos tiempos UTC corresponden a **20:17–20:28 Madrid**, 18 de noviembre.
El motivo POWERON y la proximidad al cambio de lector no distinguen por sí solos
un flanco EN, alimentación, intervención externa u otra condición de reset.
No se midieron líneas ni tensión y no se atribuye el evento a una de ellas.

### Lo que hacen realmente pySerial y los scripts

Se inspeccionó la versión local instalada, sin abrir puertos; el extracto y
versión están en `serial-source-review.txt`:

1. Serial(port=None) no abre. Asignar dtr=False y rts=False entonces sólo guarda
   propiedades; no fija físicamente líneas que todavía no tienen descriptor.
2. `open()` llama primero os.open con O_RDWR/O_NOCTTY/O_NONBLOCK. Después configura
   termios y aplica DTR y RTS **mediante ioctls separados**, si el control de flujo
   correspondiente está desactivado. No hay una operación física atómica que
   impida estados intermedios durante la apertura del driver/puente.
3. exclusive=True establece flock después de os.open. Impide otros lectores que
   respeten ese mecanismo; no neutraliza el efecto eléctrico de abrir el puerto.
4. El modo raw configura CLOCAL/CREAD, pero el código revisado **no borra HUPCL**.
   No se guardó su valor real durante A; no se demuestra que estuviese activo.
5. close() llama os.close; no fija explícitamente líneas a un nivel seguro antes.
   El comportamiento final puede depender de termios, driver y puente.
6. open también limpia el buffer de entrada: aun sin reset, una reapertura no
   garantiza conservar todos los bytes acumulados antes de ella.

El lector inicial ejecutaba HardReset(port) explícitamente. El de continuación
lo había eliminado, pero eso sólo elimina el pulso deliberado del script; **no
convierte abrir/cerrar UART en eléctricamente pasivo**. Usar False en las
propiedades no prueba un nivel determinado de EN a través del circuito de auto-reset.

El USB archivado es un puente 1a86:55d3, no el USB nativo ESP con identidad 303a;
la ruta conservada incluye vhci_hcd. No hay esquema ni captura de su conexión
DTR/RTS→EN/GPIO0 ni de la cadena USB suficientes para certificar su comportamiento.
No se han consultado sysfs, termios reales, usbmon o dispositivos en esta fase.

### Procedimiento preparable sin acceso físico, no garantía eléctrica

**Sí se puede preparar un protocolo que elimine la reapertura durante la ventana
experimental. No se puede certificar con estas evidencias que cualquier apertura
y cierre sean libres de reset.** No se ha modificado ningún script para probarlo.

Para una futura operación autorizada:

- Un propietario único abre UART durante el mantenimiento previo al ensayo.
  Configura y registra parámetros; un posible reset de apertura queda fuera de
  la ventana útil. Tras la única instalación/verificación autorizada, se toma un
  arranque de referencia con el reset deliberado acordado.
- Desde ese arranque hasta acabar las pruebas, mantener **el mismo descriptor**.
  Rotar archivos o marcar fases sin cerrar serie. Si se alcanza un límite de
  duración, terminar el ensayo o ampliar su registro con ese descriptor; nunca
  lanzar el supervisor actual para continuar mediante otra apertura.
- Mantener lectura continua mientras se esperan respuestas humanas. Evitar un
  segundo monitor, esptool, stty o reconexiones durante esa ventana.
- Registrar apertura, cada cambio DTR/RTS, reset planificado, cierre y boots.
  La ausencia de un mensaje nuevo no demuestra por sí sola ausencia de reset.
- Cerrar una vez, después de declarar terminada la ventana; considerar el posible
  efecto del cierre separado del resultado funcional, o conservar el propietario
  abierto hasta una liberación expresamente acordada.

Revisar HUPCL en un descriptor ya abierto o inspeccionar USB/ioctls podría formar
parte de una validación futura del host. **No ejecutar stty como receta mágica:**
abrir para cambiar HUPCL puede ya perturbar el dispositivo y desactivarlo no
impide necesariamente el estado inicial de apertura. Tampoco se recomienda
activar dsrdtr/rtscts indiscriminadamente para inhibir ioctls: cambia el control
 de flujo y no garantiza el comportamiento del driver.

Garantizar eléctricamente EN sin perturbación requeriría información de circuito
y/o mediciones adicionales. Un análisis offline permite definir la disciplina
de captura y sus criterios de parada; no simula ni certifica ese circuito.

## 4. Matriz causal A / 2C / 2D / B

| Dimensión | 2C | A medida | 2D medida | B existente, no instalada |
| --- | --- | --- | --- | --- |
| FetchGate | Off, fetch 20 ms | On, indicaciones/100 ms | On | Off, fetch 20 ms |
| Instrumentación TX/RX 2D | Off | Off | On | On |
| SKU anunciado | Normal 2C | Normal 2C | Nombre terminado en -2d | Normal 2C |
| Opus encode/decode | Misma tarea compartida | Igual | Igual | Igual |
| Prioridades/buffers/acústica | Referencia | Sin cambio | Sin cambio | Sin cambio |
| Planificación/logging | Sondeo y flood AFE | Gate, cero avisos medidos | Gate + trabajo trace/ISR/locks | Sondeo 2C + trace; no medido |
| Carga física | Hora, cuántica, música; 416 s | Conversaciones, cuento, música; 600 s | Cuántica, música; 461 s | Ninguna |
| Reproducción humana | Funcional, corte inicial ocasional | Funcional, chasquidos | Extremadamente entrecortada | Desconocida |
| MMR drop | 0 | 18 en una ventana | 0 | Desconocido |
| Cierre/END | Correcto | Correcto | END audible/no cierre | Desconocido |

Conclusiones proporcionadas:

- **Pierde fuerza:** Gate por sí solo como causa suficiente universal de los
  cortes extremos; A no los reprodujo con SKU normal. No queda exonerado bajo
  otras cargas ni de la nueva saturación/control de ingreso.
- **Abiertas:** trazas, contención/ISR/efecto observador, interacción Gate×trace,
  SKU/configuración del servidor y diferencias de carga. Trace y SKU siguen
  confundidos al comparar directamente A con 2D.
- **Mecanismo abierto, no cambio nuevo:** Opus compartido puede retrasar decode
  por encode, locks o CPU; existe también en 2C y A. Las simulaciones anteriores
  prueban posibilidad arquitectónica, no causalidad física de 2D.
- **Menos respaldada para el drop MMR:** un nuevo fallo de captura I²S en esa
  ventana; RX no incrementa pérdidas y el servicio de entrada sigue avanzando.
  No se descarta desplanificación selectiva de ingress o backpressure vendor.
- **No demostradas:** causas de chasquidos, inversión de prioridad, duración real
  de reset/feed, cambio CPU por el ahorro Wi-Fi y origen de POWERON.

A cambia Gate y patrón de logging respecto a 2C; retirar flood puede alterar
la cesión de CPU. No equivale a cambiar una instrucción sin ningún efecto de
planificación. El SKU normal es un control deliberado, no prueba de que el SKU
anterior modificase la configuración remota.

## 5. Integridad de B comprobada offline

```text
Archivo: tmp/phase2e-evidence/b-artifacts/build/xiaozhi.bin
Bytes: 2.606.640
SHA-256: c35d316f7a6524016355d297ce97c03d7d64e743c0469e756d3078fc4fe2bfe7
```

Verificados el hash del índice contra el manifiesto 2E y todos los archivos de
ese índice, incluidos ELF, sdkconfig, CMakeCache y compile_commands. image-info
sobre el archivo confirma ESP32-S3 y checksum/hash internos válidos. No se ha
leído la flash ni se han consultado particiones actuales del dispositivo.

- BOARD_NAME: **spuc-s3-n16r8-dualmic-st7789**, igual al de 2C.
- **CONFIG_SPUC_AFE_FETCH_GATE desactivado**; **CONFIG_SPUC_TX_TRACE activado**.
- El contraste efectivo de SDK con 2C registrado en 2E sólo añade Trace; mantiene
  sondeo 20 ms e ingreso asíncrono. No es el preliminar con otro SKU.
- B no se ha instalado, editado o recompilado. Su comportamiento real es desconocido.

## 6. Recomendación para decidir sobre B

B conserva valor experimental para separar el paquete de trazas de Gate con SKU
normal. **Puede proponerse como siguiente ensayo breve condicionado**, no como
firmware corregido ni aceptado. Antes debe acordarse la captura de un solo
propietario/descriptor, sin el supervisor de reapertura que contaminó el final de A.
Esta recomendación no autoriza modificar scripts ni realizar la instalación ahora.

Si se autoriza en otra operación: preflight fresco de identidad/hash/particiones,
una escritura de aplicación y verify, preservación NVS/OTA y recuperación 2C
archivada. Una voz breve primero; ante entrecortado extremo, excepción, pérdida
sostenida o fallo de sesión detener actividad, guardar logs y no restaurar otra
versión automáticamente. Escalar a respuesta larga/música sólo si es estable.
Registrar marcas humanas, ventanas, sobrescrituras y cierres. B no instrumenta
suficientemente reset/feed para dar por resuelto el drop de A.

| Resultado posterior de B | Lo que respaldaría, sin certificar causa única |
| --- | --- |
| Extremos con B, no con A/2C | Paquete trace suficiente bajo esa carga; separar después locks, ISR y logging |
| B y A sin extremos, 2D sí | Interacción Gate×trace, SKU antiguo o carga externa; no se elige entre ellos |
| Drop MMR también con B | Problema compartido de control/carga o efecto trace; Gate no sería requisito necesario |
| Sólo A muestra drop en nuevas comparaciones | Mayor sospecha sobre Gate/control, todavía con evidencia insuficiente por un solo episodio |

Para el origen exacto del drop de A y del reinicio se necesita otra fase de
instrumentación/validación; no se aumentan buffers/timeouts/prioridades para
ocultarlos. No es necesario declarar resueltos ambos para reconocer que B es
una comparación útil, pero sí mantenerlos como incidencias abiertas y controlar
el procedimiento de captura antes de obtener más medidas.

## 7. Reanudación y contraste de lectura con SPuCAssistant

Al reanudar se comprobó que este informe existía (324 líneas antes de esta
ampliación), terminaba sin marcadores pendientes y que las evidencias derivadas
estaban disponibles. Se volvió a ejecutar `git diff --check`: correcto. No se
ha dado por ejecutado ningún comando sólo por aparecer en el historial.
Se conservan **18 drop, 15 flushed, 995 accepted y 962 Pop inferidos**, sin
convertir ese balance en una causa única ni en 962 feeds ESP-SR.

La conexión GitHub autorizada permitió consultar **sólo lectura** del repositorio
privado `serper/SPuCAssistant`. Su rama por defecto `master` apuntaba al commit
**20926ee98ec2189bb19a58cd198fa8ba2c1b1ae7**, el mismo usado en la referencia de
fase 1. Se fijaron las lecturas a ese commit, no a una rama mutable. Copias
privadas de los tres archivos y sus hashes están en `spuc-reference/` dentro de
las evidencias de este análisis; no se incorporan a componentes funcionales.

Fuentes examinadas:

- [audio_hal.c](https://github.com/serper/SPuCAssistant/blob/20926ee98ec2189bb19a58cd198fa8ba2c1b1ae7/components/audio_hal/audio_hal.c).
- [esp_sr_afe.c](https://github.com/serper/SPuCAssistant/blob/20926ee98ec2189bb19a58cd198fa8ba2c1b1ae7/components/esp_sr_afe/esp_sr_afe.c).
- [snapclient_lite.c](https://github.com/serper/SPuCAssistant/blob/20926ee98ec2189bb19a58cd198fa8ba2c1b1ae7/components/snapclient_lite/snapclient_lite.c).

### Jerarquía de tareas: declaraciones, no perfil físico

| Camino | SPuCAssistant, fuentes fijadas | Xiaozhi A / baseline |
| --- | --- | --- |
| Recepción musical | snapclient, prioridad 18, core 0 | Recepción de protocolo → cola Opus; no equivalencia directa de tarea |
| Planificación musical | scheduler separado, prioridad 22, core 0 | Sin ese scheduler de PCM fechado |
| Mezcla/escritura I²S | audio_mixer, prioridad 22, core 1, stack 6144 | audio_output, prioridad 4, sin afinidad, stack 4096 |
| Procesamiento AFE de aplicación | esp_sr_afe, prioridad 14, core 1 | afe_ingress prioridad 3/core 0 y audio_afe prioridad 3/sin afinidad |
| Tarea interna AFE/SE | Se solicitan explícitamente prioridad 14/core 1 antes de afe_config_check | No se fijan esos campos en la placa; inicializador SDK analizado: 5/core 0, no medición runtime |
| Encode/decode | Este snapclient admite PCM estéreo 16 bits; no tiene el par Opus de Xiaozhi | Encode y decode comparten opus_codec, prioridad 2/sin afinidad |

La comparación describe código, no tiempos CPU obtenidos en ese SPuCAssistant
ni una garantía de que todas las tareas del vendor usen aquellos valores. Los
campos preferred controlan la tarea SE documentada; no enumeran todas las tareas
internas ESP-SR. No se verificó una configuración runtime concreta de SPuCAssistant
ni se traslada la validación física indicada por el usuario a este commit como
si se hubiera medido nuevamente.

La relación relativa es importante: en SPuCAssistant, mixer 22 preempta al AFE
14 en core 1 y scheduler 22 preempta al receptor 18 en core 0. En Xiaozhi, salida
4 supera a AFE 3, pero **la producción de PCM por Opus 2 queda por debajo de AFE**.
Una salida prioritaria no puede reproducir PCM que aún no se ha generado. Esto
refuerza el interés de medir la tarea compartida antes de decode; no demuestra
que subir Opus a 22, mover núcleos o copiar buffers vaya a arreglarlo.

### Esperas feed/fetch y servicio del AFE

En `esp_sr_afe_task` (aproximadamente líneas 480–620) una misma tarea toma mic y
referencia de anillos, construye MMR, ejecuta feed y después fetch según geometría.
Hay priming de hasta cuatro chunks, máximo ocho chunks por ciclo y
`fetch_with_delay(..., 0 ticks)` cuando la API está disponible; el fallback fetch
no explicita ese límite. No consulta una disponibilidad vendor infalible.

El bucle usa taskYIELD en tres iteraciones de cada cuatro y **vTaskDelay(1 tick)**
en la cuarta. Cuando no procesa, espera notificación con pdMS_TO_TICKS(1 ms).
Si el tick fuese 100 Hz, esa última conversión puede ser cero: no se debe confundir
con el vTaskDelay de un tick ni presentar taskYIELD como cesión garantizada a
tareas de menor prioridad. La ruta condicional MEDIAPLAYER contempla espera más
larga en suspensión; no se ha demostrado que ese modo estuviese activo.

Xiaozhi A conserva captura y AFE desacoplados mediante cola MMR con generaciones;
feed y fetch son tareas diferentes, el fetch justificado tiene hasta 100 ms y
reset/controles se serializan con feed mediante try_lock. 2C/B usan el sondeo de
20 ms. SPuCAssistant usa otro ensamblado mic/referencia y ring de salida, y fija
`afe_ringbuf_size=32` y `fixed_output_channel=true`. Esas diferencias de estado,
memoria y salida impiden recomendar un trasplante automático del bucle o de su
configuración acústica. No se ha cambiado ninguno de esos parámetros en Xiaozhi.

### Protección de reproducción y límites de la analogía

`audio_hal` separa fuentes mediante anillos en PSRAM (64 KiB y 256 KiB), prebuffer,
mezcla y DMA TX de 16 descriptores ×512 frames. La fuente musical tiene prebuffer
por defecto 800 ms en HAL; `snapclient_lite` configura el local a 300 ms, por lo
que **800 ms no es una medida del valor efectivo durante una sesión musical**.
El scheduler usa un objetivo de pipeline de 350 ms, cola temporal de hasta 96
chunks, adelanto si el pipeline está bajo y modo refill cuando se vacía. Esas
reservas y políticas son distintas de la cola PCM Xiaozhi de dos bloques de 60 ms.

El mixer espera `portMAX_DELAY` en I²S para regularse con backpressure, retrasa si
no tiene datos y publica la referencia del mix antes de escribir. Xiaozhi tiene
otra referencia basada en historia de DMA, cancelación/generaciones y escrituras
acotadas. No se presume equivalencia de alineación acústica ni de latencia.

`handle_codec_header` de snapclient_lite sólo arma el stream PCM; advierte para
otros códecs. Por tanto, **estos tres archivos no prueban que SPuCAssistant resuelva
la competencia encode/decode Opus**. Su camino musical evita esa carga de decode
en el ESP. Tampoco se han inspeccionado aquí todos los consumidores/productores
de voz del proyecto para atribuirles una política Opus equivalente.

Conclusión de código: separar recepción, calendario y escritura, dar precedencia
a reproducción y mantener reserva protege contra jitter de ese diseño. Son
principios para investigar, no evidencia de CPU suficiente en Xiaozhi. Los mayores
buffers pueden intercambiar cortes por latencia/memoria; las prioridades altas
pueden perjudicar captura, red o watchdog. No se introducen Snapcast/Wyoming,
ningún componente de SPuCAssistant, ni sus números de prioridad en Xiaozhi.

## 8. Estrategia de diagnóstico FreeRTOS, propuesta y no ejecutada

B sigue siendo el binario existente y no incorpora esta estrategia adicional.
Su prueba, si se autoriza después, debe conservar el aislamiento del experimento.
Para una fase de instrumentación posterior, separada y autorizada:

1. **Inventario efectivo:** nombres, prioridades base/efectiva, afinidad, estado y
   stack HWM de audio_input, ingress, fetch, Opus, output y tareas internas SE,
   además de red, timer e idle. Comparar con las declaraciones; una afinidad
   solicitada no equivale a ocupación CPU observada.
2. **Relojes separados:** pared monotónica en entry/exit de vuelta Opus, encode,
   decode, espera de decoder/audio_queue/input_buffer_mutex y feed/fetch/control.
   CPU por tarea mediante run-time stats o traza de cambios de contexto con
   reloj y SMP correctamente configurados. No usar tick count como perfil fino
   de cómputo ni restar medidas de núcleos distintos como si fueran una sola CPU.
3. **Ready frente a bloqueado:** correlacionar task switch/ready/blocked y dueño
   del mutex. Un hueco antes de decode con Opus ready apunta a falta de servicio;
   blocked puede apuntar a mutex/cola; encode activo explica trabajo de su misma
   tarea. Herencia de prioridad se comprueba con prioridad efectiva del dueño,
   no se deduce únicamente de un tiempo de pared largo.
4. **Disparo por saturación MMR:** buffer acotado que preserve antes/después de
   overflow: seq/epoch, depth, pending flags, solicitud y final de reset/control,
   feed/fetch en curso y estado de aplicación. Conservar drop separado de flushed
   y rejected. Hace falta el estado del bloque ya extraído y esperando controles,
   no sólo la edad en Pop. No registrar UART por bloque ni desde ISR.
5. **Coste de observación:** publicar desde baja prioridad, medir máximos de
   sección crítica y tiempo ISR; evitar obtener listados globales o formatear
   logs bajo locks de audio. Comparar con la misma carga sin perfil y anotar
   pérdidas del propio trazador. No atribuir una ralentización del profiler al
   firmware de referencia.
6. **Casos separados:** entrada/salida de speaking, goodbye/idle, interrupción,
   red/ahorro Wi-Fi y reproducción sostenida. Medir budgets a partir de periodos
   reales (10 ms captura, geometría feed/fetch, 60 ms Opus), sin aumentar buffers,
   timeouts o prioridades hasta tener evidencia de cuál consume ese presupuesto.

No se habilitaron opciones FreeRTOS ni se compiló o ejecutó nada en hardware.
Los contadores runtime disponibles en A no permiten reconstruir este perfil a
posteriori. El resultado esperado es distinguir CPU, desplanificación y espera,
no volver a llamar «decode de 118 ms» a 118 ms de CPU sin medirlo.

## 9. Procedimiento UART de un único descriptor durante toda la captura

La propuesta de la sección 3 se concreta en una **sesión de propietario único**:

```text
Mantenimiento autorizado → establecer propietario/descriptor → arranque acordado
→ espera → conversación → respuesta larga → música → interrupción → cierre
→ espera final → finalizar ventana y guardar evidencias → liberar descriptor
```

Desde el arranque acordado hasta finalizar esa ventana, ningún límite de archivo,
cliente UI o timeout de una fase debe cerrar el descriptor. El lector sigue vivo
cuando el usuario tarda en contestar; sólo cambia la etiqueta de fase o el archivo
de salida. Si se agota el presupuesto de tiempo, se cancela el ensayo como tal:
**no** se arranca capture_follow como sustituto. Se puede desacoplar el cliente
interactivo del propietario serie, manteniendo una sola conexión al TTY.

Para capturar exactamente desde el último verify de una instalación futura,
el propietario debería conservar el handle durante verificación/reset/captura,
o la transferencia al monitor debe terminar antes del reset deliberado y del
inicio de la ventana evaluable. Esta arquitectura se especifica en papel; no se
ha implementado ni se promete que el actual CLI esptool comparta automáticamente
su descriptor con otro proceso. Durante la ventana no habrá herramientas
adicionales que abran el TTY ni modificaciones de termios/DTR/RTS.

Al final, el cierre único queda fuera de la ventana útil y se declara su posible
efecto; si se exige también neutralidad del cierre, debe mantenerse el propietario
abierto o validarse antes la ruta de control/puente. No se puede prometer con
sólo lectura de fuentes que un os.open/os.close nuevo no pulsará EN. No se harán
pruebas de reapertura en A para resolver esa incertidumbre durante este trabajo.

Antes de cualquier comparación B, acordar este procedimiento y una única
instalación autorizada por hash. A continúa instalada y B no está autorizada por
este informe. Ante cortes extremos, watchdog, fallo de sesión o saturación
sostenida, parar la actividad y preservar datos, sin restaurar automáticamente.

## 10. Cierre de la reanudación

Se verifican de nuevo la integridad de las evidencias originales A, el binario
B existente, su índice/manifiesto, Gate off y SKU normal; el nuevo extracto de
SPuCAssistant queda fijado por commit y hashes. Las medidas físicas siguen siendo
las de A/2C/2D ya conservadas. El balance de cola y el contraste de planificación
son inferencias estáticas. Causa del drop, de los chasquidos y de POWERON, coste
CPU efectivo y efecto causal del SKU permanecen pendientes.

No hay nueva instalación, acceso al dispositivo, recompilación, código funcional
modificado, cambio de prioridades/buffers ni push/merge. Se conservan las fuentes
y la configuración de Waveshare. El informe queda completo como análisis y plan;
no declara completada la validación física B ni el diagnóstico causal definitivo.
