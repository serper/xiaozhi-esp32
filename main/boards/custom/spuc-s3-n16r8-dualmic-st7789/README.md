# SPuC ESP32-S3 N16R8 DualMic + AEC + ST7789

Placa personalizada Wi-Fi para ESP32-S3-WROOM-1-N16R8 (16 MiB flash, 8 MiB
PSRAM octal), dos INMP441 y MAX98357A mono. Identidad OTA propia:
`spuc-s3-n16r8-dualmic-st7789`. No es compatible por identidad con una placa
Waveshare ni con el firmware SPuCAssistant.

## Cableado

| Dispositivo | Señal | GPIO |
| --- | --- | --- |
| INMP441 × 2, I²S1 | BCLK / WS / DIN | 18 / 7 / 17 |
| MAX98357A, I²S0 | BCLK / WS / DOUT | 14 / 15 / 16 |
| ST7789, SPI2 dedicado | MOSI / CLK / DC / RST | 8 / 9 / 12 / 13 |
| ST7789 | BLK PWM | 10 |
| ST7789 | CS | No utilizado (`GPIO_NUM_NC`) |

Los INMP441 comparten bus y deben seleccionar slots opuestos mediante L/R.
La salida mono se duplica en los slots físicos L/R; no se suman los micrófonos.
Altavoz previsto: 4 Ω, 3 W. Alimentación de pantalla de 5 V según el módulo
indicado; señales GPIO a 3,3 V. Verificar el circuito BLK del módulo antes de
conectar PWM. Salvo en la variante `-wifi-boot` (ver más abajo), no se inicializan
botones, cámara, táctil, batería ni LED.

## Compilación sin dispositivo

Usar ESP-IDF >=6.0.1; esta fase usa la instalación existente 6.0.3. Compilar en
un worktree separado para no reconfigurar el build de otra placa:

```sh
source $IDF_PATH/export.sh
idf.py --version
python scripts/build.py custom/spuc-s3-n16r8-dualmic-st7789 \
    --name spuc-s3-n16r8-dualmic-st7789 --language es-ES \
    --wake-word wn9_alexa --build-options-json '{"aec_mode":"device"}'
```

Se reutilizan los defaults S3: CPU 240 MHz, flash 16 MiB, PSRAM octal 80 MHz y
`partitions/v2/16m.csv`. El build genera assets con el modelo Alexa seleccionado;
no se añade una partición de modelos separada. El idioma/modelo siguen siendo
opciones del build. Sin credenciales Wi-Fi, `WifiBoard` abre el aprovisionamiento
normal por hotspot. No hay un botón físico de recuperación definido por esta placa.

## Audio y referencia

- Captura y salida a 16 kHz. RX Philips estéreo de 32 bits; conversión con signo
  `raw >> 16`, sin ganancia adicional. AFE recibe exactamente `M0,M1,R` PCM16.
- Volumen de salida lineal, limitado a 0–100, aplicado una vez antes de duplicar
  mono en los slots. La referencia contiene ese mismo PCM después del volumen.
- DMA RX: 4 × 160 frames × 8 bytes = 5.120 bytes. DMA TX: 4 × 160 frames × 4
  bytes = 2.560 bytes; slots físicos de 32 bits con palabras PCM16 empaquetadas.
  Capacidad nominal de cada DMA: 40 ms; no equivale a latencia medida.
- Buffers de trabajo como miembros preasignados: RX32 1.280 B, micros pendientes
  640 B, MMR 960 B, referencia 320 B, TX 640 B y silencio 640 B. Historial de
  referencia: 16 bloques de 160 muestras mono (5.120 B de PCM + timestamps).
- Cola RX propia: cuatro bloques con 1.280 B PCM32 cada uno, timestamp EOF y
  secuencia. La copia se realiza desde DMA antes de reciclar el descriptor.
- No hay asignaciones de buffers por bloque en el codec. El AFE sigue siendo el de Xiaozhi; se añade una tarea de ingestión para
  desacoplar su feed de la captura. No se añade otra tarea de reproducción.

