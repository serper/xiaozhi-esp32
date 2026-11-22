# Fase 2J.1 — entrada a la configuración Wi-Fi sin carrera con el cierre del protocolo

## Resultado

Variante nueva `spuc-s3-n16r8-dualmic-st7789-wifi-boot-2j1`: la 2J (B + BOOT 5 s) más `CONFIG_SPUC_BOOT_WIFI_CONFIG_SYNC_CLOSE=y`. El segundo fijo de `EnterWifiConfigMode()` desaparece de esta ruta: el portal sólo se abre tras confirmaciones verificables de la tarea principal. La 2J sigue disponible y reproducible en su propia entrada de `config.json`.

Trabajo offline: sin acceso al ESP32-S3, UART, Wi-Fi física ni NVS; sin flasheo, push ni merge. G-O, 2I, 2J y Waveshare, intactos. **No instalada, sin validar en hardware.** La instalación requiere autorización expresa independiente.

| Artefacto | Valor |
| --- | --- |
| Aplicación | `tmp/phase2j1-evidence/artifacts/build/xiaozhi.bin`, 2.613.008 B (0x27df10; 37 % libre en `ota_0`) |
| **SHA-256** | `fa2d63f9df38361913ea3a052a52b8f1b106b025da00feb386a7e3b948dbe3ac` |
| `sdkconfig` efectivo | `8970c3424a7d6dceb9410e6c9d9bb75eec7517f6b4ca8ac9b195bd4747505b82` (frente a 2J: sólo `SYNC_CLOSE=y`; frente a B: las claves de 2J + `SYNC_CLOSE`) |
| Bootloader, tabla, assets, otadata | idénticos byte a byte a B/2I/2J. Instalar sólo la aplicación en `0x20000` |
| SKU anunciado | `spuc-s3-n16r8-dualmic-st7789` (el de B); LCD normal (`LCD_SUPPRESS_REFRESH` desactivado) |
| Build | ESP-IDF 6.0.3, 0 avisos; helper `tmp/phase2j1-evidence/build_s3.py` (no usar el sufijo de variante) |
| Índice | `tmp/phase2j1-evidence/artifacts/sha256.json` (14 archivos) |

## 1. Defecto corregido

En 2J, `EnterWifiConfigMode()` creaba `wifi_cfg_delay` (1 s) mientras la tarea principal ejecutaba `ResetProtocol()`, cuyo `protocol_.reset()` espera la parada del cliente MQTT (hasta ≈1 s de sondeo). Con un cierre lento: `StopStation()` publicaba la desconexión antes de que la tarea principal aplicara el paso a Idle, y `HandleNetworkDisconnectedEvent` (que se atiende antes que las tareas programadas) llamaba a `protocol_->CloseAudioChannel()` con `protocol_` nulo; además, `SetDeviceState(WifiConfiguring)` era rechazado desde Speaking/Listening y el portal quedaba abierto con el estado equivocado. Las pruebas de simulación reproducen ambas cosas con el flujo antiguo (control negativo).

## 2. Diseño

```
BOOT 5 s ─ esp_timer (20 ms: GPIO, antirrebote, Schedule; nunca bloquea) ─▶ tarea principal
 PortalEntry::Request ── Decide(estado)  (Busy/OTA/Activating/ya en portal → se ignora)
  1. CloseAudioSessionThen : [stop notificación] [cierra el canal]  → tarea de verificación en cola
        verificación: Idle ✔ | canal cerrado pero estado atrasado → Idle (aviso) | abierto/otro → FALLO
  2. ReleaseProtocolThen   : sólo en Idle/Starting y sin canal; destruye el protocolo → verificación
        verificación: protocolo ausente ✔ | estado cambió (wake word…) o canal reabierto → CANCELA
  3. BeginPortal (tarea prio 2): SetDeviceState(WifiConfiguring) ─▶ StopStation ─▶ StartWifiConfigMode
        resultado devuelto a la tarea principal  → arma el timeout de 600 s
```

