# 2I — análisis offline del silencio musical (WriteInterval 2.949.471 µs)

Sólo lectura de `tmp/phase2i-physical/i/` (29 ficheros verificados contra `sha256.json`, 0 diferencias). Sin compilar, sin acceso al dispositivo, sin cambios de firmware. Scripts temporales: `tmp/phase2i-analysis/{parse.py,win.py,corr.py}` (`python3 parse.py ../phase2i-physical/i/capture/uart-001.log parsed.json && python3 corr.py`).

## Conclusión

El hueco es real y está acotado: durante ≈2,9 s el firmware no escribió PCM al I²S y no hubo decode ni output, mientras el I²S siguió emitiendo ceros. En el mismo intervalo el flujo UDP de audio dejó de llegar (≈3,3 s respecto a su calendario) y volvió con ráfaga y 41 paquetes perdidos. El dispositivo seguía vivo y su canal UDP respondió. Es lo compatible con **falta de paquetes de audio aguas arriba del decoder**. No está demostrado si la causa es servidor, red/Wi-Fi o un bloqueo del callback UDP; no hay evidencia contra Opus ni contra I²S.

## Datos demostrados

Ventana `window_end_us=416216588` (esp_timer 406,216–416,216 s; el tick del log va 0,161 s por delante de esp_timer). Sesión: generación 11, estado speaking, de 351,311 a 418,691 s.

| Dato | Valor | Lectura |
| --- | --- | --- |
| Write (k4) | n=709, máx 10.644 µs, suma 6,99 s | 709×10 ms = 7,09 s de audio; no hubo escritura bloqueada |
| WriteInterval (k15) | máx 2.949.471 µs, suma 9.999.996 µs | un único hueco sin llamadas a Write; resto normal |
| Decode / PcmEnqueue / PcmPop / Output | 118 / 118 / 118 / 118 | 118×60 ms = 7,08 s; 7,09 + 2,91 = ventana de 10 s |
| Decode pared | máx 10,8 ms, media 8,2 ms | sin decode lento |
| Cola PCM | aux máx 2, pop máx 1 | sin saturación |
| DmaZeroIdle (k11) | 290 | ≈2,90 s de descriptores a cero **con output inactivo**; contador independiente (ISR) |
| DmaZeroBusy (k12) | 1 | no hubo ceros durante un Output |
| Receive (k0) | 134 paquetes, 27.526 B | esperables ≈167 en 10 s |
| Receive − Decode | +16 en la ventana; acumulado gen 11: +3 al final de la ventana anterior, +19 al final de ésta | la ventana 416–426 s decodifica 120 con 102 recibidos: se drenan |

El recuento DmaZeroIdle×10 ms coincide con (ventana − Write×10 ms) en las ventanas con huecos (p. ej. 39 vs 40 en 401–406 s; 57 vs 58,5 en 391–401 s). Es el único intervalo ≥1 s de toda la captura; los siguientes son 620 ms (356–366 s), 600 ms (391–401 s) y 430 ms (401–406 s).

Secuencia UDP (log MQTT, sin eventos duplicados): el calendario del servidor sigue `seq ≈ 16,667·t_log − 5832` (±1 paquete) en 395,2 / 400,1 / 402,7 / 413,1 s, es decir, tiempo real.

| t_log (s) | Evento |
| --- | --- |
| 402,738 | seq 880 a tiempo (1 perdido) |
| ≈406,4 | vencimiento del seq 942; no se registra ninguna llegada hasta 409,7 |
| ≈406,8 | inicio estimado del hueco (fin de hueco − 2,949 s) |
| 407,038 | PONG UDP, RTT 237 ms (rango habitual 188–363 ms): sonda enviada ≈406,8 |
| 409,748 | seq 944 esperado 942 (2 perdidos); llega 3,1 s tarde |
| 409,768 | seq 970 esperado 950 (20 perdidos); en el mismo ms llega la frase de letra `<<` por MQTT/TCP |
| 409,938 | seq 985 (10 perdidos) y 995 (9 perdidos) |
| 413,058 | seq 1053 (1 perdido), de nuevo a tiempo |
| 416,378 | informe de la ventana |
| 418,848 / 418,691 | `speaking -> listening` (log / evento) |

En 942–994 faltan 41 de 53 secuencias (12 recibidas). Entre 391 y 416 s: 417 secuencias avanzaron (134+161+75 recibidas + 47 perdidas) en 25 s, el ritmo real del servidor. UTC aproximado de 409,75 s: 15:49:30,5 (marca de bloque del host).