La callback TX copia **160 muestras mono ya transmitidas** desde el descriptor
DMA, antes de que el driver lo limpie. No se publica referencia a partir de la
mera aceptación de un `write`. Así, los bytes no escritos no generan referencia
y los silencios físicos de DMA también quedan representados. La copia fija de
320 B en ISR es una decisión deliberada: no se pueden guardar punteros a esos
buffers porque IDF los borra/reutiliza al salir de la callback. No se llama al
AFE ni se asigna memoria en ISR. La opción ISR IRAM-safe no se habilita por esta
placa; si se activa en el futuro se deberán trasladar código y datos pertinentes.

Las callbacks RX copian juntos PCM32, EOF y secuencia en la cola propia. No se
usa `i2s_channel_read()` ni se empareja su cola de punteros con una FIFO de
timestamps independiente. Si el consumidor se retrasa, se descarta el bloque
más antiguo y se cuenta la pérdida; no se reinicia RX. Al detectar un salto de
secuencia se descarta también el bloque pendiente anterior al salto. Se retiene
un bloque de captura (10 ms) antes de formar MMR para dar margen a la callback TX.
El historial sitúa las muestras por EOF menos duración de bloque; la búsqueda
redondea al frame más cercano y rellena las partes ausentes con silencio.
`AUDIO_REFERENCE_DELAY_US` comienza en cero y debe calibrarse por correlación.
No se ha validado en hardware el desfase, jitter ISR, deriva de relojes ni AEC.

RX acepta peticiones lógicas parciales de frames MMR y sólo devuelve éxito si
completa toda la petición. Una callback con tamaño distinto de 1.280 B se cuenta
como geometría inválida. La espera de bloque mantiene el deadline de 60 ms,
con semáforo de hasta 20 ms. Con FreeRTOS a 100 Hz hay cuantización de hasta
un tick (10 ms); una espera inferior a un tick nunca se convierte en polling.
No se amplían los plazos para ocultar pérdidas ni se reinicia hardware al vencer.
TX conserva el offset en bytes ante escrituras parciales, con el mismo deadline
de 60 ms e intentos I²S de 20 ms. Un TX fallido o cancelado a mitad de bloque detiene la
transferencia y limpia DMA para evitar que una palabra incompleta contamine la
siguiente. No se mantienen mutex globales durante I/O.

Durante los 120 ms iniciales de escucha el servicio consume y descarta PCM, en
vez de dejar RX sin leer. La cola de punteros interna de IDF tiene tres entradas
para cuatro descriptores (30 ms útiles); ya no es la fuente de datos del codec.

La cancelación usa generaciones: el core invalida la generación sin esperar,
y `AudioOutputTask` despierta aunque no haya audio en cola para ejecutar
`FlushOutput()`. Este detiene TX, precarga silencio en **todos** los descriptores,
borra el historial y vuelve a activar TX. Los paquetes ya retirados de la cola
también llevan su generación y se rechazan si han quedado obsoletos. La
cancelación no es instantánea: una escritura en curso puede tardar hasta su
timeout antes de que la tarea limpie DMA; medir ese intervalo en fase 2B.

TX conserva físicamente sus relojes y envía silencio durante el idle lógico,
incluso cuando el servicio marca la salida desactivada. Se priorizan referencia
continua y ausencia de reinicios de reloj; medir consumo. RX sí sigue los ciclos
de activación del servicio. No asumir ahorro de energía equivalente a otras placas.

## AFE, UI y diagnóstico

Se conserva un solo AFE FD/LOW_COST con AEC, VAD, WakeNet Alexa y preferencia por
PSRAM. Para codecs con varios micrófonos se solicita SE y se evita fijar el
canal de salida al primer micro. El arranque rechaza una configuración que
desactive SE, altere los canales de entrada o no entregue salida mono. Los logs
muestran formato solicitado, parámetros después de `afe_config_check`, geometría
feed/fetch y pipeline; esos valores de ejecución requieren un arranque real.

Pantalla inicial: ST7789 RGB565, 240 × 240, SPI modo 3 a 1 MHz, RGB, inversión
activada, offsets cero, sin espejo ni rotación. Se usa la UI clásica existente,
emojis estáticos de 32 px y cola SPI de profundidad 2. No se activan GIF ni un
refresco completo periódico nuevo. Validar colores, orientación, bordes y PWM.

