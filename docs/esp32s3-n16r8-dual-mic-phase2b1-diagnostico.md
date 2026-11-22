# ESP32-S3 DualMic — diagnóstico de fase 2B.1

Fecha: 2026-11-17. **Corrección local de captura implementada y compilada;
validación física pendiente. No se ha vuelto a flashear.**

Se demuestra un fallo de recuperación del códec y una pausa de consumo de
120 ms incompatible con su cola RX anterior. Se corrigen ambos, junto con el
emparejamiento inseguro de audio/timestamps. El periodo exacto de 110–130 ms
observado por el usuario aún requiere una traza instrumentada en el dispositivo;
no se atribuye exclusivamente al warm-up ni se da por resuelta la voz enviada.
La causa de la pantalla sin imagen continúa pendiente; hay una variante con
patrón directo para aislarla de LVGL.

## Alcance y evidencia de partida

Se leyeron los informes [2A](esp32s3-n16r8-dual-mic-phase2a.md) y
[primer arranque](esp32s3-n16r8-dual-mic-phase2b1.md). Esta fase incorpora la
observación posterior del usuario: Wi-Fi aprovisionada, registro completado,
Alexa reconocida, MQTT y saludo funcionando, voz de conversación defectuosa y
**retroiluminación encendida sin imagen**. Esas observaciones no son nuevas
mediciones realizadas durante este diagnóstico.

- Worktree: `<repo>/.worktrees/spuc-s3`.
- Rama: `dev/esp32s3-n16r8-dual-inmp441-aec`; base `42a58bc`.
- Implementación anterior: `b787a9b`, informe 2A `6d3e602`.
- SDK conservado: ESP-IDF 6.0.3, instalación `release-v6.0/esp-idf` existente.
- Evidencias locales ignoradas: `tmp/phase2b1-diagnostico-evidence/`.
- Se conservaron los binarios originales en `installed-phase2a/` antes de
  reconstruir; sus hashes coinciden con el informe de primer flasheo.
- El respaldo físico previo de 16 MiB continúa en
  `tmp/phase2b1-evidence/flash-before.bin`. No se obtuvo otro respaldo ni se
  abrió `/dev/ttyACM0` en esta fase.

No se modifican protocolos, MCP, credenciales, dependencias, pines de otras
placas ni el worktree Waveshare. No hubo push, merge ni flasheo. Los cambios
de fuentes quedan locales para revisión; `manifest.json` registra sus hashes.

## Captura: contrato y origen de los reinicios

El recorrido es `AudioInputTask -> ReadAudioData -> AudioCodec::InputData ->
DualMicI2sAudioCodec::Read`. `InputData()` sólo comprueba que `Read()` devuelva
un valor positivo: el códec debe completar el vector entero o devolver cero.
El AFE acumula estos bloques hasta su `get_feed_chunksize()`; no exige que
cada lectura del servicio tenga el tamaño de feed completo.

| Unidad a 16 kHz | Bloque habitual de 10 ms | Petición de prueba de 60 ms |
| --- | ---: | ---: |
| Frames por canal | 160 | 960 |
| Valores PCM16 MMR intercalados | 480 | 2.880 |
| Bytes lógicos MMR | 960 | 5.760 |
| Bytes RX físicos, estéreo PCM32 | 1.280 | 7.680 |

No se encontró un error de factor tres: `samples` en `ReadAudioData()` cuenta
frames por canal; en `Read()` cuenta valores PCM16 de todos los canales.
El orden sigue siendo `M0,M1,R`; salida AFE mono. Se conserva el AFE Xiaozhi
MMR con SE/AEC y Alexa; no se sustituye el motor ni se modifica en esta fase.

Las parejas repetidas `Set input enable to false/true` procedían directamente
de `DualMicI2sAudioCodec::Read()`: **cualquier fallo de `StageBlock()` ejecutaba
ambas llamadas**. En la ruta seleccionada, el servicio sólo activa RX cuando
lo necesita y lo desactiva al detenerse o por inactividad de 15 s; no hay un
temporizador de 120 ms que deba reiniciar el periférico. Se revisaron también
las llamadas de otras placas y `PowerSaveTimer`; esta placa no lo instancia.

