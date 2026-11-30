# SPuC Voice — Incidencia: espera agotada al destruir un socket del transporte

**Estado.** Abierta. Detectada en la auditoría offline de `dev/spuc-turn-diag` (30/11/2026).
Sin corregir: no se ha modificado el transporte. No la resuelve la corrección P2 del diagnóstico
de turno, que solo evita una carrera dentro del propio diagnóstico y marca los datos dudosos.
Sin evidencia física: no se ha observado en el equipo ni se ha forzado.

## 1. Código afectado

Componente gestionado `78__esp-ml307` (no se edita a mano; `managed_components/`):

| Clase | Función | Comportamiento |
|---|---|---|
| `EspUdp` (`src/esp/esp_udp.cc`) | `Disconnect()`, llamada por `~EspUdp()` | cierra el fd y espera el bit `ESP_UDP_EVENT_RECEIVE_TASK_EXIT` **como máximo 10 s**; si no llega, registra «Failed to wait for receive task exit», pone `receive_task_handle_ = nullptr` y continúa |
| `EspTcp` (`src/esp/esp_tcp.cc`) | `Disconnect()`, llamada por `~EspTcp()` | `shutdown()` y la misma espera de 10 s; después cierra el fd |
| `EspSsl` (`src/esp/esp_ssl.cc`) | `Disconnect()` | misma espera de 10 s |

Tras `Disconnect()`, `~EspUdp()` borra el grupo de eventos y el objeto se libera.

## 2. Condición que produce el uso tras liberar

Si la tarea receptora (`udp_receive`, prioridad 1, 3 072 B; o la tarea TCP/TLS del WebSocket)
**no termina en 10 s** después de cerrar el socket, el destructor continúa y libera el objeto
mientras la tarea sigue viva. Al reanudarse, la tarea:

- lee `connected_`, `udp_fd_` y `message_callback_` de un objeto liberado;
- puede invocar `message_callback_`, que entra en `MqttProtocol` (lambda de `OnMessage`) y, desde
  allí, en `on_incoming_audio_` de `Application`;
- al salir, ejecuta `xEventGroupSetBits(udp->event_group_, …)` sobre un grupo ya borrado.

Situaciones que pueden impedir la salida en 10 s (ninguna observada):

1. Inanición de la tarea receptora (prioridad 1) por tareas de mayor prioridad con la CPU
   saturada durante 10 s.
2. La tarea receptora bloqueada dentro del callback: espera de `channel_mutex_` en el lambda de
   MQTT o de `audio_queue_mutex_` en `PushPacketToDecodeQueue` (con `wait = false` no espera al
   `condition_variable`, pero sí al mutex) mientras el hilo que destruye el socket retiene uno de
   esos recursos o depende de ellos. `CloseAudioChannel()` suelta `channel_mutex_` antes de
   destruir el socket y `SendAudio()` destruye su copia sin el mutex; no se ha encontrado un
   camino concreto.
3. Destrucción desde la propia tarea receptora (soltar la última referencia dentro de su
   callback): esperaría a su propia salida y agotaría siempre los 10 s. En el código actual no se
   ha encontrado ese camino.
4. `recv()` que no vuelve tras `close()` (el comentario de `Disconnect()` indica que `close()` lo
   despierta con `LWIP_NETCONN_FULLDUPLEX`; no se ha verificado en todas las configuraciones).

## 3. Quién destruye y cuándo (código actual)

En MQTT, los poseedores del `shared_ptr<Udp>` son `udp_`, la copia temporal de `SendAudio()` y la
de `ProcessPending()` (sonda), y todos se ejecutan en la tarea `main`. `CloseAudioChannel()` se
llama desde `main` (directamente o mediante `Schedule`, incluida la ruta del `goodbye`, de la
actualización por MCP y de la caída de red). Por tanto, la destrucción, con su espera, ocurre en
`main` antes de que `main` pueda abrir un canal nuevo. **Solo si se agota la espera de 10 s
pueden coexistir dos tareas receptoras**; también se bloquea `main` hasta 10 s.

En WebSocket, `websocket_` se destruye en `main` (`CloseAudioChannel()` o al reasignarlo en
`OpenAudioChannel()`), con la misma espera en `EspTcp`/`EspSsl`.

## 4. Consecuencias

- Uso tras liberar: corrupción de heap, panic o comportamiento indefinido en la tarea receptora y
  en los callbacks del protocolo y de la aplicación.
- Llamadas a `on_incoming_audio_` desde dos tareas a la vez.
- Bloqueo de `main` hasta 10 s (UI, estados, uplink).
- En el diagnóstico de turno: dos productores del anillo `rx`; con P2 no hay carrera en el
  diagnóstico y los bins se marcan como sospechosos (`c`, métricas −1, `rxsw=`), pero la
  heurística de 1 s no garantiza detectar todos los casos.

## 5. Indicadores disponibles sin cambiar el transporte

- Log del componente: «Failed to wait for receive task exit» (TAG `EspUdp`/`EspTcp`/`EspSsl`).
- Con `CONFIG_SPUC_TURN_DIAG`: `td-hwm … n=` ≥ 2 (dos `udp_receive` vivas en la misma
  instantánea) y `rxsw=cambios/solapes` con solapes > 0.

## 6. Alternativas de corrección (no implementadas)

| Alternativa | Efecto | Coste / riesgo |
|---|---|---|
| A. Esperar sin límite (`portMAX_DELAY`) | elimina el uso tras liberar | convierte el fallo en un bloqueo de `main`; exige demostrar que el callback nunca se bloquea |
| B. Estado compartido con la tarea (bloque de control con recuento de referencias, liberado por el último de los dos; la tarea comprueba un indicador atómico de cierre antes de cada callback) | elimina el uso tras liberar y las llamadas tardías | cambio en el componente gestionado (parche o bifurcación); diseño y pruebas de concurrencia |
| C. Si la espera se agota, no liberar (fuga intencionada del objeto y del grupo) y desactivar el callback | evita el uso tras liberar a cambio de memoria | fuga acotada por incidente; la tarea puede seguir llamando al callback si no se desactiva de forma atómica |
| D. Desacoplar el callback: el protocolo registra un callback que comprueba una generación atómica propia antes de entrar en la aplicación | reduce las llamadas tardías al protocolo/aplicación | no evita el acceso al objeto `EspUdp` liberado |
| E. Detectar la autodestrucción (llamada desde la propia tarea receptora) y no esperar | evita los 10 s en ese caso | solo cubre la situación 3 |

Recomendación preliminar (sin decidir): B, o C + D como medida de contención, tras reproducir el
agotamiento de la espera en un ensayo controlado. Cualquier cambio afecta a `managed_components/`
y al contrato de `Protocol`, y requiere verificar MQTT/UDP y WebSocket.