`CONFIG_SPUC_AUDIO_DIAGNOSTICS` activa temporalmente los informes cada cinco
segundos, también si no hay captura. Se ejecutan en el daemon FreeRTOS de
prioridad 1, no en `AudioInputTask` ni en ISR, para evitar esperas UART en RX.
Puede desactivarse al terminar la validación. `SpucAudio` informa:

- `rx`: frames RX válidos; `accepted`: frames aceptados por el driver TX;
  `dma`: frames TX completados, incluidos silencios.
- `ref_missing`: frames de referencia sin cobertura temporal, rellenados con
  cero. El silencio cubierto por un descriptor no cuenta como underflow.
- `wraps`: sobrescrituras del historial circular de 160 ms; son normales en
  funcionamiento continuo. Una referencia solicitada fuera de él incrementa
  `ref_missing`; no se crea una cola ilimitada.
- `rx_ovf`/`drop`: bloques sobrescritos de nuestra cola RX; `errors`: fallos de
  transferencia/peticiones completas; `partial_tx`: escrituras parciales.
  El campo legado `partial_rx` queda a cero al no usar lecturas RX del SDK.
- `active`, `req`, `dma_bytes`, `blocks`, `bad`, `timeout`, `gap`, `qmax`,
  `enable`: estado, unidades solicitadas, geometría de callbacks, bloques
  recibidos, errores de geometría, ausencia de EOF, discontinuidades, máximo de
  cola y activaciones/desactivaciones reales.
- `reason`: último fallo RX: 0 ninguno, 1 desactivado, 2 petición inválida,
  3 deadline sin bloque, 4 geometría DMA. No se borra al recuperarse.
- `max_us consumer/wait/read/dma`: máximos de intervalo entre lecturas, espera
  de bloque, duración de `Read()` e intervalo EOF. Son acumulativos por arranque;
  los saltos durante conexión/pausa deben distinguirse de escucha estable.

Los contadores son acumulativos uint32 y pueden hacer wrap en sesiones largas.
El firmware registra PSRAM detectada y el AFE informa heap interno antes/después
de inicializar. CPU, máximos de stack y latencia se deben medir en hardware.

## Pruebas y siguiente fase

```sh
python -m unittest discover -s scripts/tests -p test_spuc_dualmic.py -v
python -m unittest discover -s scripts/tests -p test_audio_output_cancel.py -v
python -m unittest discover -s scripts/tests -p test_audio_capture_warmup.py -v
python -m unittest discover -s scripts/tests -p test_spuc_lcd_diagnostic.py -v
python -m unittest discover -s scripts/tests -v
```

Las pruebas específicas compilan el codec real contra I²S/reloj simulados y
ejecutan los métodos reales del servicio para validar carreras de cancelación.
Requieren un compilador C++23 nativo; no sustituyen grabaciones ni instrumentación.

La variante `spuc-s3-n16r8-dualmic-st7789-lcd-diagnostic` activa
`CONFIG_SPUC_LCD_DIAGNOSTIC`: patrón directo con barras RGB, borde blanco y
línea central negra durante tres segundos antes de iniciar LVGL/audio. Usa
una fila DMA de 480 B y espera cada transferencia antes de reutilizarla; no
registra callbacks que puedan competir con las de LVGL. Mantiene GPIO, modo
SPI, frecuencia, inversión y offsets de la variante normal.

```sh
python scripts/build.py custom/spuc-s3-n16r8-dualmic-st7789 \
    --name spuc-s3-n16r8-dualmic-st7789-lcd-diagnostic --language es-ES \
    --wake-word wn9_alexa --build-options-json '{"aec_mode":"device"}'
```

Los cambios de captura y el procedimiento físico se describen en el
[informe de diagnóstico](../../../../docs/esp32s3-n16r8-dual-mic-phase2b1-diagnostico.md).
Los nuevos binarios todavía no se han instalado; se requiere autorización de flasheo.

El informe [de fase 2A](../../../../docs/esp32s3-n16r8-dual-mic-phase2a.md)
registra los artefactos y las verificaciones. La fase 2B requiere autorización
independiente para instalar en el dispositivo y verificar micrófonos por separado,
playback, alineación de referencia, AEC/doble habla, Alexa, interrupción, UI y
reconexiones. Esta fase no ejecuta ningún comando de flasheo.

## Diagnóstico de latencias (fase 2B.2)

