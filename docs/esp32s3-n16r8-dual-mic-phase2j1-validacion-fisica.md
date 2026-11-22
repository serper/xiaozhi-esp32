# Fase 2J.1 — validación física

## Resultado

**2J.1 está instalada** en el ESP32-S3 de pruebas (una sola escritura de aplicación autorizada, verificada). BOOT durante 5 s abre el portal Wi-Fi desde Idle, Listening, Speaking y con música; una pulsación corta no hace nada; el portal desatendido se cierra solo a los 600 s y vuelve a la red guardada. Sin watchdog, excepción, `LoadProhibited`, `Protocol not initialized` ni cancelaciones en la parte capturada. No hubo rollback, push ni merge; Waveshare, G-O y 2I, intactos.

Incidencia benigna: la primera captura UART terminó a las 22:03:41 UTC por su regla de seguridad (arranque dentro de la ventana) porque el usuario pulsó el botón de reset con el portal abierto «para ver si volvía al modo normal». La prueba con música se repitió después en una segunda ventana UART (abajo), con log completo.

## Instalación

| Dato | Valor |
| --- | --- |
| Firmware instalado | 2J.1, `tmp/phase2j1-evidence/artifacts/build/xiaozhi.bin`, SHA-256 `fa2d63f9df38361913ea3a052a52b8f1b106b025da00feb386a7e3b948dbe3ac` (2.613.008 B) |
| Dispositivo | USB `1a86:55d3`, serie `<USB_SERIAL>`, ESP32-S3 rev v0.2, 16 MB, PSRAM 8 MB, MAC `<MAC_ESP32>` |
| Preflight | 2I verificada como instalada antes de escribir; tabla física = compilada, `ota_0` en `0x20000` / `0x3f0000`; artefacto y su índice (14 archivos) verificados; recuperación B (`c35d316f…`), 2C (`7ac9aed3…`), 2I y respaldo original de 16 MiB comprobados por hash |
| Escritura | un solo `write-flash` en `0x20000`, sin reintentos; `verify-flash` correcto |
| NVS/OTA (`0x9000`, `0x6000`) | idénticos antes y después de la escritura (`bbdcbe37…ef125`); bootloader y tabla (`0x0`, `0x9000`) también idénticos |
| No tocado | bootloader, tabla, assets, NVS y otadata |
| Reset | uno deliberado (HardReset del script de captura) para el arranque de referencia |

## Arranque de referencia

SKU `spuc-s3-n16r8-dualmic-st7789`; `SpucBootBtn: BOOT (GPIO0) hold 5000 ms … confirmation-driven entry`; LCD normal (sin la marca de supresión de 2I); conectó a `<SSID_HOME_ALT>` (canal 1, `<IP_ESP32>`); `Current is the latest version`; MQTT conectado; activación terminada y estado Idle en 11,2 s.

## Pruebas (UART en UTC; uptime del dispositivo)

