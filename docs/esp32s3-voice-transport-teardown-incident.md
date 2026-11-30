# SPuC Voice — Incidencia: espera agotada al destruir un socket del transporte

**Estado.** Abierta en el firmware instalado y en todas las ramas basadas en `esp-ml307` 3.8.2.
Detectada en la auditoría offline de `dev/spuc-turn-diag` y ampliada en la auditoría de lectura
posterior (30/11/2026). Corrección en prototipo, sin integrar ni instalar:
`docs/esp32s3-voice-transport-lifecycle.md` (rama `dev/spuc-transport-lifecycle`). No la
resuelve la corrección P2 del diagnóstico de turno, que solo evita una carrera dentro del propio
diagnóstico y marca los datos dudosos.

Clasificación usada: **[H]** hecho confirmado en el código o en el binario; **[R]** riesgo
potencial con una ruta concreta; **[N]** condición no reproducida en el equipo.

## 1. Código afectado

Componente gestionado `78/esp-ml307` 3.8.2 (hash del registro `169c86fb…`, commit
`dea62517`), idéntico en `rel1` (`8227cfad…`), en el shadow-gate instalado (`74e79ce6…`) y en la
candidata turn-diag: mismas fuentes por hash y mismo desensamblado normalizado de
`EspUdp::Connect`, `Disconnect`, `ReceiveTask` y `~EspUdp` en los tres ELF. **[H]**

| Clase | Función | Comportamiento |
|---|---|---|
| `EspUdp` (`src/esp/esp_udp.cc`) | `Connect()` | crea el socket, `SO_RCVTIMEO = ESP_UDP_RECEIVE_POLL_MS = 1000 ms`, y la tarea `udp_receive` (prioridad 1, 3 072 B) con el puntero crudo `this` |
| `EspUdp` | `Disconnect()`, llamada por `~EspUdp()` | `connected_ = false`, `close(udp_fd_)`, `udp_fd_ = -1` y espera el bit `ESP_UDP_EVENT_RECEIVE_TASK_EXIT` **como máximo 10 s**; si no llega, registra «Failed to wait for receive task exit», pone `receive_task_handle_ = nullptr` y continúa |
| `EspUdp` | `~EspUdp()` | tras `Disconnect()`, `vEventGroupDelete(event_group_)`; después se libera el objeto con `message_callback_` |
| `EspTcp` (`src/esp/esp_tcp.cc`) | `Disconnect()`, `~EspTcp()` | `shutdown()`, la misma espera de 10 s, después `close()` y `vEventGroupDelete()` |
| `EspSsl` (`src/esp/esp_ssl.cc`) | `Disconnect()` | misma espera de 10 s |

## 2. Ciclo de vida actual de `udp_receive`

1. **Creación** [H]: `MqttProtocol::OpenAudioChannel()` (tarea `main`) crea `EspUdp`,
   registra el callback con `OnMessage([this, generation, probe] …)` y llama a `Connect()`; la
   tarea recibe `this` (puntero crudo al `EspUdp`).
2. **Propiedad del socket** [H]: `MqttProtocol::udp_` (`shared_ptr<Udp>`); copias temporales en
   `SendAudio()` y `ProcessPending()`, ambas en `main`. Todos los cierres (`CloseAudioChannel`,
   `OpenAudioChannel` con el canal anterior, `~MqttProtocol`) también corren en `main`.
3. **Lo que usa la tarea** [H]: `connected_`, `udp_fd_`, `event_group_` y `message_callback_` del
   objeto; dentro del callback, la lambda con `this` (`MqttProtocol`), `generation` y el
   `shared_ptr<ProbeChannel>`; la lambda vive dentro de `message_callback_`, es decir, dentro del
   objeto `EspUdp`.
4. **Inicio del cierre** [H]: `udp.reset()` en `main` llega a `~EspUdp()` → `Disconnect()`.
5. **Parada y desbloqueo** [H]: `connected_ = false` y `close(fd)`. Si la tarea está dentro de
   `recv()`, lwIP (con `LWIP_NETCONN_FULLDUPLEX`, fijo en ESP-IDF) la despierta y reserva el
   número hasta que vuelve; si se pierde el despertar, el `SO_RCVTIMEO` de 1 s hace volver a
   `recv()` y la tarea ve `connected_ == false`.
6. **Espera** [H]: hasta 10 s. Si vence: registra el error, olvida el handle y continúa.
7. **Destrucción** [H]: `~EspUdp()` borra el grupo de eventos; el objeto y la lambda
   (`message_callback_`) se liberan.
8. **Sesión nueva** [H]: `main` puede abrir otro canal (otra tarea `udp_receive`) mientras la
   anterior siga viva, si la espera venció.

## 3. Ruta concreta de uso tras liberar

Si la espera vence con la tarea aún viva [H, por lectura de código]:

- la tarea, al volver de lo que la retenía, lee `connected_` y `udp_fd_` del objeto liberado;
- si estaba dentro del callback, la lambda que ejecuta (`this`, `generation`, `probe`) ya fue
  destruida con `message_callback_`; `ReceivePong()` recibe `probe` por referencia a esa lambda;