La variante `spuc-s3-n16r8-dualmic-st7789-latency` activa sondas temporales
con `CONFIG_SPUC_LATENCY_DIAGNOSTICS`, snapshots de tareas y publicación desde
una tarea de prioridad 1. No activa el patrón LCD ni ajusta el audio.
El [informe de latencias](../../../../docs/esp32s3-n16r8-dual-mic-phase2b2-latencias.md)
detalla las unidades, agrupación de estados, interpretación de silencios TX,
coste de instrumentación y prueba física pendiente. Los bloques DMA a cero
son observaciones, no un contador demostrado de underruns.

## GMT130-V1.0: comparación SPI (fase 2B.3)

Los artefactos históricos de modo 0 y modo 3 se conservan archivados. Desde
fase 2C todas las variantes de esta placa usan modo 3 a 1 MHz, sin CS; se retira
la selección de modo 0. No cambian orientación, inversión, offsets, RESET ni
comandos de inicialización. La comparación anterior está documentada en
[informe 2B.3](../../../../docs/esp32s3-n16r8-dual-mic-phase2b3.md).
Estas variantes LCD requieren autorización propia antes de instalarse.

## Filas GMT130-V1.0 (fase 2B.5)

`spuc-s3-n16r8-dualmic-st7789-row-diagnostic` conserva modo 3 a 1 MHz y la
inicialización, y ejecuta sólidos, bandas, regla Y numerada y el mismo dibujo
por 1/8/240 filas antes de LVGL. El cuadro completo se omite si no hay memoria
DMA interna suficiente. Ver [preparación y protocolo físico](../../../../docs/esp32s3-n16r8-dual-mic-phase2b5.md).
No se instala sin autorización específica.


## Variante normal de fase 2C

La variante normal mantiene LCD modo 3/1 MHz y arranca directamente con Xiaozhi:
`SPUC_LCD_DIAGNOSTIC=n`, `SPUC_ROW_DIAGNOSTIC=n`, sin patrones ni esperas de
prueba. `SPUC_ASYNC_CAPTURE=y` separa captura y feed AFE mediante doce bloques
MMR de 10 ms en PSRAM, con edad máxima 120 ms, generaciones y descartes explícitos.
El metadato EOF/secuencia corresponde al mismo PCM y referencia congelada;
no se altera `AUDIO_REFERENCE_DELAY_US`.

La tarea `afe_ingress` tiene prioridad 3/core 0 y stack PSRAM 4096 B; captura
conserva 8/core 0. La cola añade 11880 B PSRAM, no modifica el anillo DMA RX.
No hay asignación por bloque en la nueva ingestión. El logger existente publica
contadores MMR y antigüedad sin imprimir desde captura o ISR. Ver
[arquitectura, tests, hashes y aceptación física 2C](../../../../docs/esp32s3-n16r8-dual-mic-phase2c.md).
No se instala sin autorización independiente; la continuidad definitiva requiere
medición nueva en hardware.

## Experimentos offline 2E

- `spuc-s3-n16r8-dualmic-st7789-2e-a-fetchgate`: baseline 2C con FetchGate y sin trazas TX/RX.
- `spuc-s3-n16r8-dualmic-st7789-2e-b-trace`: sondeo AFE 2C con trazas TX/RX, sin FetchGate.

Ambas conservan audio, LCD modo 3/1 MHz, buffers y prioridades. Sus dos opciones
se fijan explícitamente para evitar heredar la selección del build anterior.
El CLI asigna normalmente un BOARD_NAME distinto a cada perfil. Para comparar
una sola dimensión, los artefactos finales 2E se recompilan con BOARD_NAME igual
al normal 2C; el informe documenta este paso y su verificación. Las compilaciones
preliminares con otro SKU quedan separadas. No están validadas en hardware y
requieren autorización independiente para instalarlas. Véase [el informe 2E](../../../../docs/esp32s3-n16r8-dual-mic-phase2e.md).

### Perfil de planificación 2F (preparación offline)

`spuc-s3-n16r8-dualmic-st7789-2f-scheduling` activa
`CONFIG_SPUC_SCHED_DIAGNOSTICS`, manteniendo Gate y trazas 2D desactivados.
La variante normal deja esta opción desactivada. No cambia prioridades,
afinidades, colas PCM/MMR, AEC ni LCD. El artefacto controlado conserva el SKU
normal de 2C; el comando canónico por sí solo usaría el nombre del perfil.

