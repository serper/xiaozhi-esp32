# Fase 2E — Preflight de prueba física A

## Estado y alcance

**Preflight correcto. Instalación NO autorizada todavía y NO ejecutada.**
Continúa instalado 2C. No se modifican fuentes, recompila, hace push/merge ni
altera Waveshare. Sólo se preparan A y el procedimiento de captura/comparación.

Fecha de finalización del preflight: **2026-11-18 19:11:51 UTC / 20:11:51 Madrid**.
Evidencias privadas: `tmp/phase2e-evidence/physical-a/`, ignorado por Git.

## Resultados comprobados

| Comprobación | Resultado |
| --- | --- |
| Puerto | `/dev/ttyACM0` existente y libre antes de las operaciones |
| USB | 1a86:55d3, serie **<USB_SERIAL>**, coincidente con las fases anteriores |
| Dispositivo | **ESP32-S3 QFN56 v0.2**, MAC **<MAC_ESP32>** |
| Memoria identificada | Flash **16 MB**, PSRAM integrada **8 MB AP_3v3** |
| Tabla real | Leída en 0x8000; idéntica a la compilada de A |
| Aplicación prevista | **ota_0**, subtipo 0x10, **0x20000**, tamaño **0x3f0000** |
| Tamaño A | **2.601.408 bytes**, cabe con **1.527.360 bytes libres** |
| Imagen A | ESP32-S3, DIO/80 MHz/16 MB; checksum y hash internos válidos, revisión v0.2 compatible |
| Manifiesto e índice A | Hash del índice y todos los archivos contrastados, incluido ELF |
| SKU anunciado por A | **spuc-s3-n16r8-dualmic-st7789**, el mismo de 2C |
| FetchGate | Activado; ingreso MMR asíncrono conservado |
| Trazas 2D | **SPUC_TX_TRACE desactivado y sin símbolos stream_trace en el ELF** |
| Otros diagnósticos | LATENCY_DIAGNOSTICS, LCD_DIAGNOSTIC y ROW_DIAGNOSTIC desactivados |
| Aplicación instalada | **2C verificado mediante verify-flash en 0x20000** |
| Respaldo y recuperación | Original de 16 MiB y archivo 2C disponibles, hashes correctos |
| Evidencias de recuperación 2C | Archivos y reporte contrastados con su manifiesto, incluidas observaciones humanas |

Artefacto exclusivo de esta propuesta:

```text
Variante: spuc-s3-n16r8-dualmic-st7789-2e-a-fetchgate
Archivo: tmp/phase2e-evidence/a-artifacts/build/xiaozhi.bin
SHA-256: ad09877ff6e7a76213f247eaa0958579dd92cb2dd64228baaaee0a521adb992d
```

El SKU se contrasta en CMakeCache y compile_commands, vinculados mediante el
índice de hashes al ELF y la imagen. El ELF de A tiene SHA-256
`7e14fa648d4430d6d30d45d0a3f0b287aee95630194e693f9c9ee2d1aa9c4705`, coincidente
con el appdesc de la imagen. No se selecciona un archivo del build genérico ni
uno de los preliminares con otro SKU.

Recuperación 2C:
`tmp/phase2d-evidence/installed-2c/build/xiaozhi.bin`, SHA-256
`7ac9aed35d9f2577abf128647085bc454b198289337ba516d6fd9f7bc25c4925`.
Original: `tmp/phase2b1-evidence/flash-before.bin`, 16.777.216 bytes, SHA-256
`e216cb7e104eca31e9ada8f59999512638e09f2de7522431825c4f44d77b2a59`.

## Operaciones de dispositivo realizadas, sin escribir flash

Se guardan comandos reales y fechas en `commands.txt`: consulta udev y puerto,
flash-id, lectura de tabla, lectura de **0x9000–0xefff** y verify-flash contra 2C.
La lectura NVS/OTA queda como instantánea de preflight; los datos OTA coinciden
con la referencia de restauración. No se publican esos bytes.

Las primeras lecturas dejan temporalmente el S3 en bootloader. El último
verify-flash se ejecutó con `--after hard-reset` y terminó correctamente, seguido
del reinicio normal. **No se capturó un nuevo boot UART ni se instaló A.** La
verificación acredita 2C instalado; el reinicio fue emitido para reanudarlo.
Ningún comando write-flash, erase-flash o combinado ha sido ejecutado.

