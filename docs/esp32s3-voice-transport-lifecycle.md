# SPuC Voice — Ciclo de vida del receptor UDP y del protocolo MQTT (prototipo v2, no integrado)

**Estado.** Prototipo offline en la rama `dev/spuc-transport-lifecycle` (worktree
`.worktrees/transport-lifecycle`, desde `699c1280`), sin commit, sin integrar y sin instalar.
Corrige la incidencia `docs/esp32s3-voice-transport-teardown-incident.md` para el transporte
MQTT/UDP (`EspUdp` + `MqttProtocol`, el activo en el equipo). `EspTcp`/`EspSsl` (WebSocket)
comparten el defecto y **no** se corrigen aquí (análisis en §7).

v2 respecto a v1: el `abort()` deja de ser el cierre normal cuando un callback sigue en curso
(ahora solo queda para una sección bloqueada dentro de la compuerta, nivel interbloqueo); recursos
acotados (`ESP_UDP_MAX_RECEIVERS`); avisos de modificación Apache-2.0; contrato de turn-diag con
cambios autorizados explícitos.

## 1. Propiedad e invariantes

### 1.1 Objetos y dueños

| Objeto | Dueños | Se libera | Lo usa la tarea `udp_receive` |
|---|---|---|---|
| `MqttProtocol` | `Application::protocol_` (`unique_ptr`) | `ResetProtocol()`/`Reboot()` en `main` | solo dentro de la compuerta (`ReceiveGate::Entry`) |
| `ReceiveGate<MqttProtocol>` | `shared_ptr`: el protocolo y cada callback | con el último | sí (contadores atómicos) |
| `EspUdp` | `shared_ptr<Udp>`: `udp_`, `SendAudio()` (temporal), `retired_udp_` | con el último, siempre en `main` | **no** (al retirarlo se vacía su `message_callback_`; la tarea usa su propia copia) |
| `EspUdp::Receiver` (fd, callback, banderas) | `shared_ptr`: `EspUdp::receiver_` y la tarea | con el último; `~Receiver` cierra el fd | sí |
| Cierre del callback (`rx`, `generation`, `probe`) | dentro de `Receiver::callback` | con el `Receiver` | sí |
| `ProbeChannel` (sonda, clave PSA) | `shared_ptr`: protocolo, cierre del callback | con el último | sí |
| sumidero `on_incoming_audio_` | copia por paquete dentro de la compuerta | al terminar la entrega | sí, fuera de la compuerta |
| `Application` (capturado por el sumidero) | estático | nunca | sí |

### 1.2 Invariantes

| Invariante | Cómo se cumple |
|---|---|
| I1. Lo que usa la tarea vive mientras ella viva | `Receiver` compartido con la tarea; el cierre del callback solo captura objetos compartidos o estáticos |
| I2. El fd se cierra una vez, cuando nadie puede usarlo | solo `~Receiver` llama a `close()` |
| I3. Ningún callback empieza tras `Disconnect()` | Dekker `running`/`in_callback` (seq_cst) |
| I4. Ninguna sección de protocolo empieza tras cerrar la compuerta, y las empezadas han terminado cuando `Close()` devuelve `true` | Dekker `active_`/`closed_` (seq_cst); el `fetch_sub` de salida sincroniza con la carga de `Close()` |
| I5. `MqttProtocol` no se libera con una sección dentro | el destructor cierra la compuerta antes de tocar nada; si vence la espera, `abort()` (único caso) |
| I6. Nunca hay callbacks de dos generaciones a la vez | `OpenAudioChannel()` no abre si un socket retirado no está en reposo |
| I7. Recursos acotados | ≤ `ESP_UDP_MAX_RECEIVERS` (3) receptores vivos en el proceso; `retired_udp_` ≤ 1 |
| I8. Esperas de `main` acotadas | compuerta ≤ 2 s, `Disconnect()` ≤ 1 s, `Connect()` ≤ 300 ms adicionales |

Demostración de I3 e I4: el mismo argumento (orden total seq_cst S). Para I4, con
`Entry`: E1 `active_++`, E2 lectura de `closed_`; `Close()`: C1 `closed_ = true`, C2 lectura de
`active_`. Si C2 lee 0 y una entrada no ha salido, E1 sigue a C2 en S, por lo que E2 sigue a C1 y
lee `true`: la entrada se rechaza sin tocar el propietario. Una entrada que sale (`fetch_sub`,
release) antes de que C2 lea 0 (acquire) hace que todos sus accesos al protocolo ocurran antes del
retorno de `Close()`. En el ELF, las cargas y almacenamientos van entre `memw` y
`fetch_add/sub` se compila como llamada a `__atomic_fetch_add_4`/`__atomic_fetch_sub_4`
(libatomic de ESP-IDF, sección crítica; lo mismo que ya usan los recuentos de `shared_ptr`): dos
llamadas por paquete recibido.