Se identificaron tres problemas relacionados:

1. `EnableVoiceProcessing(true)` solicitaba warm-up y `AudioInputTask` dormía
   120 ms mientras RX podía estar activo. Con cuatro descriptores, la cola de
   punteros del driver IDF tiene **tres entradas útiles, unos 30 ms**. Esa
   pausa produce pérdidas aunque DMA y los micrófonos funcionen.
2. El códec conservaba hasta ocho EOF en otra FIFO, mientras leía el PCM de
   la cola del driver. El ISR de IDF llama `on_recv` antes de descartar el
   puntero más antiguo por cola llena. Tras pérdidas, ambas colas ya no
   representan el mismo bloque. Las lecturas SDK parciales tampoco garantizan
   esa correspondencia cuando el consumidor queda atrasado.
3. El flag de overflow invalidaba una lectura incluso con todos sus bytes
   recibidos. El tratamiento era reiniciar RX, borrar el estado y perder la
   continuidad otra vez. El log periódico también se ejecutaba desde `Read()`:
   una espera UART podía retrasar al propio consumidor que se diagnosticaba.

Fuentes primarias revisadas en el SDK instalado:
`components/esp_driver_i2s/i2s_common.c` (creación de cola, ISR RX,
`i2s_channel_read` y enable/disable). La reproducción con el código original,
un productor DMA autónomo y 120 ms sin consumidor devuelve:

```text
After 120ms producer-only: success=0 rx_overflows=14 errors=1
exit=1
```

El contador anterior combina pérdidas de la FIFO y del driver; no equivale a
14 bloques físicos distintos. La prueba del método real `AudioInputTask`
anterior también falla al exigir ausencia de pausa (`pause_ms == 0`). Ambas
pruebas negativas y las fuentes originales están en `baseline/`, con logs
`reproduction-before.log` y `warmup-before.log`.

Esto demuestra el defecto de software y un disparador al entrar en escucha.
No demuestra qué retraso inicia **cada** reinicio físico durante una escucha
ya estable. Permanecen por medir la duración de feed AFE, planificación,
bloqueos y cadencia real DMA. Alexa funcionando no verifica el uplink Opus.

## Corrección e instrumentación

- RX copia cada bloque DMA completo a una cola propia y acotada de cuatro
  registros: PCM32, EOF y secuencia inseparables. Ya no lee la cola de punteros
  SDK ni mantiene timestamps paralelos. La cola interna SDK sigue existiendo;
  sus punteros descartados no invalidan las copias ya realizadas. No se ocultan
  las pérdidas reales: `drop` cuenta sobrescrituras de nuestra cola de PCM.
- La callback sólo copia 1.280 B, actualiza contadores y señala un semáforo
  estático. No asigna memoria, imprime ni llama al AFE. Copia y extracción
  están protegidas por una sección crítica corta; medir su coste real.
- Ante un salto de secuencia se descarta el bloque pendiente anterior, evitando
  asociarlo con un EOF nuevo. Timeout descarta staging incompleto y devuelve
  fallo; la siguiente petición puede recuperar RX sin apagarlo.
- Antes de desactivar el canal se cierra la aceptación de callbacks. Después
  de detenerlo se vacían cola, semáforo y staging. Una callback tardía se
  contabiliza e ignora. `AudioInputTask` sigue siendo el propietario de lectura
  y de las transiciones RX en esta placa.
- El warm-up conserva 120 ms de descarte, **consumiendo** doce bloques de
  160 frames en lugar de dormir. El cómputo divide por los canales y funciona
  tanto en mono como en MMR. No se envían esos doce bloques al motor.
