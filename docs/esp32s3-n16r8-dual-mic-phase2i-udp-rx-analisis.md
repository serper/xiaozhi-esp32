# 2I — receptor UDP de audio: mapa, puntos de descarte y experimento

Continúa [el análisis del silencio](esp32s3-n16r8-dual-mic-phase2i-silencio-analisis.md). Sólo lectura de código, `sdkconfig`, ELF/mapa y logs de 2I; sin dispositivo, UART, compilación ni cambios. Artefactos 2I: `tmp/phase2i-evidence/diagnostic-artifacts/` (el `xiaozhi.bin` coincide con el SHA-256 instalado `cbfc98c7…5d7`; `EspUdp` está enlazado en el mapa). IDF: `~/.espressif/release-v6.0` (el informe 2I cita 6.0.3).

## 1. Ruta de recepción (2I, MQTT/UDP)

```
AP/router --802.11 (ch1, BW20, WPA2, PS=NONE en speaking)--> Wi-Fi driver (tarea prio 23, core 0; RX: 3 estáticos + 6 dinámicos)
 -> esp_netif -> tcpip_thread lwIP (prio 18, sin afinidad, mbox de entrada 16) -> udp_input -> recv_udp
 -> mbox del socket (6 datagramas)                                   [descarte silencioso si está llena]
 -> tarea "udp_receive" (EspUdp::ReceiveTask, prio 1, stack 3072, sin afinidad; recv() con timeout 1 s)
 -> message_callback_ (en la misma tarea): MqttProtocol lambda (mqtt_protocol.cc:341)
      PONG 0x03 -> ReceivePong (antes de cualquier lock de audio)
      channel_mutex_ (generación; seq<=remote → "duplicate/old"; seq!=remote+1 → "wrong sequence")
      AES-CTR (crypto_mutex_) -> channel_mutex_ otra vez (remote_sequence_=seq)
 -> Application lambda (application.cc:612): sólo si estado == speaking, si no descarta sin log
 -> AudioService::PushPacketToDecodeQueue(wait=false): audio_queue_mutex_; traza Receive (spinlock corto)
      descarta sin log si cola ≥ 20 paquetes (1,2 s) o si generation != playback_generation_
 -> audio_decode_queue_ -> OpusCodecTask (prio 2, 24 kB; un solo hilo para decode+encode) -> audio_playback_queue_ (2) -> AudioOutputTask (prio 4) -> I²S
```

Los mensajes de texto (letra, estados) llegan por otro camino (MQTT/TCP sobre TLS) y no comparten tarea con el UDP.

## 2. Tareas, locks y bloqueos posibles

| Punto | Detalle | Efecto posible |
| --- | --- | --- |
| `udp_receive` prio 1 | sin pin; compite con cualquier tarea ≥1 en ambos cores (p. ej. LVGL prio 1; `audio_input` prio 8, Opus 2, salida 4, AFE, Wi-Fi 23, tcpip 18) | Si no corre ≥0,36 s con llegada a tiempo real, el mbox de 6 se llena y lwIP descarta |
| Callback en la misma tarea | AES-CTR PSA, asignaciones (`std::string` 1500, `vector`, `make_unique`), tres locks y un `ESP_LOGW` por salto | Retraso acumulable; no medido |
| `channel_mutex_` | también lo toman `SendAudio` (sólo para copiar estado), apertura/cierre del canal, timer del probe | Retenciones cortas; `udp->Send()` ya se hace sin el lock |
| `crypto_mutex_` | compartido con el cifrado del micrófono (`SendAudio`, otra tarea) | Espera de microsegundos; sin evidencia de más |
| `audio_queue_mutex_` (`std::mutex`, con herencia de prioridad) | lo usan entrada, Opus, salida, flush, `ResetDecoder` (junto con `decoder_mutex_`) | El decode no lo retiene mientras decodifica; `ResetDecoder`/`ClearQueues` sólo en cambios de generación, y no hubo ninguno en 352–419 s |
| Logs | `ESP_LOGW` desde el callback; AFE emite un aviso cada ≈20 ms por CDC | En la captura no hay pausas de log ≥60 ms en 395–420 s |

Los efectos de CPU/prioridad no pueden confirmarse: 2I no publica perfil de tareas (`FREERTOS_GENERATE_RUN_TIME_STATS=y` está compilado, pero nunca se imprime).

## 3. Configuración efectiva en 2I

Fuente: `diagnostic-artifacts/sdkconfig`, confirmada en el arranque real (`wifi_init: udp mbox: 6`, `tcpip mbox: 16`, `rx ba win: 3`, `Init static rx buffer num: 3`, `dynamic rx buffer num: 6`, línea 158 del log). El `sdkconfig` del worktree coincide.