### 1.3 Ciclo de vida

```
OpenAudioChannel (main)
  ReleaseUdp(anterior)  → Disconnect (≤1 s) → retired_udp_ si sigue en un callback
  RetiredUdpQuiesced()? no → "udp receiver busy", false (sin crear socket)
  CreateUdp, OnMessage([rx, generation, probe]) , Connect (≤300 ms si hay 3 receptores vivos)
callback (udp_receive)
  Entry(rx): owner? no → return
  HandleUdpMessage(generation, probe, data)  (generación, secuencia, descifrado, PONG)
  sink = owner->on_incoming_audio_            (copia)
  ~Entry
  sink(packet)                                (fuera de la compuerta)
CloseAudioChannel (main): ++generation; ReleaseUdp
~MqttProtocol (main)
  alive_ = false; timers
  rx_gate_->Close(2000 ms)? no → ESP_LOGE + abort()
  ReleaseUdp(udp_); mqtt_.reset(); clave AES; event group; miembros (retired_udp_)
tarea udp_receive: sale ≤100 ms tras running=false (o al volver del sumidero) y suelta Receiver
```

## 2. EspUdp

- `Receiver` compartido por `EspUdp::receiver_` y la tarea (referencia entregada por el argumento
  de `xTaskCreate`); `stopping_` (`weak_ptr`) guarda receptores parados con un callback en curso y
  se poda en cada `Connect`/`Disconnect`.
- La tarea ve la parada por `SO_RCVTIMEO = ESP_UDP_RECEIVE_POLL_MS = 100 ms`; nadie cierra el fd
  para despertarla.
- `Disconnect()`: `running = false`; si no es la propia tarea, espera ≤ `ESP_UDP_CALLBACK_WAIT_MS`
  (1 s) a un callback **ya en curso**; nunca espera a la tarea. Si vence: contador
  `stop_timeouts`, el receptor pasa a `stopping_` y no se libera nada.
- `CallbacksQuiesced()` (virtual nuevo en `Udp`, por defecto `true`).
- **Cota de recursos** (v2): `ESP_UDP_MAX_RECEIVERS = 3` receptores vivos en el proceso (cada uno
  = un socket + una tarea de 3 072 B), incluidos los parados que no han terminado. `Connect()`
  comprueba la cota **antes** de crear el socket; espera ≤ `ESP_UDP_CONNECT_WAIT_MS` (300 ms) a que
  terminen y, si no, falla con `ENFILE` (contador `refused`). `EspUdp::GetStats()`: `live`,
  `peak`, `stop_timeouts`, `refused` (diagnóstico de receptores retirados; sin lectura en `main/`
  todavía).

## 3. MqttProtocol: compuerta de recepción

`main/protocols/receive_gate.h` (`ReceiveGate<Owner>`, plantilla sin dependencias del protocolo):
`Entry` RAII (`owner()` no nulo solo si la compuerta estaba abierta) y `Close(wait_ms)`
(idempotente, solo desde el propietario y nunca desde dentro de una `Entry`).

- El callback UDP captura `rx = rx_gate_`, `generation` y `probe`; **no captura `this`**.
- `HandleUdpMessage()` (miembro nuevo) contiene, sin cambios, el cuerpo anterior del callback
  hasta construir el paquete (incluidos PONG, generación, secuencia, descifrado, 2K.2) y lo devuelve.
- El sumidero se copia dentro de la compuerta (se mantiene la semántica «se usa el sumidero
  vigente», que `test_udp_probe` comprueba) y se llama fuera: un sumidero lento o bloqueado no
  retiene al destructor; su copia mantiene vivo lo que capturó (hoy, `Application`).
- `~MqttProtocol` cierra la compuerta en primer lugar. Las secciones solo toman
  `channel_mutex_`/`crypto_mutex_` (que el destructor no retiene durante `Close()`), registran y
  verifican/descifran: duran ms. Vencer 2 s implica interbloqueo o inanición de una tarea de
  prioridad 1 durante 2 s; ahí, y solo ahí, se mantiene `abort()`.
- `retired_udp_` y la negativa a abrir se mantienen (I6). Tamaño ≤ 1: solo se añade al liberar
  `udp_`, que solo existe si la apertura vio `retired_udp_` vacío.