- Se mantienen deadline nominal de bloque de 60 ms e intentos/esperas de
  hasta 20 ms. FreeRTOS usa 100 Hz: el resto inferior a 10 ms espera un tick,
  evitando polling con timeout cero. Hay cuantización de hasta un tick sobre
  el deadline nominal, sin garantizar latencia absoluta bajo inanición de CPU.
- Se conserva staging de referencia de 10 ms, historial de 160 ms, volumen,
  cancelación TX y retardo configurado de cero. No se calibra acústica.

`CONFIG_SPUC_AUDIO_DIAGNOSTICS=y` es temporal y exclusivo de esta placa. Un
timer estático usa el daemon existente de FreeRTOS, prioridad 1, stack 2.048 B;
no crea otra tarea de audio. Emite como máximo dos líneas cada cinco segundos
y permite observar fallos incluso cuando ninguna lectura completa tiene éxito.
No se imprimen muestras ni credenciales.

| Campo | Interpretación |
| --- | --- |
| `active`, `enable=a/b` | RX habilitado, activaciones/desactivaciones reales |
| `req`, `dma_bytes` | Valores PCM16 solicitados y bytes de la última callback |
| `blocks`, `drop`, `qmax` | Bloques copiados, perdidos y máximo de ocupación |
| `bad`, `timeout`, `gap` | Geometría inválida, ausencia de bloque y salto de secuencia |
| `reason` | Último fallo: 0 ninguno, 1 desactivado, 2 petición, 3 sin EOF, 4 geometría |
| `max_us consumer/wait/read/dma` | Máximos entre lecturas, espera de bloque, duración de petición e intervalo EOF |
| `rx_ovf`, `errors` | Pérdidas reales de la cola y fallos de transferencia completa |
| `ref_missing`, `wraps` | Referencia ausente; vueltas normales del historial, respectivamente |

Contadores y máximos son acumulativos desde arranque; `reason` no se borra al
recuperarse. `partial_rx` legado queda en cero porque ya no hay lectura SDK.
`rx_inactive_events` adicional está disponible en `GetDiagnostics()`.
Comparar deltas en un intervalo de escucha estable, separándolo de conexión,
pausas y activaciones legítimas. Los uint32 pueden desbordar en sesiones largas.

Durante espera con WakeNet se consume continuamente. En conexión o cuando no
hay consumidores, la cola puede perder bloques; se contabilizan y se retoman
los recientes. En conversación AEC en tiempo real, la aplicación mantiene el
procesamiento también al hablar. En modos sin escucha simultánea conserva sus
transiciones existentes. No se han alterado la máquina de estados ni MQTT.

Archivos de implementación, con `placa/` referido a
`main/boards/custom/spuc-s3-n16r8-dualmic-st7789/`:

| Archivo | Cambio |
| --- | --- |
| `main/audio/audio_service.cc` | Warm-up mediante consumo y descarte |
| `placa/audio_stream.h` | Cola acotada de PCM y metadatos |
| `placa/dual_mic_i2s_audio_codec.{h,cc}` | Captura por callback, recuperación y contadores |
| `placa/lcd_diagnostic.{h,cc}` | Patrón RGB directo y espera de DMA |
| `placa/spuc_s3_board.cc` | Arranque opcional del patrón y log de configuración |
| `placa/config.json`, `main/Kconfig.projbuild` | Variante LCD y diagnósticos limitados a esta placa |
| `scripts/tests/test_spuc_dualmic.py` | Productor DMA autónomo y lectura MMR |
| `scripts/tests/test_audio_capture_warmup.py`, `test_spuc_lcd_diagnostic.py` | Regresiones de servicio y LCD |
| `scripts/tests/fixtures/*.cc` | Tres drivers de prueba con código de producción |
| README de placa y `main/audio/README.md` | Contratos y procedimiento actualizados |

## ST7789: revisión y prueba preparada