El perfil usa contabilidad de cambios de contexto del kernel IDF probado,
spans pared/ejecución y dos circulares acotados en PSRAM (MMR/TX), con un
publicador de baja prioridad. No es un detector definitivo de underrun ni una
reparación acústica. Véanse costes, límites, hashes y pruebas en
[el informe 2F](../../../../docs/esp32s3-n16r8-dual-mic-phase2f.md).
No está instalado: cualquier validación física requiere autorización nueva.


## Experimento 2I: B-LCD-OFF

`spuc-s3-n16r8-dualmic-st7789-2i-lcd-off` añade únicamente
`CONFIG_SPUC_LCD_SUPPRESS_REFRESH` al baseline B (trazas B activas, Gate,
perfilador 2F y G-O apagados). El procedimiento controlado del informe 2I conserva
el SKU normal y SPI modo 3 a 1 MHz. No modifica la variante ni el artefacto G-O.

El panel se inicializa y conserva el tráfico de arranque de `SpiLcdDisplay`.
Una subclase de esta placa toma el mutex LVGL, drena SPI pendiente y sustituye
sólo el callback de flush por RGB565 swap + flush-ready síncrono, sin enviar
píxeles. LVGL sigue renderizando con el mismo buffer, timers y mutex. Tras el
mensaje de armado del modo, la imagen queda congelada en el último estado del
arranque: no es un fallo de la interfaz lógica. No hay conmutación runtime.

Ver `docs/esp32s3-n16r8-dual-mic-phase2i.md` para pruebas, hash y límites de la
comparación física. Preparación offline; instalar requiere autorización nueva.

## Variante `-wifi-boot`: BOOT largo abre la configuración Wi-Fi

`spuc-s3-n16r8-dualmic-st7789-wifi-boot` es el perfil B (TX_TRACE activo, LCD normal) con
`CONFIG_SPUC_BOOT_WIFI_CONFIG=y`. Mantener BOOT (GPIO0) 5 s llama al procedimiento
existente `WifiBoard::EnterWifiConfigMode()`: cierra la sesión de audio, para la estación y
abre el hotspot `Xiaozhi-XXXX` (abierto, `http://192.168.4.1`). No borra credenciales, activación
ni OTA. Pulsaciones cortas se ignoran; no hay botón en el resto de variantes. El SKU anunciado es
el normal (`spuc-s3-n16r8-dualmic-st7789`); construir con el helper controlado, no con el sufijo.
Si el portal queda sin atender, a los 600 s se cierra y se reintenta la red guardada
(`CONFIG_SPUC_BOOT_WIFI_CONFIG_TIMEOUT_S`, 0 = nunca). GPIO0 es de arranque: mantener BOOT durante
un reset entra en descarga, no en este modo.

### 2J.1 (`-wifi-boot-2j1`)

Añade `CONFIG_SPUC_BOOT_WIFI_CONFIG_SYNC_CLOSE=y`: en lugar del segundo fijo de
`EnterWifiConfigMode()`, la entrada al portal avanza por confirmaciones en la tarea principal
(cerrar sesión de audio → liberar protocolo → abrir portal). Si el cierre falla, se cancela sin
destruir nada. `main/session_close.h` es lógica común; `Application` añade
`CloseAudioSessionThen()`/`ReleaseProtocolThen()` y protege el manejo de desconexión frente a un
protocolo ausente. Informe: `docs/esp32s3-n16r8-dual-mic-phase2j1-wifi-boot-sync.md`.

## Variante `-2k-fetch-credits`: fetch del AFE guiado por créditos (2K.1)