### 3.1 Alternativas para eliminar el `abort()`

| Alternativa | UAF | `abort()` | Espera de `main` | Coste / bloqueo |
|---|---|---|---|---|
| v1: `abort()` si un socket retirado no está en reposo | no | **en cualquier callback lento** (sumidero incluido) | 0 | reinicio como cierre normal |
| (1) Contexto compartido = **compuerta** (elegida) | no | solo sección > 2 s dentro de la compuerta | ≤ 2 s + ≤ 1 s | +1 archivo, refactor local de una lambda |
| (2) Separar estado de recepción (S): secuencia, clave AES, sonda, 2K.2 en un objeto compartido | no | ninguno | 0 | refactor grande: propiedad de la clave PSA (destruida en otra tarea), `ParseServerHello`/`SendAudio` comparten la clave, reescritura del arnés de `test_udp_probe` |
| (3) Solo invalidar entregas nuevas (generación/compuerta sin espera) | **sí** (la sección en curso) | — | 0 | insuficiente sola; forma parte de (1) |
| (4) Dejar terminar las ya iniciadas sin cota | no | no | **ilimitada** | viola I8 |
| (5) Destrucción en dos fases desde `Application` (protocolo retirado hasta reposo) | no | ninguno | 0 | toca `application.cc`, cuyo contrato de identidad (`test_shadow_gate`) no está autorizado cambiar |
| Fuga deliberada del protocolo | no | no | 0 | imposible sin (5): `delete` ya está en curso cuando corre el destructor |

Respuestas a A: (1) sí, compuerta compartida; (2) evaluada, recomendable a futuro si se quiere
`abort()` cero; (3) sí (bandera `closed_` + `running`); (4) sí, el sumidero termina con sus
propias capturas, y las secciones con espera acotada; (5) tarea retrasada indefinidamente
**fuera** de la compuerta (en `recv()`, en el sumidero o sin planificar antes de `Entry`):
destrucción segura y sin espera; **dentro**: `abort()` tras 2 s.

## 4. Recursos (B)

| Pregunta | Respuesta (comprobada en host salvo indicación) |
|---|---|
| Máximo de receptores/sockets simultáneos | 3 en el proceso (`live`, incluye parados); `LWIP_MAX_SOCKETS = 10` |
| Reapertura repetida con callback pendiente | `OpenAudioChannel` rechaza sin crear socket: 20 intentos → `retired = 1`, `live = 1`, 1 socket |
| Agotamiento | `Connect` falla en ≤ 300 ms con `ENFILE`; 5 rechazos en 165 ms de prueba (escala 1/10); sin crear socket ni tarea |
| Recuperación tras terminar tarde | al volver los callbacks, `live → 0` y la siguiente conexión funciona |
| Fugas en caminos normales | 100 ciclos abrir/entregar/cerrar (con cierres repetidos y reaperturas sin cierre): 0 sockets, 0 tareas, `live = 0`, LeakSanitizer limpio |
| Pico en reaperturas rápidas | `peak = 3` (tareas antiguas en su sondeo de 100 ms), `refused = 0` |
| Diagnóstico | `EspUdp::GetStats()` y `ESP_LOGE` en espera vencida / rechazo; no se publica en 2K.2 (no autorizado ampliar diagnósticos) |
| Callback que no vuelve nunca | su tarea, socket y `Receiver` quedan vivos (ocupan 1 de 3); no hay UAF ni crecimiento |
| `retired_udp_` tras terminar la tarea | conserva como mucho un `EspUdp` vacío (sin socket, tarea, `Receiver` ni callback: la compuerta solo la referencia el protocolo) hasta la siguiente apertura o la destrucción |
| Cierres concurrentes con tareas pendientes | 3 receptores bloqueados sin dueño terminan mientras `main` reconecta: un muestreador ve `live` ≤ 3 en todo momento; 3 rechazos y 37 conexiones |

## 5. Integración del componente (C)