Configuración verificada estáticamente: SPI2 dedicado, MOSI 8, CLK 9, DC 12,
RESET 13, BLK 10, `CS=-1`, modo 0, 20 MHz, comandos/parámetros de 8 bits,
RGB565/RGB, inversión activada, offsets cero, sin espejo ni giro, 240 × 240.
No hay GPIO compartidos con RX 18/7/17 ni TX 14/15/16.

`esp_lcd_panel_reset -> init -> invert -> SpiLcdDisplay -> backlight` ya es el
orden normal. El controlador SDK hace reset bajo/alto de 10 ms y `SLPOUT` con
espera de 100 ms; configura MADCTL/COLMOD. **`SpiLcdDisplay` ya llama a
`esp_lcd_panel_disp_on_off(true)`**. No hay evidencia de que falte DISPON.
LVGL conserva resolución, RGB565 y callback de terminación del port existente.
El bus sin CS es admisible si el módulo mantiene seleccionado su controlador;
el software no puede comprobar la conexión interna de CS.

Se añade la variante `spuc-s3-n16r8-dualmic-st7789-lcd-diagnostic` con
`CONFIG_SPUC_LCD_DIAGNOSTIC=y`. Antes de crear LVGL o iniciar audio:

1. Restaura BL, activa DISPON y dibuja barras RGB con contorno blanco de dos
   píxeles y línea central negra, durante tres segundos.
2. Usa una única fila de 480 B DMA/internal, con bytes RGB565 en orden de bus.
3. Después de cada fila, `esp_lcd_panel_io_tx_param(io, -1, nullptr, 0)` espera
   las transferencias color pendientes sin emitir un comando. Sólo entonces
   reutiliza/libera memoria. No registra callbacks que compitan con LVGL.