`spuc-s3-n16r8-dualmic-st7789-2k-fetch-credits` es exactamente 2J.1 más
`CONFIG_SPUC_AFE_FETCH_CREDITS=y` (default `n`; excluye `SPUC_AFE_FETCH_GATE` y las variantes de
diagnóstico de latencia/scheduling). El AFE 2mic de ESP-SR 2.4.7 es síncrono: `feed()` deja los
datos legibles antes de volver (o devuelve 0 si su ring está lleno). Por eso cada `feed()`
**aceptado** suma feed/fetch = 1024/512 → 2 créditos (bajo `input_buffer_mutex_`, antes de
liberarlo) y `ProcessingTask` solo llama a `fetch_with_delay()` (20 ms, protección) mientras hay
créditos; si no, espera el bit `kFetchWake` del event group. Un fetch sin datos (`ret_value`;
`data_size` no prueba éxito) invalida los créditos pendientes de esa llamada, sin reintentos ni
sondas. Sin precalentamiento. Sin cambios de tamaños, tasas, AEC/SE/VAD ni WakeNet. Contadores
en la línea `AFE fetch:` cada 5 s; aviso propio limitado a 1/5 s. SKU normal; construir con el
helper controlado. Informes: `docs/esp32s3-n16r8-dual-mic-phase2k-afe-fetch.md`,
`docs/esp32s3-n16r8-dual-mic-phase2k-spucassistant-comparativa.md`.

## Variante `-2k2-diag`: contadores de diagnóstico sobre 2K.1

`spuc-s3-n16r8-dualmic-st7789-2k2-diag` es exactamente `-2k-fetch-credits` (2K.1) más
`CONFIG_SPUC_DIAG_2K2=y` (default `n`; depende de los créditos, de `SPUC_AUDIO_DIAGNOSTICS` y de las
run-time stats de FreeRTOS, ya activas). No cambia comportamiento: añade máximos por ventana con
marca de tiempo (esperas de ingesta, llamadas vendor del AFE, cierre de sesión y estados en la
tarea principal, espera del lock LVGL, encode/decode Opus, colas de encode/decode, huecos y saltos
de secuencia UDP, cadencia de escritura I2S) y la CPU por tarea. Las actualizaciones son atómicos
relajados (sin mutex, sin asignación, sin log por evento); una tarea de prioridad 0 imprime seis
líneas `D2K2` cada 5 s. Prioridades, afinidades, colas, SPI, Opus y AFE sin cambios. SKU normal;
helper `tmp/phase2k2-evidence/build_s3.py`. Informe:
`docs/esp32s3-n16r8-dual-mic-phase2k2-diag.md`.


## Variante `-2k3-lvgl`: la tarea principal no espera al lock LVGL (2K.3)

`spuc-s3-n16r8-dualmic-st7789-2k3-lvgl` es exactamente `-2k2-diag` más
`CONFIG_SPUC_MAIN_LVGL_NONBLOCKING=y` (default `n`; `SPUC_MAIN_LVGL_TRANSITION_TIMEOUT_MS=10`).
Las transiciones de estado ejecutan primero su trabajo de audio (voz, WakeNet, decoder) en el
orden original y después actualizan la pantalla con un lock acotado; si LVGL está ocupado, la
actualización se coalesce (solo el último estado) y se reintenta sin bloquear en el siguiente
tick. El tick de 1 Hz omite la barra de estado si el lock está ocupado. Contadores D2K2 `vdef`,
`tskip`, `vrec`. Prioridades, afinidades, SPI, LVGL, Opus, UDP y AFE sin cambios. Con el flag
apagado el binario es el de 2K.2-diag (solo constantes de línea). Informe:
`docs/esp32s3-n16r8-dual-mic-phase2k3-lvgl.md`.

## Variante `-2k4-lvgl-ui`: los visuales diferidos los dibuja la tarea LVGL (2K.4)

`spuc-s3-n16r8-dualmic-st7789-2k4-lvgl-ui` es exactamente `-2k3-lvgl` más
`CONFIG_SPUC_MAIN_LVGL_UI_APPLY=y` (default `n`; depende de `SPUC_MAIN_LVGL_NONBLOCKING`). En 2K.3
los visuales de estado aplazados solo se reintentaban con un intento sin espera en el tick de 1 Hz,
que con LVGL renderizando casi sin pausa fallaba durante segundos (24,3 s en campo). En 2K.4 la
última petición visual se guarda en atómicos y la dibuja un temporizador LVGL de 50 ms dentro de la
tarea LVGL, entre frames y con el lock ya tomado; nadie espera el lock. Las escrituras de pantalla
más recientes de la tarea principal (subtítulos, emociones, alertas) dibujan antes los visuales
pendientes bajo su propio lock (`VisualOrderGuard`), conservando el orden original. Prioridades,
afinidades, SPI, LVGL, Opus, UDP y AFE sin cambios. Con la opción apagada el binario es el de 2K.3
(solo constantes de línea). Informe: `docs/esp32s3-n16r8-dual-mic-phase2k4-lvgl-ui.md`.

