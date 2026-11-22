# Ensayo comparativo B / 2I — parada en B

## Operación realizada

Restauración B autorizada: una escritura de aplicación a `0x20000`, verificación independiente correcta y NVS/OTA (`0x9000`, longitud `0x6000`) idénticos antes y después. SHA-256 B: `c35d316f7a6524016355d297ce97c03d7d64e743c0469e756d3078fc4fe2bfe7`.

Preflight físico: USB `1a86:55d3`, serie `<USB_SERIAL>`, MAC `<MAC_ESP32>`, ESP32-S3 revisión 0.2, flash 16 MB y PSRAM embebida 8 MB; puerto libre. Aplicación 2F previamente verificada contra su artefacto. Tabla física coincidente con B, `ota_0` a `0x20000`, tamaño `0x3f0000`. Archivos B, recuperación 2C/A y respaldo original de 16 MiB comprobados por el script de instalación. La vista restringida no mostraba el puerto; la comprobación autorizada en el host sí lo identificó.

Captura con `scripts/spuc_uart_capture.py`, un descriptor 7 y un cierre normal. Se registraron dos arranques, incluido el reset deliberado; conservar los eventos originales sin atribuir una causa eléctrica al arranque asociado a apertura. Se recogieron espera inicial y final de unos 30 segundos, además del tiempo de interacción y espera humana. Cierre a las 15:21:54 UTC del 19 de noviembre de 2026.

## Observaciones humanas

- Interfaz normal visible.
- Voz breve con chasquidos; primera pregunta de hora obtuvo «gracias», segundo intento respondió correctamente. Adiós cerró.
- La explicación de física cuántica **dejó de hablar sin terminar**, aproximadamente a mitad. Confirmado expresamente por el usuario; no fue sólo un corte breve. Adiós cerró después.
- Se detienen las pruebas funcionales por terminación prematura. Música y comparación 2I pendientes.

## Datos conservados

Último reporte, uptime 367 s: RX `drop=4`, `gap=2`, `bad=0`, `timeout=0`; máximo de pausa del consumidor 55.747 µs. MMR `drop=0`, `expired=0`, `gaps=0`, `rejected=21`, `flushed=33`, profundidad máxima 9 y edad máxima 80.931 µs; `fetch_waits=11437`. No equiparar flushed/rejected con drop. Las pérdidas RX no crecieron sostenidamente en las ventanas finales. No se observaron mensajes de excepción/watchdog en la captura.

El log registra `speaking -> listening` a 236.508 ms y, posteriormente, goodbye a 251.208 ms e idle a 251.308 ms. Estas transiciones y la observación humana no demuestran si la terminación se originó en servidor, transporte, reproducción o una interrupción detectada. La primera respuesta incorrecta tampoco demuestra cortes de captura. No hay causa acústica demostrada.

## Evidencias y estado

Evidencias privadas ignoradas por Git: `tmp/phase2i-physical/b/`. Incluyen comandos y logs de instalación, lecturas NVS/OTA, marcador exclusivo de escritura, verificación, UART original/raw, eventos monotónicos, observaciones y `sha256.json`. Sin recompilación ni cambios de firmware, push o merge; Waveshare intacto.

**B permanece instalada. 2I no se ha instalado.** El ensayo comparativo queda incompleto. Se entrega esta parada para decidir el siguiente paso; cualquier instalación 2I requiere la segunda autorización expresa y un preflight nuevo. No se realiza rollback ni otra escritura automáticamente.

## Segunda autorización independiente — ensayo 2I

Una única escritura 2I autorizada posteriormente, SHA-256 `cbfc98c7a294a86e8757fed193fe598f7497eb312125222cf86dd85fea5af5d7`. Preflight nuevo: misma identidad USB/serie/MAC/S3, puerto libre, B instalada comprobada mediante verify, tabla real coincidente y recuperación B/2C disponible. Escritura sólo de aplicación, verify independiente correcto y NVS/OTA idénticos antes/después. Sin recompilación ni cambios de código/configuración.