1. **Paquetes pendientes**: antes del hueco ≤3 (acumulado), después 16–19 al cierre de la ventana, todos drenados después. No hay evento por paquete en el intervalo (ver limitaciones).
2. **PCM disponible**: no hay evidencia. 290 descriptores a cero con `busy=false` y 118 Output en total indican que el hilo de output no tuvo PCM que escribir; el decoder (≈8 ms por trama) no estaba saturado.
3. **Pausas/cambios de sesión**: ninguno. Entre 351,96 y 418,69 s no hay ni un evento de estado, generación, RxDrop, RxGap, RxStall, Capture ni OutputEnable (el contador de sobrescritura no varió desde 356 s: 310). Generación 11 y speaking constantes; el primer cambio es el fin de la canción.
4. **Recepción y transporte**: ver tabla UDP. El hilo de log y el ciclo AFE (≈20 ms) no tuvieron ninguna pausa >50 ms en 395–420 s; consumer RX máx 53.892 µs sin variación; MMR drop/expired/gaps = 0. El PONG del canal UDP (rama previa a los locks de audio) se procesó dentro del hueco.
5. **Eventos perdidos**: ver limitaciones.

## Limitaciones

- `stream_trace_model.h` sólo guarda como evento las primeras 16 muestras de cada tipo no excepcional **por generación** (Receive, Decode, PcmEnqueue, PcmPop, Output, Write, WriteInterval). En la generación 11 todas están entre 351,82 y 352,69 s. El hueco de 2,949 s sólo existe como máximo agregado: no hay marca de inicio/fin, ni tamaño de cola, ni seq por paquete en el intervalo.
- `Report()` extrae 16 eventos por informe en FIFO; los eventos aparecen impresos con 6–54 s de retraso. Sobrescrituras (anillo de 128): 73, 76, 89 y 72 en las ventanas de 106, 116, 181 y 356 s; ninguna entre 356 y 566 s, así que no se perdieron eventos excepcionales en 352–419 s. Esto no recupera los eventos muestreados.
- `Receive` se registra antes de comprobar la cola (20 paquetes, 1,2 s) y la generación; un descarte por cola llena (sin log) no se distingue de un paquete pendiente. El cierre +1 entre ventanas lo acota a un paquete en ≈1.130.
- Inicio y fin del hueco son inferidos (fin por la llegada del seq 944; inicio por la duración y por el calendario de seq). Concuerdan en ≈0,3 s, compatible con ≈0,3 s de audio en cola/DMA, pero no están medidos.
- La correlación con la observación humana es por unicidad (no hay marca de tiempo humana en `observations.jsonl`). La pérdida de 41 paquetes implica además un salto de contenido.
- Ventanas con huecos menores (620/600/430 ms) tienen o no pérdida de secuencia (356–366 s: ninguna), así que el patrón no es sólo pérdida sino también llegada tardía.
- Sin captura de red externa, sin tiempos del servidor, sin medición de la espera en `audio_queue_mutex_` ni de la profundidad del buzón UDP. El `sdkconfig` local indica `LWIP_UDP_RECVMBOX_SIZE=6`; no está verificado que sea el del binario 2I.

## Hipótesis (no demostradas)

- **H1 servidor/ruta**: pausa o retraso del emisor de audio y ráfaga de recuperación (la letra por TCP coincide a 20 ms con la ráfaga). Apoyo: calendario de seq, PONG con RTT normal durante el hueco. En contra/neutral: no se ve el servidor.
- **H2 pérdida en la ráfaga**: los 41 paquetes perdidos dentro de 12 llegados encajan con desbordamiento de un buffer de recepción ante una ráfaga (AP, lwIP o cola de 20), pero no distingue dónde.
- **H3 bloqueo local del callback UDP** (p. ej. por el mutex de cola): debilitado por el PONG a 407,04 s y por el log/AFE vivos, **no descartado** porque no se midió.
- **Descartado por datos**: escritura I²S bloqueada (máx 10,6 ms), decode lento (máx 10,8 ms), cola PCM saturada, cambio de estado/generación, excepción/watchdog, pérdida RX de micrófono (drop=4/gap=3 constantes). Esto no se extiende a LCD u otros efectos: la comparación B/2I sigue siendo exploratoria.

## Siguiente experimento mínimo

Una variante sólo de traza (nuevo nombre, autorización de flasheo independiente) que reutilice 2I sin cambio de comportamiento y añada: (1) eventos **excepcionales** (fuera del límite de 16 muestras) para Receive con intervalo >250 ms desde el anterior, con seq, hora local y profundidad de decode; (2) evento por salto de seq con nº de perdidos; (3) WriteInterval >100 ms excepcional, con profundidades de cola decode/PCM en ese instante; (4) tiempo de espera de `audio_queue_mutex_` en el callback UDP si supera 10 ms. Repetir la misma petición musical 3 veces con UART abierto y registrar la hora de cada silencio percibido.

Decisión: si el hueco va precedido por un intervalo de Receive de ≈1 s o más con espera de mutex ≈0 y con el PONG vivo, la causa es previa al decoder (servidor/red; entonces capturar en el lado del router/AP). Si el Receive llega pero la espera del mutex o la cola decode crece durante el hueco, es local. No tocar I²S, Opus ni LCD hasta tener ese discriminante.
