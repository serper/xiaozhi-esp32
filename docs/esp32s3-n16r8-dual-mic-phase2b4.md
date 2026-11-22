# Fase 2B.4 — prueba física GMT130-V1.0, SPI modo 3

Fecha: 2026-11-17. Una instalación de aplicación autorizada, completada y
verificada. **Patrón e interfaz visibles, con anomalía visual pendiente en la franja superior.**

## Identidad y comprobaciones

Puerto `/dev/ttyACM0` libre antes de operar; USB `1a86:55d3`, serie
`<USB_SERIAL>`. esptool identificó ESP32-S3 QFN56 revisión v0.2,
MAC `<MAC_ESP32>`, flash 16 MB y PSRAM integrada 8 MB AP_3v3.
La identidad coincide con las fases anteriores.

Se verificaron todos los hashes del manifiesto archivado de
`tmp/phase2b3-evidence/lcd-mode3-1mhz-artifacts/`. Aplicación seleccionada:
`build/xiaozhi.bin` **dentro de ese archivo**, no el build actual del worktree.
SHA-256: `c15474ac3cc327ef01f0bd6403079b4e4d412e3fe05343e503d65886dbfccad7`.
Tamaño 2.599.120 B; variante `spuc-s3-n16r8-dualmic-st7789-lcd-mode3-1mhz`.

Se leyó la tabla real desde 0x8000 (4.096 B): coincide con la compilada.
Los argumentos generados mantienen aplicación en **0x20000**. El respaldo
original completo sigue disponible, 16.777.216 B, con SHA-256
`e216cb7e104eca31e9ada8f59999512638e09f2de7522431825c4f44d77b2a59`.

## Única instalación

Con entorno IDF existente, sin compilar ni modificar firmware:

```sh
python -m esptool --chip esp32s3 --port /dev/ttyACM0 --after no-reset \
  --baud 921600 write-flash --flash-mode dio --flash-size 16MB \
  --flash-freq 80m 0x20000 \
  tmp/phase2b3-evidence/lcd-mode3-1mhz-artifacts/build/xiaozhi.bin
python -m esptool --chip esp32s3 --port /dev/ttyACM0 --after no-reset \
  verify-flash 0x20000 \
  tmp/phase2b3-evidence/lcd-mode3-1mhz-artifacts/build/xiaozhi.bin
```

Salida correcta, digest comprobado tanto al escribir como en verificación
independiente. Se compararon byte a byte 24.576 B leídos de 0x9000–0xefff
antes/después: **sin cambios**, incluidas NVS y datos OTA. No se escribieron
bootloader, assets, tabla ni combinado. No hubo erase-flash ni reintentos.

## Arranque y observación

El usuario respondió «listo» y se reinició mediante EN con la captura ya abierta.
Captura del 17 de noviembre de 2026: 21:52:18–21:53:02 UTC
(22:52:18–22:53:02 Europe/Madrid), 44,231 s y 11.182 bytes raw.
Se conservan timestamps UTC de recepción con offsets, además de tiempos IDF.

Comprobaciones automáticas del dispositivo:

- ELF de arranque `a3a1ae272...`, igual al ELF archivado completo
  `a3a1ae272e7b92fa39af382f8b6d2ebcb5830c27fa46b58d01ffc4059ee0f931`.
- A 238 ms: `SPI2 mode=3 hz=1000000 CS=NC`, GPIO previstos, RGB565/RGB,
  inversión activada, offsets 0,0 y orientación conservada.
- A 368 ms: comienza el patrón directo; a 1.348 ms terminan transferencias,
  seguido del intervalo anunciado de tres segundos antes de LVGL.
- A 5.318 ms el display habitual activa DISPON. La aplicación inicia a
  5.338 ms; MQTT conecta y alcanza idle a 17.138 ms.
- Sin excepción, watchdog o reinicio inesperado en la captura. La conexión
  existente se recupera sin aprovisionar de nuevo. El monitor se cerró y el
  puerto quedó libre. El firmware LCD autorizado permanece instalado.

**Observación humana:** ante la solicitud de observar barras, bordes, línea
central y UI, el usuario respondió: **«Patrón completo y después interfaz
Xiaozhi»**. No informó destellos, desplazamiento ni colores incorrectos;
no se presenta esto como una calibración colorimétrica.

Se considera **validada preliminarmente la comunicación SPI modo 3 a 1 MHz
con este módulo GMT130-V1.0 y la salida de LVGL**. La confirmación procede de
la observación visual, no sólo del log de inicialización.

La comparación anterior era modo 0 a 20 MHz, de modo que cambiaron modo y
frecuencia. Esta prueba no demuestra que modo 0 falle a 1 MHz ni que modo 3
sea obligatorio en todas las unidades. La variante control modo 0/1 MHz sigue
compilada, sin instalar. No se realizó una segunda escritura ni un cambio de
pines, secuencia, orientación, offsets o audio.

Siguiente paso recomendado: conservar esta configuración que muestra imagen;
si se quiere aislar la causa entre modo y frecuencia, autorizar por separado
una futura prueba del control modo 0 a 1 MHz. No se ejecuta esa prueba ni se
reinstala el firmware de latencias automáticamente. La tarea futura de audio
sigue siendo independiente.

## Evidencias

`tmp/phase2b4-evidence/`, privado e ignorado por Git: identidad, tabla real,
lecturas privadas de persistencia, flash/verify, comandos, manifiesto seleccionado
y hashes de fuentes anteriores. `WRITE_ATTEMPTED` y `FLASH_VERIFIED` registran
la única instalación. El manifiesto final vincula hashes de artefactos, logs,
persistencia y observación humana. Fuentes y los hashes protegidos del checkout
Waveshare coinciden antes/después; sin recompilación, push ni merge.


## Corrección posterior de la observación visual

El usuario precisa después de la prueba que el primer aproximadamente 10 %
superior presenta líneas horizontales alternas: una normal, una negra.
Confirma expresamente que **también estaba en el patrón RGB**, no sólo en LVGL.
Esta precisión sustituye la interpretación inicial de patrón íntegro sin defectos.
La comunicación entrega imagen y LVGL funciona, pero **no se valida la integridad
visual del panel** mientras persista la franja.

El patrón de producción sólo introduce negro en las filas centrales 119/120;
no genera líneas negras alternas en la parte superior. Además se dibuja antes
de crear LVGL y espera DMA por fila. Por tanto, un defecto exclusivo de LVGL o
de su buffer de 20 filas no explica por sí solo esta observación.

Quedan abiertas la recepción SPI, la escritura/direccionamiento de GRAM,
la configuración interna del panel y el propio módulo. La observación no
permite escoger entre ellas ni demostrar un fallo físico. No se cambia modo,
GPIO, frecuencia, offsets, inversión, comandos o alimentación para explorarlo.

Siguiente diagnóstico: comprobar si la franja permanece en las mismas filas
con colores planos y contorno numerado; comparar el control modo 0/1 MHz sólo
con autorización independiente. Capturar RESET/DC/CLK/MOSI a 1 MHz para verificar
ventanas de filas y bytes RGB565 recibidos; si el bus es correcto y el defecto
permanece, revisar parámetros específicos del módulo y luego el hardware.
No se ha efectuado reinicio, flasheo ni modificación de firmware adicional.