## Instalación propuesta, condicionada a autorización explícita

Este documento no autoriza una escritura. Antes de la futura operación se
revalidarán puerto, USB/MAC, hash y tabla. Se releerán NVS/OTA inmediatamente
antes: la instantánea de ahora no sustituye esa comprobación fresca.

Una vez autorizado este hash concreto: una sola escritura de aplicación en
0x20000, con marcador exclusivo de intento y sin reintento automático. Después,
verify-flash independiente y comparación NVS/OTA antes/después; no escribir
bootloader, assets, tabla ni OTA. Ante discrepancia o fallo, detenerse y conservar
evidencia. No instalar B ni restaurar 2C automáticamente.

## Captura y ensayo preparados, todavía no ejecutados

`capture_boot.py` y `analyze.py` están preparados en el directorio privado.
El primero abre UART exclusivo a 115200 antes del reset, conserva raw, texto y
UTC por bloque recibido, y permite parada mediante STOP_CAPTURE. Detecta errores
fatales/watchdog y recoge dos segundos de diagnóstico antes de cerrar. No imprime
ni envía órdenes al firmware. Su reset normal se ejecutará sólo al realizar la
validación posterior a la instalación autorizada.

Procedimiento posterior:

1. Guardar desde boot y comprobar ELF A, memoria, SKU normal, LCD directo,
   AFE MMR/AEC/SE/VAD/Alexa e ingreso asíncrono. A no debe publicar StreamTrace.
2. Espera inicial de unos 30 s, conversación breve/hora y observación humana.
3. Explicación larga de física cuántica; anotar frase y momento de cualquier corte.
4. Música 20–30 s e interrupción por voz, sólo si la etapa anterior es estable.
5. Interrumpir una respuesta y pedir otra frase; preguntar expresamente si vuelve
   audio antiguo. Adiós: confirmar cierre y si se pronuncia END.
6. Espera final, cierre de monitor y análisis de ventanas, con duración real por
   etapa y observaciones recibidas mientras la captura sigue activa.

**Si aparecen cortes extremos, watchdog o fallo de sesión, detener el ensayo**;
no avanzar a otra etapa ni restaurar/flashear automáticamente. Se conservarán
los logs y A quedará instalado hasta instrucciones nuevas. Un corte aislado se
localiza sin declararlo automáticamente underrun.

Métricas disponibles en A: avisos AFE y fetch_waits, RX drop/gap/error/timeout,
activaciones/reinicios y máximos de consumo/DMA; MMR accepted/drop/expired/gaps,
rejected/flushed, edad y profundidad máxima; SRAM libre/mínima cuando se publique.
No hay trazas TX por diseño, ni contadores exactos de feeds/fetches exitosos,
CPU por tarea o stack HWM. No se interpretará accepted como número de feeds.
No se añadirá instrumentación para suplirlo durante esta prueba aislada.

## Referencias de comparación 2C

| Referencia | Duración y carga | RX drop/gap | MMR drop/expired/gaps | Edad máx. | Avisos AFE / fetch_waits |
| --- | --- | --- | --- | --- | --- |
| Validación original 2C | 415,983 s, voz/música/interrupción | 2/2 | 0/0/0 | 83.019 µs | 14.848 / 14.706 |
| Captura de restauración | 291,059 s, sólo idle | 0/0 | 0/0/0 | 64.860 µs | 8.686 / 8.411 |

La recuperación funcional tras restaurar 2C fue confirmada por el usuario fuera
de esa captura: voz sin microcortes percibidos en la prueba, un corte pequeño al
inicio de música, interrupción y cierre sin END correctos. No se atribuyen las
métricas idle a esa actividad ni se asigna un timestamp al corte musical.

Comparar tasas por tiempo y por estado, anotando que el contenido y la carga no
serán idénticos. Separar descartes de transición y warm-up de pérdidas reales;
no exigir cero avisos vendor ni declarar mejor RX por una muestra corta. La
calidad audible y el cierre se evalúan aparte de los contadores de ingreso.