| Punto | Resultado |
|---|---|
| Mecanismo | `override_path: ../third_party/esp-ml307` con `version: 3.8.2` (provisional) |
| Licencia | Apache-2.0, `LICENSE` intacto; sin `NOTICE` en origen; los 3 archivos modificados llevan aviso §4(b); `VENDORED.md` documenta procedencia (registro 3.8.2, commit `dea62517…`) y lista exacta de modificados (test) |
| Integridad | 64 archivos con el hash de `UPSTREAM_CHECKSUMS.json` salvo los 3 modificados; ningún archivo añadido salvo `VENDORED.md` y `UPSTREAM_CHECKSUMS.json` (test) |
| Tests propios del componente | `tests/run_host_tests.py` pasa sobre la copia modificada |
| Nombre y versión | objetivo CMake `esp-ml307` (antes `78__esp-ml307`), sin referencias en el proyecto; el gestor ignora la versión con `override_path` |
| Lock | `dependencies.lock` (ignorado por git): `78/esp-ml307` con `source: {type: local, path: third_party/esp-ml307}`; `build_variant.py` parte del lock de release `docs/esp32s3-voice-v1.0/dependencies.lock`, que hay que regenerar al integrar |
| Compilación limpia | copia sin `build/`, `managed_components/`, `dependencies.lock` ni `sdkconfig`: descarga del registro, `esp-ml307` desde `third_party`, 0 avisos de compilador; imagen igual a la del worktree salvo descriptor (fecha, SHA del ELF) y hash final; `.flash.text` idéntico |
| CI | `scripts/build.py --select-changed` trata `third_party/` como ruta común (test); Docker copia `third_party/` (no está en `.dockerignore`). No ejecutado en GitHub Actions |
| Pendiente de decisión | aprobar `third_party/`, congelación en 3.8.2, otras placas con `esp-ml307` (ML307/EC801E) solo auditadas por compilación del SPuC |

## 6. Cambios de comportamiento y coste

- `Disconnect()` deja de cerrar el fd y de esperar a la tarea (antes 1–26 ms medidos con `udpc`).
- Sondeo de `recv()` cada 100 ms (10 despertares/s por canal, antes 1/s).
- `Udp::connected()` ya no pasa a `false` si falla `recv()`; `Send()` lo comprueba con `failed`.
- El sumidero se copia por paquete (`std::function` con `[this]`: almacenamiento local, sin heap).
- Pila `udp_receive` (3 072 B), marcos por `entry` del ELF: camino de descifrado/log
  336 → 480 B (+144: `ReceiveTaskEntry` 48 + `_M_invoke` 96 + `HandleUdpMessage` 112 frente al
  cuerpo anterior de 112); camino del sumidero +32 B. Marca de agua real **no medida**.
- Imagen (configuración A del shadow-gate): 2 652 160 → 2 655 072 B (+2 912; v1 +1 856).
- Objetos frente a la base sin corrección: en `main` solo `mqtt_protocol.cc.obj` y
  `application.cc.obj` (`make_unique<MqttProtocol>`, por los miembros nuevos); en el componente,
  `esp_udp.cc.obj` y los que usan la vtable de `Udp` (`ml307_udp`, `ec801e_udp`, fábricas de
  módem). `esp_tcp`, `esp_ssl`, `web_socket`: idénticos.

## 7. WebSocket (D): análisis, sin parche

Mismo defecto en `EspTcp`/`EspSsl` 3.8.2: join de 10 s, después `close(fd)` y
`vEventGroupDelete()` con la tarea viva → UAF (escenario `tcp_blocked_callback`, ambas
compilaciones).

| Pieza | Reutilizable de UDP | Específico TCP/SSL |
|---|---|---|
| Estado compartido con la tarea (`Receiver`), fd cerrado solo por el último | sí | TLS: el contexto `esp_tls`/mbedTLS también debe pertenecer al estado compartido y liberarse con el último |
| Parada por bandera + Dekker + espera acotada | sí | el `recv()` de TLS no respeta `SO_RCVTIMEO` igual (registros parciales); `shutdown()` despierta el `recv()` sin liberar el número |
| Cota de receptores | sí (misma forma) | una conexión por protocolo; poco crítica |
| `disconnect_callback_` | — | se invoca desde la tarea **y** desde `Disconnect()`: hay que fijar quién lo llama una sola vez |
| Escritura | — | `Send()` de flujo puede bloquear; con fd compartido no debe cerrarse bajo un `send()` |
| Capa `WebSocket` (componente) | — | sus callbacks capturan `this` del `WebSocket`; necesita su propia compuerta o propiedad compartida |
| `WebsocketProtocol` (`main`) | la compuerta `ReceiveGate` es reutilizable tal cual | sus lambdas capturan `this`; el sumidero igual que MQTT |

Recomendación: parche separado, después de integrar UDP, con su propio modelo de host
(el andamiaje `fake_net` ya cubre TCP) y revisión de la ruta TLS.

## 8. Pruebas (E)

- `scripts/tests/test_transport_lifecycle.py`: fuentes de producción `esp_udp.cc`/`esp_tcp.cc`
  compiladas en host con sockets falsos (semántica relevante de lwIP) y stubs de FreeRTOS (escala
  1/10); un modelo de protocolo con la `ReceiveGate` real. ASan+UBSan y TSan.