Captura `tmp/phase2i-physical/i/capture/`: una apertura, descriptor único, un reset deliberado, dos arranques observados, un cierre. La ventana se armó tras la confirmación humana «listo», con espera inicial de 30 s. Marca de supresión registrada a uptime 1.358 ms: `SpucLCD: LVGL SPI refresh suppressed; startup transfers drained; render retained`. No es una medición eléctrica del bus. Espera final de 30 s; monitor cerrado normalmente. No se abrió otro descriptor durante la ventana.

Observaciones humanas:

- Consulta breve correcta en general; un chasquido en la despedida.
- Petición exacta «Explícame la física cuántica»: explicación completa, tres cortes pequeños y cierre correcto.
- Anuncio previo a música pop sin cortes. Música con algunos cortes y un silencio estimado de dos segundos, tras el cual continuó. Interrupción mediante Adiós, despedida y cierre correctos.

No se reprodujo la terminación prematura de B, pero persisten cortes incluso con refresco suprimido. La comparación es exploratoria: respuestas, duración y carga distintas; B no llegó a música. No demuestra causalidad ni elimina el LCD como posible contribuyente parcial.

| Métrica conservada | B normal | 2I |
| --- | ---: | ---: |
| Uptime del último reporte | 367 s | 566 s |
| RX drop / gap | 4 / 2 | 4 / 3 |
| MMR drop / expired / gaps | 0 / 0 / 0 | 0 / 0 / 0 |
| MMR rejected / flushed | 21 / 33 | 27 / 42 |
| Edad máxima MMR | 80.931 µs | 91.782 µs |
| Mayor pausa consumidor RX | 55.747 µs | 53.892 µs |
| Decode: máximo de pared publicado | 94.186 µs | 15.361 µs |
| Write: máximo publicado | 12.376 µs | 11.860 µs |
| WriteInterval: máximo publicado | 105.916 µs | 2.949.471 µs |
| Máximo contador de sobrescrituras de eventos | 438 | 310 |

Los máximos proceden de las ventanas publicadas de cada captura, no de ensayos de carga equivalentes. Los tiempos de decode son de pared, no CPU efectiva. Las sobrescrituras limitan la reconstrucción por evento/generación; no se atribuyen los cortes a una sola causa.

El intervalo WriteInterval de 2.949.471 µs aparece en la ventana con final `416216... µs`, durante la etapa musical y antes del paso speaking→listening a 418.848 ms. Es compatible temporalmente con el silencio percibido, pero no prueba underrun: también puede incluir ausencia legítima de PCM o pausas entre segmentos. La ventana publicada a 416 s conserva recepción de paquetes y actividad decode/output; sus agregados no demuestran que hubiese paquetes listos exactamente durante todo el hueco. El circular muestrea y pierde eventos: no permite reconstruir la disponibilidad completa de Opus inmediatamente antes de cada silencio.

En 2I, el cierre musical registra speaking→listening a 424.258 ms, goodbye MQTT a 424.368 ms e idle a 424.378 ms. En B, la explicación incompleta había vuelto a listening a 236.508 ms antes del goodbye posterior. Ninguna transición demuestra por sí sola un fallo del servidor. No se observan excepciones/watchdog ni pérdidas sostenidas RX/MMR en los logs; los avisos AFE vacío conocidos siguen presentes. Descriptores DMA cero no se consideran prueba suficiente de underrun.

Evidencia comparativa: `tmp/phase2i-physical/comparison.json`; observaciones y hashes bajo cada subdirectorio `b/` e `i/`. **Estado final: 2I instalada; UART cerrado.** No se realiza rollback ni otra escritura. Siguiente decisión: analizar el hueco musical con los límites indicados antes de proponer otro experimento; cualquier nueva instalación requiere autorización independiente.