## Variante `-2k5-lvgl-content`: subtítulos, emociones y alertas sin esperar a LVGL (2K.5)

`spuc-s3-n16r8-dualmic-st7789-2k5-lvgl-content` es exactamente `-2k4-lvgl-ui` más
`CONFIG_SPUC_MAIN_LVGL_UI_CONTENT=y` (default `n`; depende de `SPUC_MAIN_LVGL_UI_APPLY` y del estilo
de mensajes por defecto). Las escrituras de pantalla de la sesión (subtítulos STT/TTS, emociones,
alertas, mensajes custom/sistema, subtítulos de notificaciones, pista de arranque, notificación de
modo AEC) y los visuales de estado de 2K.4 van a un modelo de pantalla de último valor
(`main/display/screen_updates.h`: un estado/notificación, una emoción, una línea de chat; una
alerta abre un segundo lote para verse al menos un frame). Ningún escritor toma el lock LVGL; lo
dibuja el temporizador LVGL de 2K.4 o un intento sin espera. El contenido de una sesión ya
terminada se descarta. Contadores D2K2 nuevos `vcoal`, `vstale`, `lvrefr`. Con la opción apagada el
binario es el de 2K.4 (solo constantes de línea). Informe:
`docs/esp32s3-n16r8-dual-mic-phase2k5-lvgl-content.md`.

## Variante `-2k6e-opus-obs`: colocación de `opus_codec` (2K.6e, solo observación)

`spuc-s3-n16r8-dualmic-st7789-2k6e-opus-obs` es `-2k5-lvgl-content` con
`CONFIG_SPUC_OPUS_AFFINITY_PROBE=y` (sonda G-O) y `CONFIG_SPUC_DIAG_OPUS_PLACEMENT=y` (default `n`;
depende de `SPUC_DIAG_2K2` y de la sonda G-O, excluye `SPUC_DIAG_2K6`). `opus_codec` publica en
atómicos su afinidad y su núcleo en los límites de cada decodificación, codificación y apertura del
remuestreador de salida; el informador D2K2 añade una línea `opusp` cada 5 s (afinidad, cambios,
operaciones por núcleo y por afinidad, espera de `decoder_mutex_`, primera fijación y apertura del
remuestreador). Sin hooks, sin locks ni logs en la ruta de audio, sin cambios de prioridad ni de
afinidad. Con la opción apagada el código es el de 2K.5. Informe:
`docs/esp32s3-n16r8-dual-mic-phase2k6e-opus-obs.md`.

## Variante `-2k6f-opus-core1`: `opus_codec` con afinidad explícita al núcleo 1 (2K.6f)

`spuc-s3-n16r8-dualmic-st7789-2k6f-opus-core1` es `-2k6e-opus-obs` más
`CONFIG_SPUC_OPUS_PIN_CORE1=y` (default `n`; depende de la placa y de `!FREERTOS_UNICORE`).
`opus_codec` se crea con `xTaskCreatePinnedToCore(…, 1)` en lugar de `xTaskCreate()`, con el
mismo nombre, pila, prioridad (2) y orden de creación. No cambia la afinidad de ninguna otra tarea.
Las sondas de 2K.6e (`opusp`, G-O, D2K2) siguen midiendo lo observado. Un fallo de creación se
registra con un log de error; como antes, no hay reintento. Informe:
`docs/esp32s3-n16r8-dual-mic-phase2k6f-opus-core1.md`.

## Variante `-display-rot180-spi40`: pantalla girada 180° y SPI a 40 MHz

`spuc-s3-n16r8-dualmic-st7789-display-rot180-spi40` tiene exactamente las opciones de
`-2k6f-opus-core1` (la base de `esp32s3-voice-v1.0.0`). Lo único que cambia está en `config.h`:
`DISPLAY_SPI_HZ` pasa de 1 MHz a 40 MHz y `DISPLAY_MIRROR_X`/`DISPLAY_MIRROR_Y` a `true`
(`DISPLAY_SWAP_XY` sigue en `false` y el modo SPI en 3). El giro lo aplica el camino existente:
`SpiLcdDisplay` entrega los indicadores a `esp_lvgl_port`, que llama a `esp_lcd_panel_mirror()`.
No se envía ningún comando SPI a mano.