| Opción | Valor | Nota |
| --- | --- | --- |
| `LWIP_UDP_RECVMBOX_SIZE` | **6** | límite real del socket; `LWIP_SO_RCVBUF` desactivado, por lo que no hay ajuste de tamaño en bytes |
| `LWIP_TCPIP_RECVMBOX_SIZE` | 16 | entrada compartida con TCP/MQTT |
| `LWIP_STATS` | **desactivado** | sin contadores lwIP |
| `LWIP_IRAM_OPTIMIZATION`, `ESP_WIFI_IRAM_OPT`, `RX_IRAM_OPT` | desactivados | |
| `LWIP_TCPIP_TASK_STACK_SIZE` / PRIO | 3072 / 18 | |
| `ESP_WIFI_STATIC/DYNAMIC_RX_BUFFER_NUM` | 3 / 6 | el driver descarta si no quedan búferes y lwIP no libera |
| `ESP_WIFI_RX_BA_WIN` | 3 | |
| `SPIRAM_TRY_ALLOCATE_WIFI_LWIP` | desactivado | Wi-Fi/lwIP usan RAM interna |
| `FREERTOS_HZ` | 100 | el timestamp de log tiene resolución de 10 ms |
| `LWIP_MAX_UDP_PCBS` / `MAX_SOCKETS` | 16 / 10 | |

Estado Wi-Fi observado en el log: `<SSID_HOME_ALT>`, canal 1, BW20, `bgn`, WPA2-PSK sin PMF, RSSI −49 dBm (otro BSSID de la misma SSID a −39), DTIM 3, beacon 106 ms. Entre 343,1 y 424,4 s el ahorro de energía estaba en `NONE` (`PERFORMANCE`), así que el almacenamiento del AP por power-save no explica el hueco. No hay ningún aviso/error de `wifi`, `lwip` o `EspUdp` en toda la captura (sólo `wrong sequence` y avisos ajenos al transporte: frecuencia de muestreo del servidor y un emoji).

## 4. Secuencia, detección y descartes

- `remote_sequence_` (por canal) se actualiza **después** de descifrar. El salto se registra en la entrada del callback, antes de AES y de la cola; su hora de log es por tanto la de llegada a la tarea `udp_receive`, no a la cola decode.
- Un paquete con `seq ≤ remote` se descarta con aviso (`duplicate/old`). En 2I hubo 0 avisos de este tipo: los 54 paquetes faltantes (9 saltos) **no llegaron tarde al callback**; faltaron antes. En las capturas B conservadas no hay ningún salto, pero no llegaron a música.
- Descartes sin traza: generación distinta del canal (`channel_generation_`), estado ≠ speaking, cola decode ≥20, `generation` distinta en la cola, mbox lleno de lwIP, búfer RX Wi-Fi/tcpip mbox lleno. `StreamTrace` cuenta `Receive` antes de comprobar cola/generación, de modo que Receive−Decode mezcla pendientes y descartes de cola (en la ventana 406–416 s el balance se cerró con una diferencia de ≈1 paquete).
- Los saltos de 2I (tiempo de log en s, perdidos): 212,0 (7), 395,2 (1), 400,1 (3), 402,7 (1), 409,7 (2+20), 409,9 (10+9), 413,1 (1). Las llegadas tardías anteriores al hueco coinciden con el calendario del servidor `seq ≈ 16,667·t − 5832`.

Evidencia discriminante ya disponible: el PONG del probe (ReceivePong, misma tarea y mismo mbox) se procesó a 407,038 s con RTT 237 ms (rango 188–364 ms en las otras 12 sondas). El hueco de escritura empezó ≈406,6–406,8 s. Es decir, **en el instante de inicio la tarea `udp_receive`, el mbox y la ruta Wi-Fi→lwIP funcionaban y no había audio en cola delante del PONG**. Esto debilita fuertemente que el hueco se originara en el receptor local (tarea bloqueada o mbox saturado) al menos al principio. No cubre 407,1–409,7 s.

El modelo “receptor bloqueado ≈3 s con llegada a tiempo real” tampoco reproduce el patrón: tras el bloqueo quedarían como mucho 6–7 paquetes y ya viejos (944–949), pero llegaron además 970–974 y 985 con 1–1,7 s de retraso y 41 perdidos entre ellos. Eso indica paquetes retenidos y soltados aguas arriba (red, AP, driver o servidor), con pérdida parcial de la ráfaga. Es una inferencia, no una medición. Persiste una explicación híbrida: retención aguas arriba y desbordamiento del mbox/driver al recibir la ráfaga (6 paquetes consecutivos recibidos coinciden con el tamaño 6, un solo caso).

## 5. Estadísticas nativas disponibles

| Necesidad | ¿Existe? | Estado en 2I |
| --- | --- | --- |
| Pérdida antes de lwIP | `esp_wifi_statis_dump(WIFI_STATIS_*)` (imprime búferes, RX/TX, HW, PS); RSSI vía `esp_wifi_sta_get_ap_info` | disponible en la biblioteca, nunca llamado (sólo `GetRssi` bajo demanda en JSON de estado) |
| Descarte en el mbox UDP | **no**: `recv_udp` retorna sin contar; `LWIP_STATS` desactivado y, aunque se activara, ese descarte no tiene contador propio | no medible |
| Cola de entrada del socket | `ioctl(FIONREAD)` sólo con `LWIP_SO_RCVBUF`/modo Linux | no disponible |
| Retraso del callback | no nativo | derivable en firmware (hora de `recv` frente a hora de entrada del callback) |
| Espera de mutex | no nativo (`SPUC_LATENCY_DIAGNOSTICS` lo medía en otras variantes; desactivado en 2I) | no medible |
| Cola decode llena / generación incorrecta | `scheduling_trace` (sólo con `SPUC_SCHED_DIAGNOSTICS`) | desactivado; descarte mudo |
| Uso de CPU por tarea | `vTaskGetRunTimeStats` compilado | no se publica |