- `test_udp_probe`: el arnés compila el callback y `HandleUdpMessage` reales contra el protocolo
  falso; nueva aserción: con la compuerta cerrada un paquete válido no llega ni al estado ni al
  sumidero (detecta el mutante «sin comprobar `closed_`»).
- `test_turn_diag`: el contrato «sin la bandera, idéntico a la base `79225b98`» admite solo
  cambios listados en `scripts/tests/fixtures/authorized_base_changes.json`, cada uno fijado al
  sha256 exacto de su diff unificado frente a la base, con test propietario y documento; además,
  los bloques `CONFIG_SPUC_TURN_DIAG` deben ser idénticos a `699c1280`. Detecta: línea extra,
  cambio en otro archivo, entrada obsoleta, test propietario inexistente, base distinta, bloque
  turn-diag alterado.

| Escenario | Original 3.8.2 | Corregido v2 |
|---|---|---|
| Cierre normal / timeout en `recv()` | ok | ok |
| Espera agotada (callback bloqueado) | **UAF** | ok (`Disconnect` acotado, fd vivo hasta el fin) |
| Callback bloqueado → reposo | — | ok |
| Reapertura inmediata / dos generaciones | ok | ok, 0 callbacks tardíos |
| fd reutilizado (con datos / sin timeout) | **robo** / **UAF** | ok / ok |
| Protocolo destruido en reposo | ok | ok |
| Protocolo destruido con el sumidero bloqueado | **UAF** | **ok, sin abort** (destructor 110 ms de prueba ≈ 1,1 s reales, por `Disconnect`) |
| Protocolo destruido con sección breve dentro | — | ok (espera y termina) |
| Protocolo destruido con sección > espera | — | parada controlada (`abort`) |
| Reapertura repetida con callback pendiente | — | rechazada, sin crecimiento; abre al terminar |
| 100 ciclos / reaperturas rápidas / agotamiento / cierres concurrentes | — | ok (§4) |
| `EspTcp` cierre normal / callback bloqueado | ok / **UAF** | ok / **UAF** (no corregido) |

Repetición ×5 de cada escenario en ASan+UBSan, TSan y original: 0 discrepancias, 0 avisos TSan.

## 9. Riesgos

Eliminados (respecto al original): UAF de `EspUdp` tras el join de 10 s; robo/UAF por
reutilización del fd; UAF de `MqttProtocol` bajo un callback; (respecto a v1) reinicio por un
sumidero lento en el destructor; crecimiento ilimitado de sockets/tareas.

Restantes:
- `abort()` si una sección de protocolo pasa > 2 s dentro de la compuerta (interbloqueo/inanición).
- Destructor de `MqttProtocol` puede bloquear `main` hasta ~3 s (2 + 1) en el peor caso.
- Callback que no vuelve nunca: ocupa un receptor indefinidamente; con 3 así, no hay audio UDP
  hasta reiniciar (falla de forma visible, sin UAF).
- `+144 B` de pila en `udp_receive` sin marca de agua medida en el equipo.
- WebSocket sin corregir; `Ml307Udp`/`Ec801EUdp` no auditados (valor por defecto de
  `CallbacksQuiesced()`; la compuerta sí protege el protocolo con cualquier `Udp`).
- Precondición de un único contexto para `Connect`/`Disconnect`/`Send`/destructor (hoy `main`).
- El modelo de host no ejecuta lwIP ni FreeRTOS reales; temporización, prioridad 1, heap y pila
  solo se validan en el equipo.
- Gobernanza: `third_party/`, congelación en 3.8.2, regenerar el lock de release, huella fija del
  diff autorizado (cada cambio futuro de `mqtt_protocol.cc` exige actualizarla tras revisión).

## 10. Recomendación antes del commit

1. Revisar y aprobar el diff (`HandleUdpMessage` es el cuerpo anterior de la lambda movido sin
   cambios salvo `return;` → `return nullptr;`, la llamada final al sumidero → `return packet;` y
   un reajuste de línea de clang-format; comprobado mecánicamente).
2. Decidir `third_party/` + `override_path` frente a una bifurcación git o una contribución.
3. Validación en el equipo (no hecha): apertura/cierre repetidos, interrupción, reconexión de
   Wi-Fi, `ResetProtocol()`, sonda UDP, marca de agua de `udp_receive`, `GetStats()` tras una
   sesión larga, 2K.2 sin cambios en `udpc`.
4. Commit separado de turn-diag; WebSocket en un cambio posterior.
