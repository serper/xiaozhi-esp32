# Restauración controlada de 2C — 2026-11-18

## Estado

**Restauración completada y verificada; recuperación funcional confirmada por el usuario, con un corte pequeño al inicio de la música.**
El ESP32-S3 conserva ahora la aplicación 2C autorizada. No se modificaron fuentes,
recompiló, instaló otra variante, hizo push/merge ni alteró Waveshare.

El usuario confirma pantalla y funcionamiento como antes, voz mucho mejor sin
microcortes percibidos en la conversación, música recuperada salvo un corte pequeño
al principio, interrupción y despedida correctas sin pronunciar END. Estas
observaciones se recibieron después de cerrar el monitor. La captura sólo
registra espera en idle y sus métricas no se atribuyen a las pruebas funcionales.

## Comprobaciones e instalación única

Worktree `.worktrees/spuc-s3`, rama `dev/esp32s3-n16r8-dual-inmp441-aec`.
Las fuentes locales, incluidos los cambios previos 2D, permanecen intactas;
la restauración afecta exclusivamente a la aplicación instalada.

Puerto `/dev/ttyACM0` libre antes de operar. Identidad coincidente:
USB **1a86:55d3**, serie **<USB_SERIAL>**; **ESP32-S3 QFN56 v0.2**, MAC
**<MAC_ESP32>**, flash **16 MB**, PSRAM integrada **8 MB AP_3v3**.

Se comprobó la aplicación archivada:

```text
Archivo: tmp/phase2d-evidence/installed-2c/build/xiaozhi.bin
Tamaño: 2.601.008 bytes
SHA-256: 7ac9aed35d9f2577abf128647085bc454b198289337ba516d6fd9f7bc25c4925
```

Se contrastaron el índice `installed-2c/sha256.json`, todos sus archivos y el
manifiesto de implementación 2C. La tabla real leída en 0x8000 coincide con la
archivada; **ota_0, subtipo 0x10, offset 0x20000, tamaño 0x3f0000**.
Se comprobó además mediante verify-flash que la aplicación previamente instalada
coincidía con el binario 2D de SHA-256
`8bd6b73f8326dc972c0374cd7e6debb8c100b919d5969490abdb0bbef3bd7d5c`.

Respaldo original de 16.777.216 bytes disponible, hash correcto:
`e216cb7e104eca31e9ada8f59999512638e09f2de7522431825c4f44d77b2a59`.
Los archivos de evidencias físicas 2D se contrastaron con su manifiesto y se
conservan completos, junto al firmware y las evidencias anteriores.

Se ejecutó **una sola escritura**, sin reintento, seguida de verificación
independiente. Los scripts usan las rutas absolutas equivalentes:

```sh
python -m esptool --chip esp32s3 --port /dev/ttyACM0 --after no-reset \
  --baud 921600 write-flash --flash-mode dio --flash-size 16MB \
  --flash-freq 80m 0x20000 \
  tmp/phase2d-evidence/installed-2c/build/xiaozhi.bin
python -m esptool --chip esp32s3 --port /dev/ttyACM0 --after no-reset \
  verify-flash 0x20000 tmp/phase2d-evidence/installed-2c/build/xiaozhi.bin
```

Digest de escritura correcto y verify-flash correcto. El marcador exclusivo
WRITE_ATTEMPTED impide repetir el script automáticamente. Los **24.576 bytes
NVS/OTA de 0x9000–0xefff**, leídos antes y después antes de arrancar 2C, son
idénticos. OTA también coincidía con la referencia previa. Sólo se escribió la
aplicación: no combinado, erase-flash, tabla, bootloader, assets ni datos OTA.
El arranque conserva la Wi-Fi guardada sin nuevo aprovisionamiento.

## Arranque y espera medidos

Captura exclusiva UART 115200 abierta antes del reset normal: **291,059 s**,
**18:27:33–18:32:24 UTC**, equivalentes a **19:27:33–19:32:24 Europe/Madrid**.
Monitor cerrado al terminar; no se enviaron órdenes al firmware durante la captura.

- ELF de arranque **06e0566df…**, correspondiente al archivo 2C archivado.
- PSRAM inicializada: **8.388.608 bytes**.
- LCD: SPI2 **modo 3 / 1 MHz**, CS=NC, GPIO originales, sin ejecución de patrones.
  El usuario confirma posteriormente que todo está como antes.