| # | Prueba | Evidencia | Resultado |
| --- | --- | --- | --- |
| 1 | BOOT 5 s desde Idle | 21:42:27 (201,24 s) `device state 3`; protocolo destruido a 0,01 s; `idle → wifi_configuring` a 0,38 s; hotspot **`Xiaozhi-XXXX`**, **`http://192.168.4.1`**; aviso con voz | Correcto |
| 1b | Aprovisionamiento manual | el móvil se unió a las 21:43:05; el usuario borró el primer elemento de la lista y guardó `<SSID_HOME>` (WPA3-SAE, canal 6); portal cerrado a 278,6 s; conexión a `<SSID_HOME>`, IP `<IP_ESP32>`; activación y Idle a los 9 s; wake word y respuesta por voz | Correcto |
| 2 | Pulsación corta | sin líneas `SpucBootBtn` ni cambios de estado | Sin efecto |
| 3 | BOOT 5 s desde Listening | 21:49:08 (602,54 s) `device state 5`; cierre del canal con aviso al servidor; `listening → idle`; `MqttProtocol deinit`; `idle → wifi_configuring` a 0,32 s; hotspot y aviso con voz | Correcto |
| 3b | Timeout del portal | `Wi-Fi configuration timed out` a 1205,578 s (600,000 s tras abrirse); cierre del hotspot; reconexión a `<SSID_HOME>`; activación; Idle en 8,8 s; pregunta por voz respondida | Correcto |
| 4 | BOOT 5 s desde Speaking | 22:01:01 (1314,63 s) `device state 6`; canal cerrado; `speaking → idle` en 70 ms; protocolo destruido; `wifi_configuring` a 0,26 s; hotspot y aviso con voz | Correcto |
| — | Reset manual del usuario | 22:03:41, `rst:0x1 (POWERON)` (pulsación de EN); no hay mensaje de pánico ni de watchdog; la captura se cerró sola (`boot_during_window`) con un cierre normal del descriptor | Esperado |
| 5 | BOOT 5 s con música (1.ª vez) | sin captura (ventana cerrada por el reset manual); el usuario observó entrada limpia con aviso por voz | Sólo observación humana |
| 5b | BOOT 5 s con música (2.ª ventana UART) | `play_music` a 147,8 s; a los 174,05 s (26 s de música) `BOOT held 5000 ms (device state 6)`; canal cerrado con aviso; `speaking → idle` a 30 ms; `MqttProtocol deinit`; `idle → wifi_configuring` a 0,75 s; hotspot `Xiaozhi-XXXX`, `192.168.4.1`, aviso con voz; sin errores, cancelaciones ni reinicios | Correcto |

Los tiempos de entrada (0,26–0,38 s) corresponden a la secuencia por confirmaciones: ninguna usó el segundo fijo y ninguna dejó estados inconsistentes. El aviso interno «portal opened» llega 2,5–2,6 s después porque la tarea principal está ocupada con el sonido del aviso; sólo desplaza el inicio de la cuenta de 600 s.

## Estado final

- **Firmware instalado:** 2J.1 (`fa2d63f9…dbe3ac`); no se escribió nada más en la flash.
- **Red utilizada:** `<SSID_HOME>` (2,4 GHz, canal 6, WPA3-SAE), configurada por el usuario desde el portal; en la lista guardada ya no está la primera red anterior (`<SSID_HOME_ALT>`, según el log: borrado del elemento 0). Es el único cambio de NVS tras la escritura y lo hizo el usuario. No se ha vuelto a volcar la NVS (requeriría `esptool` y dejaría el chip en el cargador hasta un reset).
- **Portal:** tras la prueba con música quedó abierto (abierto a las 22:15:31 UTC); si nadie lo atiende se cierra solo 600 s después (hacia las 22:25:31 UTC) y reconecta a `<SSID_HOME>`.
- **UART:** cerrada con normalidad en las dos ventanas (`closed`), sin procesos que la usen. Ventana 1: un descriptor y un reset deliberado. Ventana 2 (`capture-music/`, 22:12:32–22:16:12 UTC): un descriptor, sin reset planificado; abrir el puerto reinició el dispositivo (`rst:0x1`, fuera de la ventana armada, igual que en 2I) y volvió a Idle en `<SSID_HOME>` en 16 s.

## Evidencias

`tmp/phase2j1-physical/` (ignorado por Git, índice `sha256.json`): `installation/` (script, preflight, logs de esptool, volcados antes/después), `capture/` y `capture-music/` (`uart-001.raw/.log`, `events.jsonl`, `summary.json`, `control/`) y `observations.jsonl`. Integridad verificada: G-O (1.868 archivos), 2I, índice de 2J.1 y los cuatro archivos del Waveshare.

## Pendiente

- Estrés opcional: cierre MQTT lento con red degradada y OTA durante la pulsación (no se ejecutó OTA real, como se indicó).
- Valorar si se desea volcar de nuevo la NVS para dejar constancia de la lista final de redes.
