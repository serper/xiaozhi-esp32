# Fase 2C — instalación y aceptación física

Fecha: 2026-11-18 (Europe/Madrid). **Instalación y funcionamiento verificados;
aceptación con reservas: dos pérdidas RX aisladas y microcorte de voz pendiente.**
No se declara captura global sin pérdidas ni reproducción completamente limpia.

## Instalación única e integridad

Variante normal `spuc-s3-n16r8-dualmic-st7789`, aplicación de
`tmp/phase2c-evidence/normal-artifacts/build/xiaozhi.bin`, SHA-256
`7ac9aed35d9f2577abf128647085bc454b198289337ba516d6fd9f7bc25c4925`.
Se contrastaron manifiesto e índice de artefactos antes de escribir.

Puerto libre, USB 1a86:55d3 serie <USB_SERIAL>; ESP32-S3 v0.2,
MAC <MAC_ESP32>, flash 16 MB y PSRAM integrada 8 MB AP_3v3.
Tabla real leída desde 0x8000 idéntica a la archivada; offset app 0x20000.
Respaldo anterior de 16.777.216 B disponible y hash verificado:
`e216cb7e104eca31e9ada8f59999512638e09f2de7522431825c4f44d77b2a59`.

Se ejecutó una escritura, sin reintento:

```sh
python -m esptool --chip esp32s3 --port /dev/ttyACM0 --after no-reset \
  --baud 921600 write-flash --flash-mode dio --flash-size 16MB \
  --flash-freq 80m 0x20000 \
  tmp/phase2c-evidence/normal-artifacts/build/xiaozhi.bin
python -m esptool --chip esp32s3 --port /dev/ttyACM0 --after no-reset \
  verify-flash 0x20000 \
  tmp/phase2c-evidence/normal-artifacts/build/xiaozhi.bin
```

Digest de escritura y verificación posterior correctos. Los 24.576 B de
0x9000–0xefff antes/después son idénticos, incluidas NVS y datos OTA. No se
escribieron combinado, bootloader, assets ni tabla; no hubo erase-flash.
No se recompiló ni modificó código. Waveshare conserva sus hashes protegidos.

## Arranque real

Captura desde EN, 415,983 s: 17 de noviembre 23:42:14–23:49:10 UTC,
**18 de noviembre 00:42:14–00:49:10 Madrid**. Se guardaron bytes originales y
timestamps UTC por bloque recibido, con offsets. El monitor quedó cerrado y
el puerto libre. El firmware normal 2C permanece instalado.

ELF de arranque `06e0566df...`, correspondiente al artefacto seleccionado.
PSRAM detectada 8.388.608 B. MMR 3 canales, AEC/SE/VAD y wn9_alexa solicitados;
feed 1024×3, fetch 512×1. `afe_ingress` inicializa cola de 11.880 B, 12 bloques,
edad 120 ms, stack 4096, prioridad 3/core 0. El avance de accepted y la respuesta
al usuario confirman actividad del nuevo camino; no hay snapshot de tarea.

LCD modo 3/1 MHz confirmado, sin logs de patrones. La aplicación inicia a
1.358 ms, frente a los 54.778 ms del diagnóstico de filas; ese contraste incluye
retirar toda aquella secuencia, no es una medida aislada del controlador.
El usuario confirma «Ha aparecido la interfaz directamente».

Sin excepciones, watchdog ni reinicios inesperados durante la captura.

## Pruebas funcionales y observación humana

| Etapa | Tiempos aproximados desde boot | Resultado |
| --- | --- | --- |
| Espera inicial | 15–74 s | RX y cola MMR sin pérdidas |
| Conversación | 74–144 s | Hora, explicación de física cuántica y despedida reconocidas |
| Espera posterior | 144–224 s | Contadores de pérdida estables |
| Música y petición de hora | 224–345 s | Usuario confirma música sin microcortes, interrupción y respuesta de hora |
| Espera final | 345–416 s | Sin incremento sostenido de pérdidas |

El usuario percibió un microcorte al principio de la explicación de física
cuántica. La petición se registra a 90.418 ms y el primer texto TTS a 92.298 ms:
«La física cuántica es la rama de la ciencia...». Ésa es la localización humana
aproximada; no hay una marca eléctrica precisa del corte.

Durante música el usuario pidió la hora y obtuvo la respuesta, luego dijo
adiós y finalizó. La interrupción es funcional según su observación. No hubo
confirmación específica de ausencia de fragmentos antiguos, por lo que ese
criterio estricto no se da por demostrado. El log muestra cortes de generación
mediante flushed/rejected, pero esos agregados no prueban el contenido audible.

## Continuidad RX y cola MMR

Última ventana, a 412,2 s:

