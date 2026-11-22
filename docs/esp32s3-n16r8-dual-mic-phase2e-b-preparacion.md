# Fase 2E — Preparación final del ensayo B

## Estado

**Preparado y validado offline; instalación B NO autorizada ni ejecutada.**
Se leyó íntegramente el postanálisis de A. No se abrió el puerto, consultó el
S3, flasheó, recompiló firmware ni modificó prioridades, afinidades o buffers.
Sólo se añade una herramienta host, sus pruebas y esta documentación. A sigue
instalada según el último estado conocido; no se hizo una comprobación física
nueva. Sin push/merge ni cambios en Waveshare.

## Monitor preparado

Herramienta: `scripts/spuc_uart_capture.py`. Pruebas:
`scripts/tests/test_spuc_uart_capture.py`. No se reutiliza el supervisor que
lanzaba capture_follow: esta herramienta no lo importa ni lo ejecuta.

- Un propietario con flock host por ruta serie canónica, adquirido **antes** de
  construir/abrir UART, y pySerial exclusive=True. Son locks cooperativos; no
  impiden una herramienta externa que ignore esos mecanismos.
- Una sola construcción y apertura del objeto serie, sin bucle de reconexión.
  Mismo descriptor hasta el cierre final. Lectura continua con timeout 0,2 s,
  incluso mientras el cliente espera al usuario.
- Raw, texto UTF-8 incremental y eventos UTC/monotónicos. Cada bloque recibido
  registra segmento, offset, longitud y etapa. Rotar cambia archivos, no UART.
- Control mediante archivos JSON **publicados por rename atómico** en OUT/control.
  Acciones: stage, rotate, arm, stop y, opcionalmente, planned_reset.
- Eventos de intento/resultado de apertura y cierre, descriptor, valores DTR/RTS
  cacheados, ioctls DTR/RTS solicitados/completados, arranques observados y límites
  de ventana. No se confunden esas peticiones del host con voltajes medidos.
- Sin permisos de apertura por defecto. El CLI exige --authorize-port-open.
  El reset deliberado requiere además --allow-planned-reset; no se ejecuta sólo
  por pasar esa opción, sino al recibir planned_reset antes de arm y una vez.
  Usa el mismo objeto serie; no abre esptool CLI ni un segundo descriptor.
- Un boot durante la ventana armada o un log fatal/watchdog termina la captura;
  desconexión/error de lectura termina sin reabrir. El límite temporal termina
  el ensayo, no inicia un lector sustituto. STOP por observación humana también
  cierra una vez y conserva evidencias. No contiene instalación ni rollback.

Abrir/cerrar sigue pudiendo perturbar las líneas por el driver/puente. False
cacheado, flock y ausencia de una llamada reset no garantizan neutralidad
eléctrica. Tampoco se conserva evidencia de lo que ocurra después del cierre.
El objetivo probado es **evitar nuevas aperturas durante la ventana**, no certificar
el comportamiento de EN/DTR/RTS. No se ensayó ese comportamiento en el S3.

### Resultados offline reales

Cinco pruebas correctas, sin instanciar pySerial físico ni abrir TTY:

1. Espera humana simulada, cambios de etapa y rotación conservan una apertura,
   un descriptor, un cierre y los bytes capturados concatenados.
2. Error de lectura cierra una vez, propaga el error y no reconecta.
3. Un segundo boot después de arm detiene la ventana.
4. El CLI sin autorización rechaza la ejecución antes de crear la captura/abrir.
5. Reset autorizado simulado reutiliza el descriptor antes de arm.

Comando ejecutado: `python3 -B -m unittest discover -s scripts/tests -p
 test_spuc_uart_capture.py -v`; `monitor-tests-final.log`: **5 pruebas, OK**.
El primer intento detectó una expectativa errónea de concatenación del fixture
para el boot inesperado; se corrigió el fixture y se conserva el log inicial.
No se presenta como prueba de hardware ni se repite la suite firmware/compilación.

## Integridad offline de B y recuperaciones

Se contrastaron el índice SHA contra el manifiesto 2E y **todos** los archivos de
B en ese índice, incluido ELF, mapa, sdkconfig, CMakeCache y compile_commands.

```text
B: tmp/phase2e-evidence/b-artifacts/build/xiaozhi.bin
Bytes: 2.606.640
SHA-256: c35d316f7a6524016355d297ce97c03d7d64e743c0469e756d3078fc4fe2bfe7
SKU: spuc-s3-n16r8-dualmic-st7789 (igual a 2C)
FetchGate: desactivado
SPUC_TX_TRACE: activado
```

No se seleccionan los preliminares con otro SKU. El offset **compilado** previsto
sigue siendo ota_0/0x20000; no se ha consultado ahora la tabla real del dispositivo.

Recuperaciones identificadas y hashes comprobados:

| Binario | Archivo | SHA-256 |
| --- | --- | --- |
| 2C | tmp/phase2d-evidence/installed-2c/build/xiaozhi.bin | 7ac9aed35d9f2577abf128647085bc454b198289337ba516d6fd9f7bc25c4925 |
| A, último instalado | tmp/phase2e-evidence/a-artifacts/build/xiaozhi.bin | ad09877ff6e7a76213f247eaa0958579dd92cb2dd64228baaaee0a521adb992d |

## Autorización e integración con la instalación futura

**Antes de cualquier escritura se requiere autorización expresa para una única
instalación de este hash B.** Esta preparación no la solicita por adelantado ni
la presupone. También debe quedar acordada la apertura UART y el reset normal
para capturar arranque. No ejecutar ahora los comandos de operación siguientes.