- Cada paso se encola con `Schedule()`; la verificación se encola después de las tareas que el propio cierre dejó (FIFO), así que observa su efecto sin esperar tiempo alguno. No hay `vTaskDelay`, semáforos ni esperas en la ruta (las pruebas lo comprueban por código).
- La tarea principal no espera a nadie: destruir el protocolo bloquea sólo mientras se detiene MQTT, que no necesita a la tarea principal; el siguiente paso ya no depende de cuánto tarde.
- **Cancelación segura.** Si el cierre de sesión falla o la sesión se reinicia, no se destruye nada: protocolo, audio, estación y NVS quedan como estaban, se registra el motivo por UART y se admite otra pulsación pasados 10 s. Si el protocolo ya se liberó y el estado rechaza `WifiConfiguring` (caso teórico), se reinicia el equipo con `Application::Reboot()`; la NVS se conserva.
- **Desconexión.** `session_close::OnNetworkDisconnected(estado, hay_protocolo)`: con protocolo cierra el canal como antes; sin protocolo en un estado de sesión **registra un aviso y devuelve a Idle**, nunca desreferencia. Cualquier otro estado, sin cambios (no se oculta ningún otro error).
- **Timeout de 600 s** (desde que el portal está abierto): `StopConfigAp()` → `TryWifiConnect()` con las redes guardadas → `WifiConfiguring → Activating` → el protocolo se vuelve a crear → Idle. No escribe credenciales.
- Credenciales, activación y OTA: ninguna ruta nueva usa `SsidManager`, `nvs_*` ni borrados (comprobación por código).

## 3. Cambios y su alcance

| Archivo | Tipo | Alcance |
| --- | --- | --- |
| `main/session_close.h` (nuevo) | **común** | Lógica pura y plantillas `CloseSession`/`ReleaseProtocol`, sin dependencia de ESP-IDF |
| `main/application.h/.cc` | **común** | `CloseAudioSessionThen`, `ReleaseProtocolThen` (aditivos, sin llamadores en otras placas); `HandleNetworkDisconnectedEvent` con protección; protección con aviso en `BeginWakeWordInvoke`, `ContinueOpenAudioChannel`, `ContinueWakeWordInvoke` y `StartListeningAudio` |
| `main/boards/common/*` | sin cambios | `EnterWifiConfigMode()`, `ResetProtocol()` y las placas con botón mantienen el flujo previo |
| Kconfig, `config.json`, placa SPuC | placa | Opción `SYNC_CLOSE` (default n) y entrada 2J.1 |
| `boot_wifi_config_*.h`, `spuc_s3_board.cc` | placa | `PortalEntry`, `ClosePortalOnTimeout`, `BeginPortal` |
| Pruebas | | `test_spuc_boot_wifi_sync.py` (19 nuevas); `test_spuc_dualmic.py` (lista de variantes) |

Efecto en otras placas: las nuevas comprobaciones sólo se activan cuando `protocol_` es nulo en un contexto que antes desreferenciaba un puntero nulo (comportamiento indefinido). Con protocolo presente, la ejecución es idéntica.

**Regresiones C3/P4** (copias privadas incrementales; el flasheo sugerido por IDF no se ejecutó):

| Objetivo | Hash antes (2I/2J) | Reproducido con las fuentes anteriores | Hash con 2J.1 | Diferencias de símbolos |
| --- | --- | --- | --- | --- |
| C3 (xmini) | `7a49fdea…` | **sí** | `292b5b7b…` | 0 añadidos, 0 eliminados, 5 funciones de `Application` modificadas (+42 a +62 B) |
| P4 (function EV) | `f37251b5…` | **sí** | `3da89e3e…` | 0 añadidos, 0 eliminados, las mismas 5 funciones (+46 a +60 B) y `LcdDisplay::SetPreviewImage` (+4 B, relajación de saltos por el cambio de disposición) |

`iram0.text`, `dram0.data` y `dram0.bss` son idénticos antes y después en ambos. Los hashes cambian, como se esperaba, por tocar un archivo común; la reconstrucción restaurada reproduce el nuevo hash. Detalle en `tmp/phase2j1-evidence/symbol-diff-c3-p4.txt`.

**S3 frente a B**: +47 símbolos (3.710 B), 0 eliminados; `iram0.text`, `dram0.data` y `dram0.bss` idénticos; `flash.text` +4.248 B y `flash.rodata` +2.128 B. Tres funciones sin relación con el botón (`ReadVisionConfig`, `McpServer::ParseCapabilities` y un manejador `std::function` de MCP) cambian en 4–12 B sin que sus fuentes hayan cambiado: relajación de llamadas de Xtensa por el desplazamiento de la disposición. `ResetProtocol()` deja de enlazarse en esta variante (nadie la llama).