Esta semántica se comprobó en el header y driver SPI de IDF 6.0.3; también se
documenta en la [API oficial esp_lcd de Espressif](https://docs.espressif.com/projects/esp-idf/en/stable/esp32s3/api-reference/peripherals/lcd/index.html).
La variante normal no dibuja el patrón ni introduce la pausa. Ambas conservan
los mismos pines, frecuencia y secuencia base. El nombre de variante cambia
`BOARD_NAME`; para validar conversación se prefiere la normal. No se presupone
que el patrón arregle la pantalla.

Si el patrón sigue invisible, medir antes de cambiar GPIO:

- Multímetro: VCC del módulo a 5 V según su alimentación validada, GND común,
  alimentación interna si es accesible y RESET alto tras arrancar. No aplicar
  5 V a señales del ESP32. Comprobar continuidad con el equipo apagado.
- Osciloscopio: RESET13 bajo/alto alrededor de 10 ms; BLK10 con PWM de 25 kHz
  y duty según brillo guardado (default 75 %); CLK9 idle bajo y ráfagas a
  20 MHz; MOSI8 y DC12 con niveles de unos 3,3 V.
- Analizador lógico, preferiblemente >=80–100 MS/s: capturar desde reset,
  decodificar SPI modo 0 usando DC para separar comandos/datos. Buscar
  `11` (SLPOUT), `3A 55` (RGB565), `29` (DISPON), `2A/2B` (ventanas), `2C`
  (RAMWR) y píxeles `F8 00`, `07 E0`, `00 1F`, además de bordes blancos.
- Identificar referencia/esquema del módulo y comprobar CS interno activo si
  es accesible. Comparar la secuencia capturada con la instalación SPuCAssistant
  conocida, sin reflashearla ni modificar otro dispositivo.

Patrón visible y UI ausente orienta a LVGL/flush/configuración de UI. Sin patrón,
con bus correcto, quedan alimentación/selección/init específica del módulo.
RGB/BGR e inversión afectan colores; offsets y giro pueden recortar imagen.
No se presentan esos parámetros como causa demostrada de un panel totalmente
vacío. No se hicieron cambios exploratorios de pines.

## Pruebas y compilaciones

Comandos ejecutados desde este worktree, con entorno IDF 6.0.3 y compilador
nativo C++23 disponible mediante wrappers locales de `/tmp/spuc-host-tools/bin`:

```sh
source $IDF_PATH/export.sh
PATH=/tmp/spuc-host-tools/bin:$PATH python3 -m unittest discover -s scripts/tests -v
python scripts/build.py custom/spuc-s3-n16r8-dualmic-st7789 \
  --name spuc-s3-n16r8-dualmic-st7789-lcd-diagnostic --language es-ES \
  --wake-word wn9_alexa --build-options-json '{"aec_mode":"device"}'
python scripts/build.py custom/spuc-s3-n16r8-dualmic-st7789 \
  --name spuc-s3-n16r8-dualmic-st7789 --language es-ES \
  --wake-word wn9_alexa --build-options-json '{"aec_mode":"device"}'
idf.py size
```

| Verificación | Resultado |
| --- | --- |
| Suite host final | 188 tests, 0 fallos/errores, 5 omisiones; 83,572 s |
| Códec real con I²S simulado | 23 escenarios, UBSan, `-Wall -Wextra -Werror` |
| MMR/parciales | Orden M0/M1/R; peticiones 1/79/80/160/320 frames; petición inválida y fallo tras parcial sin éxito espurio |
| Temporización/recuperación | Backlog de 120 ms: 8 bloques perdidos reales, recuperación sin reinicio/error; discontinuidad, EOF ausente, tick parcial, DMA inválido y callback durante disable |
| Continuidad simulada | 1.000 lecturas sin pérdidas ni reinicios |
| TX/regresión | Parciales de 137 B, errores, timeout, volumen, referencia ausente, cancelación y generaciones antiguas |
| Servicio común | Método real; mono/MMR descartan 1.920 frames, sin pausa de 120 ms; primer feed en bloque 13 |
| LCD | Pines/configuración, RGB565, 240 filas, bordes y vida del buffer con DMA diferido |
| Compilación ESP32-S3 | Normal y LCD diagnostic correctas; un único `create_board()` |
| Regresión C3 | `xmini/c3 --name xmini-c3 --language es-ES`, correcta |
| Regresión P4 | `espressif/esp32-p4-function-ev-board --name esp32-p4-function-ev-board --language es-ES`, correcta |

Las compilaciones C3/P4 usaron copias locales en `tmp/validation-c3` y
`tmp/validation-p4`, con el mismo cambio común de warm-up. No seleccionaron
ni alteraron Waveshare. Las cinco omisiones host son por headers cJSON/mbedTLS,
cJSON, librerías OpenSSL y dos pruebas opcionales de assets que requieren
numpy/Pillow/packaging. Un mensaje de assets excediendo una partición de 100 B
es la prueba negativa esperada de límites, no un fallo de compilación.
Las pruebas nuevas sí se ejecutaron. Los mocks no verifican planificación
FreeRTOS de dos núcleos, niveles eléctricos ni rendimiento acústico real.
El registro remoto de componentes no fue accesible durante la compilación;
se usaron el lock y los componentes locales existentes. No se actualizaron
dependencias ni se verificó la existencia de versiones nuevas.

Logs finales: `host-tests-final.log`, `codec-final-tests.log`,
`build-normal-final.log`, `build-lcd-final.log`, `build-c3.log`, `build-p4.log`,
`size-final.log` y `symbols-final.txt`. Los C/C++ de placa y fixtures se
comprueban con `.clang-format`; el cambio común conserva el formato local y
evita reformatear código ajeno al parche.

El objeto estático del códec pasa de **9.944 a 15.296 B** (+5.352 B, incluye
cola y sincronización). DIRAM estática enlazada pasa de 147.021 a **152.465 B**,
44,61 % de 341.760 B; quedan 189.295 B en el mapa. No es heap libre medido.
DMA RX/TX mantiene 5.120/2.560 B; no se amplió capacidad para ocultar el fallo.
No cambia ningún stack de tareas. Máximo frame estático de función de estas
fuentes de placa: 256 B; el límite de compilación 1.536 B permanece activo.
La prueba LCD añade sólo 480 B temporales de heap DMA durante su arranque.
CPU, heap mínimo, stack high-water marks y latencias siguen pendientes.

## Artefactos conservados

`build/` queda con la **variante normal**, MMR/AEC local, Alexa, es-ES,
diagnóstico RX activo y patrón LCD desactivado. Las dos variantes se copiaron
con metadatos y SHA-256 a `normal-artifacts/` y `lcd-diagnostic-artifacts/`.

| Artefacto | Bytes | SHA-256 |
| --- | ---: | --- |
| Normal: aplicación | 2.598.160 | `99f5afe7ca5f794ae46327c0fd59c69f627e52d7bb2c0c54de2ba14468d9c558` |
| Normal: combinado | 9.603.124 | `04f6c925b28792871bca33749e8130ae67419a2290cae3f941f7937dc82faadf` |
| LCD diagnostic: aplicación | 2.599.120 | `fd904c744e924748e40d851dae91e269293f2aae9f82a6d33af0edec6d880bf3` |
| LCD diagnostic: combinado | 9.603.124 | `4e4607233e0ef820c1d9d73fa1f88cde3169e206ed0cbf45a9d41afac4e3769b` |

Ambas aplicaciones caben en la partición `0x3f0000`, con aproximadamente 37 %
libre; el combinado termina en `0x928834` y cabe en flash de 16 MiB. Assets,
bootloader, particiones y offsets se conservan. `sha256.json` de cada variante
incluye ELF/map, sdkconfig y dependencias. Las hashes de los cuatro archivos
protegidos del worktree original coinciden antes/después; su modificación
preexistente de configuración Waveshare se conserva intacta.

## Próxima validación física, pendiente de autorización nueva

Priorizar la variante normal para comprobar captura; la pantalla no bloquea
esta prueba. Volver a verificar identidad del S3 y artefactos antes de una
instalación futura. Preservar NVS del dispositivo ya aprovisionado y emplear
el mapa de segmentos generado, sin borrado global ni escribir NVS. Este informe
no autoriza ni ejecuta esa instalación.

1. Capturar arranque y confirmar flash/PSRAM, dos buses I²S, AFE MMR/3 canales,
   SE, salida mono y `wn9_alexa`. Detener ante excepción o geometría inválida.
2. Observar los contadores en espera con Alexa, conexión, saludo, entrada en
   `listening` y voz. Tras el warm-up, pedir una frase corta y confirmar su
   recepción/transcripción y respuesta en Xiaozhi. El sonido de salida por sí
   solo no satisface esta prueba.
3. Comparar dos informes RX consecutivos durante escucha: `req=480`,
   `dma_bytes=1280`, unos 500 bloques/5 s, sin nuevos `bad/timeout/drop/gap`,
   sin parejas periódicas enable/disable. Registrar máximos y estados exactos;
   pausas legítimas deben anotarse aparte.
4. Si persiste voz defectuosa con captura continua, medir RMS/pico/actividad
   de cada micrófono y referencia con instrumentación adicional acotada,
   confirmar L/R opuestos y comparar PCM antes/después del AFE. Sólo después
   valorar escala, SE/AEC o alineación, sin calibrar a ciegas.
5. Medir CPU por núcleo/tarea, heap interno/DMA/PSRAM y stacks; separar latencia
   de captura, staging 10 ms, AFE, Opus 60 ms y red. Los máximos del códec son
   diagnósticos parciales, no una medida extremo a extremo ni prueba de ERLE.
6. Si se autoriza después la variante LCD, observar el patrón durante los
   tres segundos iniciales y ejecutar las medidas indicadas. No realizar un
   segundo flasheo sólo por cambiar color/orientación sin autorización.

La aceptación de hardware de fase 2B.1 sigue pendiente hasta verificar captura
continua y voz transmitida correctamente. Se conserva el fallo de pantalla
como diagnóstico abierto, con una prueba reproducible preparada.