Una vez autorizado: preflight físico fresco (identidad USB/MAC/S3, puerto libre,
particiones reales, hash, respaldos y NVS/OTA), una escritura exclusivamente de
aplicación, verify independiente y persistencia antes/después. No combinar imagen,
borrar globalmente, reintentar o restaurar automáticamente.

El CLI esptool actual no comparte automáticamente su descriptor con este monitor.
La entrega entre herramientas termina **antes de la ventana evaluable**: último
verify deja al S3 en bootloader; el propietario abre una vez, registra cualquier
efecto de apertura y recibe un único planned_reset autorizado usando ese handle.
No debe haber otro monitor abierto. Conservar el descriptor durante todo el
arranque y las pruebas; arm se publica al tener el arranque de referencia y
estar listo para la espera medida. Un boot anterior a arm también queda registrado:
no se oculta como si sólo hubiera ocurrido el reset planeado.

Ejemplo de comando futuro, no ejecutado:

```sh
python scripts/spuc_uart_capture.py --port /dev/ttyACM0 \
  --output tmp/phase2e-evidence/physical-b/SESSION \
  --max-seconds 1200 --authorize-port-open --allow-planned-reset
```

Publicar solicitudes desde otro cliente no abre UART. Escribir primero un archivo
con sufijo .tmp y renombrarlo a un nombre único .json en SESSION/control:

```json
{"action":"planned_reset"}
{"action":"arm"}
{"action":"stage","name":"idle-inicial"}
{"action":"rotate"}
{"action":"stop","reason":"fin-pruebas"}
```

Cada objeto va en su propio archivo, ordenado por nombre, no juntos en un único
JSON. El lector consume controles entre lecturas y los renombra .done o .rejected.
Los fallos de sesión/audio y pérdidas sostenidas requieren evaluación humana/del
cliente de métricas: **no se promete un detector acústico automático**.

## Protocolo experimental por etapas

Mantener volumen y condiciones externas comparables; anotar diferencias de texto,
red y tiempos. Configuración SKU, buffers y acústica no se ajusta durante el ensayo.

| Etapa | Ventana orientativa | Condición para continuar |
| --- | --- | --- |
| Arranque | Hasta inicializar/red estable | ELF/SKU B correcto, memoria y AFE MMR; sin excepciones |
| Espera inicial | 30–60 s | Referencia de counters y estado, lector continuo |
| Voz breve | Alexa, hora y Adiós | Pedir calidad/cierre antes de seguir; no extremos ni fallo de sesión |
| Respuesta larga | 45–90 s aproximados | Texto acordado y marca de cortes; Adiós/cierre |
| Música | 20–30 s | Sólo tras voz estable; registrar cortes |
| Interrupción | Petición nueva identificable | Preguntar si reaparece audio anterior y si cierra sin END |
| Espera final | 30–60 s | Guardar últimas ventanas antes del stop |

Los tiempos de espera de respuestas humanas no cierran ni reabren UART. Si alcanza
el límite de 1200 s, se declara el ensayo terminado/incompleto y no se prolonga
con capture_follow. Rotar archivos antes es posible sin cambiar descriptor.

Parada: ante cortes extremos, watchdog, fallo de sesión o pérdidas sostenidas,
cesar pruebas funcionales y enviar stop con razón; no pedir una etapa siguiente.
El detector de fatal/boot o desconexión también termina sin nueva apertura.
Como criterio operativo conservador, crecimiento de drop/expired/gaps durante dos
ventanas consecutivas sin recuperación obliga a parar; un episodio aislado se
registra como pérdida real y se evalúa antes de continuar. No se borra un fallo
por coincidir con una generación. Ninguna parada provoca rollback automático.

## Métricas y límites de interpretación

- RX: DMA, drop/gap/error/timeout, activaciones y máximos de consumo/cadencia.
- MMR: accepted, drop, expired, gaps, rejected, flushed, edad y profundidad;
  separar reset/flush de saturación. Los 18 drop de A permanecen pérdidas reales.
- AFE: avisos vacíos/fetch_waits; B recupera sondeo 2C y puede recuperar su flood.
  Comparar tasas por duración/estado; no confundir fallos fetch con pérdidas PCM.
- TX: Receive, Decode, PCM enqueue/pop, Output, Write/WriteInterval, FirstPcm,
  DMA cero idle/busy/no-cero, estados/generaciones y sobrescrituras del circular.
  Ordenar por timestamp del evento, no por impresión tardía de UART.
- Decode es pared, no CPU pura. Receive precede al rechazo de cola llena e incluye
  sonidos locales. DMA cero no prueba underrun; Output no mide el sonido analógico.
  FirstPcm no equivale a primer sonido. Registrar silencio legítimo y transición.
- B sigue sin tiempos internos completos de feed/reset/control, perfil CPU/HWM ni
  evento detallado por cada drop MMR. No se le atribuye la estrategia de perfil
  FreeRTOS propuesta en el postanálisis. Las sobrescrituras limitan cronologías.

Referencias conservadas: 2C original 415,983 s (RX 2/2, MMR 0/0/0, 14.848 avisos),
2D 461,235 s (extremos, MMR sin drop), A 600,206 s (chasquidos, RX 4/4, MMR drop=18,
0 avisos/fetch_waits). La captura adicional de A contiene otro boot y queda
separada. No comparar contadores absolutos como si carga y duración fueran iguales.

## Evidencias y cierre

`tmp/phase2e-evidence/b-preparation/`: preflight offline, logs de pruebas y
manifiesto de esta preparación. Se mantienen sin alterar las evidencias previas.
Los dos archivos nuevos de scripts son **herramientas host**, no firmware funcional.
No se ha probado la neutralidad eléctrica ni la integración física con el bridge.
A permanece instalada; B sólo preparada, a la espera de autorización independiente.