- AFE: formato **MMR**, dos micrófonos y referencia, **AEC/SE/VAD**, 16 kHz;
  modelo **wn9_alexa** inicializado. Feed 1024×3, fetch 512×1.
- Ingreso asíncrono anunciado: cola **12×10 ms, 11.880 B**, límite de edad 120 ms,
  `afe_ingress` stack 4096, prioridad 3/core 0; accepted avanza.
- Un boot ROM; **sin excepciones, watchdog ni reinicios inesperados**.
- Último estado observado **idle**, sin consultas ni música durante esta captura.

Última ventana de contadores, alrededor de 282,2 s desde boot:

| Medida | Resultado |
| --- | ---: |
| RX bloques DMA | 26.801 |
| RX drop / gap / bad / timeout / errors | **0 / 0 / 0 / 0 / 0** |
| RX enable / disable | **1 / 0** |
| Pausa máxima consumidor RX | 11.031 µs |
| MMR accepted | 26.800 |
| MMR drop / expired / gaps | **0 / 0 / 0** |
| MMR rejected / flushed | 0 / 0 |
| MMR profundidad final / máxima | 3 / 6, capacidad 12 |
| MMR edad máxima | 64.860 µs |
| fetch_waits acumulado | 8.411 |

Se contaron **8.686 avisos Ringbuffer of AFE is empty** en el log completo. Su
reaparición es la limitación conocida de 2C, no un fallo nuevo de la restauración.
Los avisos y fetch_waits tienen cortes temporales distintos: el último agregado
precede al cierre de captura. No se exige igualdad entre ambos.
SRAM libre en la última muestra: **144.887 B**, mínimo histórico **36.360 B**.
Estas medidas sólo demuestran estabilidad en espera; no equivalen a conversación
ni excluyen los descartes aislados y microcortes conocidos de 2C bajo carga.

## Validación funcional: observación humana

| Prueba solicitada | Resultado comunicado |
| --- | --- |
| Pantalla y arranque directo | Confirmados en la respuesta global «Sí, todo como antes» |
| Alexa y conversación breve | Funcionamiento correcto según el usuario |
| Calidad de voz respecto a 2D | Mucho mejor; ningún microcorte percibido en esta conversación |
| Música | Funcionamiento recuperado; un corte pequeño al principio |
| Interrupción por voz | Confirmada |
| Adiós y cierre de escucha | Confirmados; sin pronunciar END |

Observaciones originales:

> Sí, todo como antes, la calidad del audio es mucho mejor, no he notado ningún microcorte y al decirle adios ha finalizado correctamente.

> Sí, ha funcionado correctamente, sólo un corte pequeño al principio de la música. He podido interrumpir y finalizar sin escucha END.

La restauración cumple su objetivo de recuperar el funcionamiento previo a 2D,
con la reserva del corte inicial de música y las limitaciones conocidas de 2C.
No se declara reproducción universalmente libre de cortes ni se consideran
corregidos el sondeo AFE o los descartes RX aislados históricos.

No hay captura serie sincronizada de estas pruebas ni un instante exacto para
el corte musical. No se pueden construir su cronología TX ni atribuirle un
underrun con los contadores de la espera anterior. No se ha reabierto el puerto,
reiniciado ni escrito flash para actualizar esta confirmación.

La recuperación al volver al binario exacto 2C respalda una regresión asociada
al conjunto de cambios 2D bajo las condiciones probadas. No aísla FetchGate de
la instrumentación ni demuestra la causa del END observado en la sesión 2D;
servidor, contenido y carga no se controlaron como en un ensayo idéntico.

## Evidencias e integridad

Directorio privado, ignorado por Git:
`tmp/phase2c-rollback-evidence/physical/`. Incluye identidad/USB, lectura real de
particiones, comandos con fecha, manifiestos/hashes contrastados, escritura y
verify, persistencia antes/después, raw UART, texto, timestamps y análisis.
Los scripts operativos privados no alteran el código del firmware.

Se verifican al finalizar las fuentes respecto a la instantánea inicial y los
cuatro hashes protegidos de Waveshare. No se han repetido compilaciones ni tests,
porque no se modifica código y está autorizado exclusivamente el binario archivado.