| Contador | Valor |
| --- | ---: |
| DMA RX blocks | 39.646 |
| RX drop / gap | 2 / 2 |
| RX bad / timeout / errors | 0 / 0 / 0 |
| RX enable / disable | 1 / 0 |
| RX consumer máximo | 52.437 µs |
| RX wait / read máximos | 24.301 / 24.522 µs |
| Intervalo DMA máximo | 10.080 µs |
| MMR accepted | 39.497 |
| MMR drop / expired / gaps | 0 / 0 / 0 |
| MMR rejected / flushed | 23 / 32 |
| MMR depth final / máxima | 1 / 9 de 12 |
| MMR edad máxima a dequeue | 83.019 µs |
| Descarte inactivo intencionado | 15.360 frames por canal |
| Warm-up intencionado | 3.840 frames por canal |

No reaparecen reinicios periódicos de I²S. Tampoco hay saturación ni expiración
sostenida de la cola desacoplada. En ventanas estables avanza unos 500 bloques
por cinco segundos, con pérdidas estables. La edad registrada no incluye todo
el tiempo posterior de control, ensamblaje AFE, Opus o red.

Las dos pérdidas RX reales se detectan en ventanas que terminan a 82,228 y
227,238 s. La primera incluye cambios speaking/listening y la consulta de hora;
la segunda incluye conexión/reactivación. No hay resolución para atribuir cada
bloque a un instante/causa exactos. **No se reclasifican como descarte intencionado.**

En cambio, discard_inactive y warmup cuentan consumo deliberadamente no enviado
al AFE. flushed vacía cola al cambiar sesión. rejected agrupa metadata inválida,
anterior al corte o futura: su crecimiento se concentra en transiciones y es
compatible con cortes de sesión, pero no se identifica el motivo individual
sólo con el agregado. No se equipara ese contador a pérdida de hardware.

Comparación orientativa: 2B.3 tenía 977 pérdidas RX en unos 367 s y hasta
452 ms entre lecturas; ahora hay 2 en unos 416 s y 52,4 ms. No es una comparación
controlada de idéntico contenido/carga. Sí respalda la mejora del desacoplamiento
y la desaparición del patrón recurrente, sin demostrar cero pérdida absoluta.

## Microcorte TX, avisos y límites de medida

En torno al comienzo de la respuesta cuántica, ventanas a 92,218 y 97,218 s,
MMR drop/expired/gaps permanecen cero y RX drop sigue en uno, sin incremento.
No hay error TX ni escrituras parciales. Por tanto, no hay evidencia de que
ese microcorte coincida con una nueva pérdida RX. Esta compilación no publica
cadencia Opus, cola TX ni descriptores cero: **underrun TX no demostrado ni descartado**.

Se registran **14.848 avisos del vendor** «Ringbuffer of AFE is empty» durante
el sondeo de fetch de 20 ms. fetch_waits alcanza 14.706 en el último snapshot;
la diferencia incluye tiempo posterior y la granularidad de publicación.
El contador de espera no es un contador de pérdida PCM. Los avisos pueden
perturbar UART/planificación y deben corregirse o aislarse en otra fase; no se
suprimieron ni cambiaron parámetros durante esta validación. No se demuestra
que sean la causa del microcorte.

SRAM libre al final 144.311 B, mínimo histórico 35.712 B, sin fallo de memoria.
PSRAM detectada 8 MB; su espacio libre, CPU por núcleo/tarea y stack high-water
marks **no están disponibles en los logs de esta compilación normal**. No se
presentan valores de la antigua variante de latencias como medición nueva.
Obtenerlos requiere otra instrumentación/variante y autorización independiente.
Referencia ausente acumulada: 4.387 frames, rellenados con cero por el códec;
la calibración acústica de referencia/AEC permanece pendiente.

## Aceptación y siguiente paso

Aceptados: instalación/integridad/persistencia, arranque LCD directo, ejecución
MMR asíncrona, conversación, música e interrupción funcional; sin excepciones,
reinicios periódicos ni pérdidas recurrentes de cola MMR.

**Aceptación global con reservas:** persisten dos pérdidas RX aisladas, un
microcorte de voz y ruido masivo de log del vendor. No se declara RX global
sin pérdidas, reproducción sin cortes ni ausencia estricta de muestras antiguas
tras interrupción. La mejora principal queda medida, no una reparación absoluta.

Siguiente diagnóstico propuesto, sin ejecutarlo: abordar el sondeo/log de fetch
sin bloquear el drenaje ni ocultar errores; medir los huecos RX aislados y el
inicio TTS con marcas de generación y colas TX/Opus. Repetir la interrupción
con una frase identificable para detectar contenido antiguo. Sin aumentar
buffers/prioridades ni cambiar AEC a ciegas. No se autoriza otra instalación
por este informe.

Evidencias privadas e ignoradas: `tmp/phase2c-evidence/physical/`, con identidad,
tabla, persistencia antes/después, flash/verify, raw/log/timestamps, análisis de
ventanas, observación humana e índice SHA-256. No hubo push ni merge.