## 4. Pruebas

| Comprobación | Resultado |
| --- | --- |
| Suite completa del repositorio | **262 pruebas, OK, 5 omisiones** (las 5 de 2I: cJSON/OpenSSL/numpy); +19 respecto a 2J (243) |
| Simulación con el código real de `session_close.h`, `boot_wifi_config_model.h` y `DeviceStateMachine` | 10 escenarios (abajo), compilados con `-Wall -Wextra -Werror` |
| Auditoría de `protocol_` en `application.cc` | Toda función con `protocol_->` tiene una comprobación previa de nulo. Aplicada a las fuentes anteriores marca justo las 5 funciones corregidas; con las nuevas, ninguna |
| Contrato sin esperas | Sin `vTaskDelay`/semáforos/esperas en `session_close.h`, el modelo, la rama síncrona del pegamento ni `BeginPortal`; el callback de `esp_timer` sólo muestrea, antirrebota y programa; la rama síncrona no llama a `EnterWifiConfigMode` |
| Sin datos | Ninguna ruta nueva usa NVS/credenciales; `BeginPortal` cambia el estado **antes** de parar la estación |

Escenarios simulados (orden de eventos de `Application::Run`: red antes que tareas, lotes FIFO):

1. Cierre inmediato desde Idle, Listening y Speaking: portal tras el cierre del canal y la destrucción del protocolo.
2. Cierre MQTT lento (200 ms a 12 s, incluido 999/1000/1500 ms): siempre portal con estado correcto y `uaf = 0`.
3. Desconexión de red durante `ResetProtocol` y antes de procesar la petición: sin desreferencia; matriz completa estado × protocolo del manejador.
4. Pulsaciones repetidas: una sola secuencia (`IgnoredBusy`), nada más con el portal abierto; temporización y antirrebote de la 2J.
5. Speaking, Listening, Notifying y Starting.
6. OTA/Upgrading, Activating, Connecting, WifiConfiguring, AudioTesting: se ignoran sin tocar protocolo ni estación.
7. Cancelación: cierre atascado (nada destruido, nada escrito, reintento posible), sesión nueva entre cierre y liberación (wake word, canal reabierto) y portal rechazado tras liberar (reinicio, NVS intacta).
8. Timeout: a 600 s vuelve a la red guardada, recrea el protocolo y regresa a Idle; si el usuario salió antes, el timeout no hace nada; nueva petición posterior, correcta.
9. Control negativo: el flujo antiguo reproduce `uaf ≥ 1` con cierre de 1,5 s; proteger sólo el manejador evita el crash pero deja el portal sin estado, por lo que hacen falta las dos correcciones.
10. Tablas de verificación de cierre y de liberación.

## 5. Límites y pendiente (hardware)

- Las pruebas simulan el bucle principal, MQTT y las tareas Wi-Fi; no hay medición real. Pendiente en hardware: Speaking/Listening/música repetido con UART abierto, un cierre MQTT lento forzado (red degradada), OTA durante la pulsación, y el cierre a 600 s.
- Entre el cierre de la sesión y la liberación del protocolo hay un instante en Idle con protocolo vivo: si en ese instante empieza una sesión (wake word), la petición se cancela y hay que repetirla.
- Destruir el protocolo sigue bloqueando la tarea principal mientras se detiene MQTT (≈0,2–1 s); ya no es peligroso porque nada depende de ese tiempo.
- `protocol_` no es atómico y `ActivationTask` lo asigna desde otra tarea tras reconectar: preexistente, fuera de alcance; la auditoría cubre el código de la tarea principal.
- El reinicio de recuperación (portal rechazado tras liberar) es teórico: el estado Idle admite `WifiConfiguring`.

Orden de prueba sugerido tras autorizar: Idle → corta → Speaking breve ×10 → música ×5 → Listening → OTA/Activating (se ignora) → cierre a 600 s. Detener y notificar ante excepción, `Protocol not initialized`, `portal NOT opened` repetido o portal sin aviso en pantalla.

Evidencias privadas (ignoradas por Git): `tmp/phase2j1-evidence/` con helper, opciones, logs S3/C3/P4, reproducción de las bases C3/P4, suite completa, comparaciones de símbolos, artefactos, lista de archivos cambiados frente a 2I y `finalize.py` (verifica G-O, 2I, 2J, B/2C/2F y Waveshare).