La línea `SpucLCD` del arranque informa ahora de `mirror_x`, `mirror_y`, `swap_xy`, el offset y el
giro resultante, en lugar de un `rotation=0` fijo.

Las variantes anteriores comparten este `config.h`, así que también heredan los 40 MHz, el giro y el
offset. `-row-diagnostic` sigue compilando: su `static_assert` solo exige el modo SPI 3.

La prueba física con offset 0 mostró la imagen desplazada hacia arriba. La RAM del ST7789 es de
240 × 320 y el panel de 240 × 240; con MADCTL MY la ventana visible son las últimas 240 filas de
RAM, así que `DISPLAY_OFFSET_Y = 80` (y `DISPLAY_OFFSET_X = 0`). `SpiLcdDisplay` lo aplica con
`lv_display_set_offset()`, que suma el offset al área de cada volcado; no se usa
`esp_lcd_panel_set_gap()` para no duplicarlo.

Validado físicamente (candidata con `DISPLAY_OFFSET_Y = 80`, commit `33ed1a169807dfe441efea3dc1de0f71dcf74ee2`,
`xiaozhi.bin` SHA-256 `6e10dba783ff7c842728ec93b015d1281982a7469054cc0b38c56beaf97259f1`): SPI a 40 MHz
modo 3, giro 180°, `MIRROR_X`/`MIRROR_Y` en `true`, `SWAP_XY` en `false`, offsets X 0 / Y 80, sin
desplazamiento ni corrupción visible, con cables Dupont de 20 cm; audio y conversación correctos.
Informe, manifiestos y hashes de las dos instalaciones: `docs/esp32s3-voice-display-validation.md`.

## Variante experimental `-expressions-1`: cara animada (ojos)

`spuc-s3-n16r8-dualmic-st7789-expressions-1` tiene exactamente las opciones de
`-display-rot180-spi40` más `CONFIG_SPUC_EXPRESSIONS=y` y `CONFIG_SPUC_EXPRESSIONS_DIAG=y`. Ambas
opciones están desactivadas por defecto; con ellas desactivadas la imagen no cambia.

- `ExpressionDisplay` (`expression_display.{h,cc}`) hereda de `SpiLcdDisplay` y sustituye el emoji
  clásico por dos ojos. El texto, el estado y las barras se dibujan como antes.
- La lógica es `expr::ExpressionModel` y el dibujo `expr::EyesRenderer` (nueve objetos LVGL
  persistentes) con `expr::ExpressionDriver` (un `lv_timer` en la tarea LVGL), en
  `main/display/expression/`.
- No se tocan `Application`, `ScreenUpdates`, audio, protocolos, red, prioridades, afinidades ni SPI.
- Con `CONFIG_SPUC_EXPRESSIONS_DIAG`, una línea `SpucExpr: expr ...` cada 10 s con el coste
  (render por CPU, duración de la callback de volcado, esperas de volcado, retención del lock fuera
  de la tarea LVGL, píxeles enviados y áreas invalidadas).

Diseño y resultados: `docs/esp32s3-voice-expressions-design.md`. Primera prueba física
(imagen `aa7b3d93…`, commit `35f9b11`) satisfactoria: `docs/esp32s3-voice-expressions-validation.md`.

## Variante experimental `-expressions-2`: ojos ovalados sobre fondo negro

`spuc-s3-n16r8-dualmic-st7789-expressions-2` = `-expressions-1` + `CONFIG_SPUC_EXPRESSIONS_OVAL=y`
(desactivado por defecto). Mismo modelo, tiempos, driver y regulador; cambia solo el renderer:
`expr::OvalEyesRenderer` (`main/display/expression/oval_renderer.{h,cc}`) dibuja elipses reales,
rasterizadas con enteros en dos imágenes RGB565 persistentes, sobre una escena siempre negra y con
una paleta pensada para el fondo negro. `-expressions-1` sigue usando `expr::EyesRenderer`.
Con esa opción, además, las barras superior e inferior y sus textos se dibujan claros (`#F5F5F5`)
sobre negro en cualquier tema. Diseño y resultados: `docs/esp32s3-voice-expressions-2.md`.