## 6. Captura externa en AP/router

Es viable y es la medida de mayor valor sin firmware, con límites:

- **Cabecera en claro**: el datagrama de audio lleva `type 0x01`, longitud, `timestamp` (offset 8) y `sequence` (offset 12, big-endian) sin cifrar; sólo el payload Opus va con AES-CTR. En el lado cableado/LAN del AP, donde el WPA2 ya está descifrado, se puede leer el `seq` por paquete (en `tshark`: `udp.payload[12:4]`) y compararlo con los saltos del log del dispositivo.
- **WAN y LAN a la vez** (en el router): `WAN` ve la llegada desde Internet; `LAN/bridge` la salida hacia el AP. Comparar ambas separa Internet/servidor de router/AP. La IP del servidor UDP no se registra (el `ESP_LOGI` está comentado); se filtra por la IP del dispositivo (<IP_ESP32> en ese arranque; DHCP puede cambiar, MAC <MAC_ESP32>) y UDP.
- **Sobre el aire** (monitor mode, canal 1/BW20): WPA2 cifra el cuerpo, aunque las cabeceras 802.11 (reintentos, tamaños, tiempos, A-MPDU) son visibles; descifrar exigiría capturar el 4-way handshake (reiniciar el dispositivo) y la contraseña (PMF desactivado, así que es posible). Útil sólo si la captura cableada muestra los paquetes en el AP pero faltan en el dispositivo.
- **Sincronización**: hora de la captura con NTP; la hora del dispositivo se ancla a la del host por los bloques UART (±~10–100 ms) y, mejor, por los saltos de `seq` y los PONG (`UDP RTT`, cada ≈16 s), que son visibles en ambos lados. La escala de 3 s del problema tolera esos errores.
- **Límites**: el host de análisis es una VM/WSL (<NET_WSL>/20, NAT) y no ve la red <LAN>/24; no hay `tcpdump`/`tshark` instalados (no se instalan aquí); el router/AP es desconocido y hay dos BSSID (¿malla o repetidor?). Si el AP secundario tiene retorno inalámbrico, una captura sólo en el router no ve el último salto. Sin acceso a la red de origen no se ve el servidor.

## 7. Instrumentación mínima si hace falta firmware

Sólo si la captura externa muestra que el paquete llegó al AP y no al callback:

1. En `EspUdp::ReceiveTask`/callback: hora de retorno de `recv` y hora de entrada/salida del callback; evento si >50 ms.
2. Evento excepcional por salto de `seq` (seq, perdidos, hora, hueco desde el paquete previo) y por intervalo entre llegadas >250 ms, fuera del límite de 16 muestras de `StreamTrace`.
3. Espera de `audio_queue_mutex_` en el push (>10 ms) y motivo de cada `return false` (cola llena, generación, parada) como contadores.
4. Una llamada periódica a `esp_wifi_statis_dump` y al RSSI, y a `uxTaskGetStackHighWaterMark` de `udp_receive` (3072 B es ajustado).
5. Drenar el anillo de eventos con más de 16 por informe.

## 8. Siguiente experimento recomendado

**Captura sincronizada WAN+LAN en el router mientras se repite en 2I la misma petición musical** (2I ya instalado; no requiere compilar ni flashear). Hay que repetir unas 3 veces hasta que aparezca un silencio ≥1 s o un salto de `seq`, con el monitor UART habitual (requiere autorización nueva). Guardar en el pcap cabeceras UDP y los primeros 32 B, y extraer la hora de cada paquete por `seq`.

Decisión, por cada intervalo con `seq` perdido o tardío en el dispositivo:

| Observación en el router | Interpretación |
| --- | --- |
| El `seq` falta o llega con retraso/en ráfaga ya en WAN | Servidor o Internet; el dispositivo es inocente |
| Llega a tiempo a WAN, pero con retraso o ausente en LAN | Router/AP/retorno de malla |
| Llega a tiempo y completo a LAN, pero falta en el dispositivo | Radio, driver Wi-Fi, lwIP o callback: pasar a la instrumentación del apartado 7 y, si procede, captura en monitor mode |
| Nunca aparece un silencio ni salto en 3 intentos | No concluyente; no aumenta la confianza en 2I frente a B |

Si no se dispone de acceso al router, la alternativa sin firmware es una repetición con **dos dispositivos o un cliente de referencia** (p. ej. un móvil reproduciendo el mismo servicio en la misma Wi-Fi) para ver si el servidor emite también huecos; no sustituye a la captura de paquetes. No tocar I²S, Opus ni la ruta de colas hasta separar servidor/red de dispositivo.