- al salir, `xEventGroupSetBits(udp->event_group_, …)` lee un miembro del objeto liberado y
  escribe en un grupo de eventos borrado (memoria que puede pertenecer ya a otro objeto).

No hay doble liberación del objeto (se libera una vez); sí uso tras liberar y escritura en memoria
reutilizada. Tras el vencimiento pueden coexistir dos tareas receptoras y dos callbacks sobre el
mismo `MqttProtocol`.

## 4. Otros defectos del mismo código

- **F1, carrera formal sobre `udp_fd_`** [H]: `int` no atómico escrito por `Disconnect()` (`main`)
  mientras `ReceiveTask()` lo lee en cada vuelta. Comportamiento indefinido según C++; en este
  hardware (lectura alineada de 32 bits) es benigna, pero permite F2.
- **F2, reutilización del número de descriptor** [R]: si el cierre llega cuando la tarea está
  entre la comprobación de `connected_` y la entrada en `recv()` (fuera de lwIP), el número queda
  libre de inmediato; otra tarea (reconexión TLS de MQTT, DNS, HTTP/OTA) puede recibirlo, y la
  tarea antigua lee entonces de un socket ajeno: roba sus datos y, si ese socket no tiene timeout,
  se bloquea, lo que agota los 10 s y lleva a la ruta del apartado 3. Ventana de pocas
  instrucciones; reproducido solo en el modelo de host.
- **Duración de la lambda** [H]: el callback captura `this` de `MqttProtocol` sin referencia
  propia; nada impide destruir `MqttProtocol` con un callback en curso salvo la espera de 10 s.

## 5. Condiciones necesarias para agotar los 10 s [N]

Con `SO_RCVTIMEO` de 1 s, la tarea sale en ≤ 1 s salvo que:

1. esté **dentro del callback** más de unos 9 s: no se ha encontrado una espera larga
   (`channel_mutex_` y `audio_queue_mutex_` se sueltan rápido; `PushPacketToDecodeQueue` se llama
   con `wait = false`);
2. sufra **inanición** unos 10 s en los dos núcleos (prioridad 1, sin afinidad): el watchdog de
   tareas (10 s, sin panic) solo avisaría;
3. quede **bloqueada en un socket ajeno** sin timeout (F2);
4. el último `shared_ptr` se suelte **desde la propia tarea receptora** (esperaría a sí misma):
   no existe esa ruta en el código actual.

## 6. Evidencia física disponible

47 capturas UART guardadas (2K.2 a shadow-gate D2), 124 cierres medidos con `udpc`
(`MqttProtocol::CloseAudioChannel` → `udp.reset()`): máximo 26,3 ms; ningún «Failed to wait for
receive task exit» [H]. La reapertura (`OpenAudioChannel` con canal anterior) y la destrucción de
`MqttProtocol` no están instrumentadas. El transporte activo en el equipo es MQTT/UDP (sin líneas
de WebSocket en las capturas).

## 7. Consecuencias si ocurre

Corrupción de heap, panic en `udp_receive` («LoadProhibited»/«StoreProhibited») o
«CORRUPT HEAP» más tarde en otro código; llamadas a `on_incoming_audio_` desde dos tareas; `main`
bloqueado hasta 10 s (UI, estados, uplink). En el diagnóstico de turno, dos productores de `rx`
(P2 marca los bins, sin garantía de detectarlo todo).

## 8. Síntomas que la identificarían

«Failed to wait for receive task exit» (TAG `EspUdp`/`EspTcp`/`EspSsl`); `udpc` cercano a 10 s;
`main` congelado unos 10 s; después, panic o corrupción de heap; con turn-diag, `td-hwm … n=2` y
`rxsw` con solapes.

## 9. WebSocket

`EspTcp` (y `EspSsl`) siguen el mismo patrón de espera de 10 s y destrucción; el modelo de host
reproduce su uso tras liberar con un callback bloqueado [H en el modelo]. No se usa en el equipo.

## 10. Alternativas evaluadas

| | Seguridad de memoria | Fin garantizado | Bloqueo al cerrar | Reconexión / latencia | Complejidad | Prueba de host | Firmware instalado |
|---|---|---|---|---|---|---|---|
| A. Espera sin límite | sí | no | alto (`main`) | sin cambio | mínima | sí | imagen nueva |
| B. Estado compartido con la tarea | sí | acotado en el lado del propietario | bajo | cierre inmediato; socket liberado ≤ 1 período de sondeo | media | sí | imagen nueva |
| C. Fuga al vencer | sí, si se desactiva el callback | sí | bajo | sin cambio | baja | parcial | imagen nueva |
| D. Barrera de generación | no | — | — | sin cambio | baja | sí | imagen nueva |
| E. Detectar autodestrucción | solo ese caso | — | — | — | baja | sí | imagen nueva |

Elegida B como punto de partida; diseño, mecanismo de componente y prototipo en
`docs/esp32s3-voice-transport-lifecycle.md`.
