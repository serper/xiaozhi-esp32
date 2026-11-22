# Fase 2J — BOOT largo para entrar en la configuración Wi-Fi

## Resultado

Variante nueva `spuc-s3-n16r8-dualmic-st7789-wifi-boot`: perfil B (TX_TRACE activo, LCD normal) más `CONFIG_SPUC_BOOT_WIFI_CONFIG=y`. Mantener BOOT (GPIO0) **5 s** llama al procedimiento existente `WifiBoard::EnterWifiConfigMode()`. Las pulsaciones cortas se ignoran. No se borra ninguna credencial ni NVS: el mecanismo existente no lo exige, así que no hubo que detener la implementación.

Trabajo offline: sin acceso al ESP32-S3, UART, flasheo, NVS físico ni cambios de red. No se tocaron G-O, 2I ni Waveshare. Sin push ni merge. **No instalada, sin validar en hardware.**

| Artefacto | Valor |
| --- | --- |
| Aplicación | `tmp/phase2j-evidence/artifacts/build/xiaozhi.bin`, 2.609.520 B (0x27d170; 37 % libre en `ota_0`) |
| **SHA-256** | `92e53de14ba24dc502dd525844c193f06351a67fc0f6905c595a8b17de39a80a` |
| `sdkconfig` efectivo | `c960e821e33ab34796b77cca6c538246968791c9ce4460cc0f6bac66b8b7a801` |
| ELF / mapa | `50275361…3609` / `0b09c785…a30` (índice completo en `artifacts/sha256.json`, 14 archivos) |
| Bootloader, tabla, assets, otadata | **idénticos byte a byte a 2I/B** (`de7f693f…`, `4811619c…`, `9b702a0e…`, `7d2c7ac4…`). Instalar sólo la aplicación en `0x20000` |
| SKU anunciado | `spuc-s3-n16r8-dualmic-st7789` (el de B; activación y OTA sin cambios). Construir con `tmp/phase2j-evidence/build_s3.py`, no con el sufijo |
| Build | ESP-IDF 6.0.3, 0 avisos del compilador; log `build-s3-final.log` |

## 1. Investigación

1. **GPIO.** BOOT = GPIO0 por convención de módulo S3/devkit (107 placas del repositorio usan `BOOT_BUTTON_GPIO = GPIO_NUM_0`). Es pin de arranque: libre tras el inicio, con pull-up interno añadido. Ninguna función de esta placa lo usa: pines en `config.h` 7–10, 12–18; el flash/PSRAM octal usa 26–37; consola UART0/USB-JTAG; ningún `GPIO_NUM_0` en el código de la placa; `sdkconfig` sin símbolos GPIO=0. **El cableado real del botón no puede verificarse offline.** Mantener BOOT durante un reset entra en descarga y no llega al firmware.
2. **Botón existente.** `main/boards/common/button.*` (`iot_button`): eventos `PressDown/PressUp/LongPress/Click/DoubleClick/MultipleClick`; `iot_button` usa un temporizador de 5 ms y antirrebote de 2 ticks (10 ms) (`sdkconfig`: `BUTTON_PERIOD_TIME_MS=5`, `BUTTON_DEBOUNCE_TICKS=2`). La placa no instancia ninguno y `EnterWifiConfigMode()` no tenía llamadores. No se usó esa clase para poder probar en host el antirrebote, la activación única y los huecos de muestreo, y para no añadir un temporizador de 5 ms: la sonda propia muestrea a 20 ms con la tarea `esp_timer` existente.
3. **Inicio del portal.** `WifiBoard::EnterWifiConfigMode()` → `StartWifiConfigMode()` → `SetDeviceState(WifiConfiguring)` + `WifiManager::StartConfigAp()` (hotspot abierto `Xiaozhi-XXXX`, `http://192.168.4.1`, alerta con sonido en pantalla). Hoy sólo se llegaba por «sin SSID guardado» o «60 s sin conectar» (`OnWifiConnectTimeout`).
4. **Credenciales.** Lista de hasta 10 SSID en el espacio NVS `wifi` (`SsidManager`, claves `ssid[N]`, `password[N]`, `channel[N]`). Entrar en configuración sólo para la estación; **no escribe NVS**. La lista sólo cambia por acciones explícitas del portal (`AddSsid` al guardar, `RemoveSsid`, `SetDefaultSsid`). Tras guardar, la red nueva queda **la primera** y las anteriores se conservan; la estación elige entre las guardadas visibles por mayor señal. Este camino no escribe en ningún otro espacio NVS, de modo que activación y OTA no se tocan. Un test de contrato lo comprueba sobre el código.
5. **Con Wi-Fi conectado y audio activo.** Sí: `EnterWifiConfigMode()` admite Idle, Listening, Speaking, Notifying y Starting; cierra el canal de audio (`ResetProtocol()`), espera 1 s, para la estación y abre el portal. Al terminar (`/exit`), `TryWifiConnect()` reconecta, `WifiConfiguring → Activating` repite el chequeo de activación/OTA y recrea el protocolo. Estados que no se interrumpen: Upgrading (OTA), Activating, Connecting (la pulsación se ignora y se registra); en WifiConfiguring/AudioTesting no hace nada.
6. **Restauración.** Si no se completa: `/exit` desde el portal, reinicio (las credenciales siguen en NVS) o **cierre automático a los 600 s** (nuevo, configurable, 0 = nunca): cierra el hotspot y reintenta la red guardada. Sin credenciales válidas, el comportamiento previo se mantiene (60 s sin conexión vuelve a abrir el portal).

Limitación heredada: el flujo existente usa 1 s fijo entre cerrar el audio y abrir el portal. Si el cierre de sesión tardara más, `SetDeviceState(WifiConfiguring)` sería rechazado por la máquina de estados. No se modificó código común; se valida en hardware (apartado 6).

## 2. Implementación

| Archivo | Cambio |
| --- | --- |
| `…/boot_wifi_config_model.h` (nuevo) | Lógica pura: detector de pulsación larga y política de estados; sin ESP-IDF |
| `…/boot_wifi_config_button.h` (nuevo) | Pegamento: GPIO0 con pull-up, `esp_timer` periódico de 20 ms en la tarea `esp_timer` existente, `Application::Schedule()` hacia la tarea principal, un único `EnterWifiConfigMode()` y un temporizador de restauración |
| `spuc_s3_board.cc`, `config.h` | `#include` y miembro bajo `#if CONFIG_SPUC_BOOT_WIFI_CONFIG`; `BOOT_BUTTON_GPIO = GPIO_NUM_0` |
| `main/Kconfig.projbuild` | `SPUC_BOOT_WIFI_CONFIG` (default n; sólo esta placa y portal por hotspot), `…_HOLD_MS` (5000; 3000–15000), `…_TIMEOUT_S` (600; 0–3600) |
| `config.json` | Entrada `…-wifi-boot` = `2e-b-trace` + la opción; las 11 existentes, intactas |
| `scripts/tests/test_spuc_boot_wifi.py` (nuevo), `test_spuc_dualmic.py` | 20 pruebas; el stub de GPIO añade `GPIO_NUM_0` y la lista de variantes la nueva |
| `README.md` de la placa | Uso y recuperación |

Sin cambios en audio, AFE, prioridades, afinidades, caché, SPI, LCD ni código común. Frente al snapshot de 2I sólo cambian 6 archivos existentes (los de la tabla), los demás son idénticos.

**Comportamiento del detector**: antirrebote de 50 ms; la espera de 5 s se mide desde el primer flanco confirmado; dispara una sola vez por pulsación aunque se mantenga; no dispara si el nivel ya no es «pulsado» mientras se confirma una liberación; ignora un BOOT ya pulsado al arrancar hasta que se suelte; un hueco de muestreo >250 ms reinicia la cuenta; 10 s mínimos entre disparos. Confirmación: UART (`SpucBootBtn`, avisos con estado, «credenciales, activación y OTA se conservan», ignoradas/ocupado) y la interfaz existente (aviso «entrando en configuración» y, ya abierto el portal, nombre del hotspot y URL con sonido).

## 3. Validación realizada

| Comprobación | Resultado |
| --- | --- |
| Pruebas nuevas (10 de modelo en host con C++20 `-Werror`, 10 de contrato) | OK: corta (10 ms–4,96 s) no dispara; larga dispara una vez a 5,0 s (+≤20 ms); sin repetición; intervalo mínimo; antirrebote en pulsar, en mantener y en soltar; arranque con BOOT pulsado; hueco de muestreo; tiempo configurable; política: Upgrading/Activating/Connecting nunca interrumpen |
| Conservación de datos (contrato sobre fuentes) | Sin `nvs_*erase`, `SsidManager`, `Clear`, `esp_restart`… en modelo/pegamento y en `EnterWifiConfigMode`, `StartWifiConfigMode`, `OnWifiConnectTimeout`, `StartConfigAp`, `StopConfigAp`; `SsidManager` sólo escribe en `AddSsid/Clear/RemoveSsid/SetDefaultSsid/UpdateSsidChannel`; el portal sólo usa `AddSsid/GetSsidList/RemoveSsid/SetDefaultSsid` |
| Suite completa del repositorio | **243 pruebas, OK, 5 omisiones** (mismas 5 de 2I: cJSON/OpenSSL/numpy); la fase 2I tenía 223. Ejecutada antes del último ajuste de formato de 3 líneas; los módulos `test_spuc_boot_wifi` y `test_spuc_dualmic` se repitieron después (22 OK) |
| S3 | Compila sin avisos. Config efectiva frente a B: sólo las tres claves nuevas (y dos símbolos de fases anteriores, desactivados). Frente a 2I: además `LCD_SUPPRESS_REFRESH` desactivado |
| Ausencia de regresión en código | Frente al ELF de B: +17 símbolos (1.840 B, todos del botón y del portal), 0 eliminados, 3 modificados (constructor/destructor de la placa y `create_board`). Secciones `iram0.text`, `dram0.data` y `dram0.bss` **idénticas**; `flash.text` +1.720 B, `flash.rodata` +1.168 B (`symbol-diff-vs-b.txt`) |
| C3 (xmini) y P4 (function EV) | Compilación incremental correcta; SHA-256 de aplicación **idéntico** a los de la fase 2I (`7a49fdea…`, `f37251b5…`) y sin símbolos del botón |
| Integridad | G-O (1.868 archivos e informe), 2I (índice de artefactos), B/2C/2F/G-O/2I y los cuatro archivos del Waveshare en el checkout principal, sin cambios (`finalize.py`) |

La compilación sustituye `build/` y `sdkconfig` del worktree (generados, ignorados por Git); los artefactos de 2I siguen en `tmp/phase2i-evidence/`. No se ejecutó ningún comando de flasheo de los que imprime IDF.

## 4. Uso

1. Con el dispositivo en marcha (conectado, escuchando o hablando), **mantener BOOT 5 s sin soltar**. Se registra `SpucBootBtn: BOOT held 5000 ms … entering Wi-Fi configuration`, se cierra la sesión de audio y a ≈1 s aparece el aviso con el hotspot.
2. Conectar un móvil/PC al hotspot abierto `Xiaozhi-XXXX` (últimos dos bytes de la MAC SoftAP; la SoftAP suele ser la MAC de la estación +1, es decir `Xiaozhi-XXXX` en la unidad actual, de MAC de estación `…:6e:e0`; no verificado, el nombre real se muestra en pantalla) y abrir `http://192.168.4.1`.
3. Elegir la red y guardar. El portal prueba la conexión antes de guardar. La red nueva pasa a ser la primera; las anteriores siguen guardadas y se pueden borrar en la lista del portal. Tras `done`, el dispositivo reconecta y repite el chequeo de activación.
4. **Banda:** el S3 sólo usa 2,4 GHz. Si la red nueva sólo emite en 5 GHz, no aparecerá.

## 5. Recuperación

| Situación | Resultado |
| --- | --- |
| No se completa la configuración | Tras 600 s se cierra el portal y se reintenta la red guardada |
| Salir antes | `/exit` desde el portal, o quitar y dar alimentación (credenciales intactas) |
| La red nueva no conecta | El portal rechaza guardarla; la anterior sigue guardada |
| Red guardada inalcanzable | Tras 60 s sin conexión se abre el portal (comportamiento previo) |
| Pulsación accidental | 5 s exactos, sin repetición; no interrumpe OTA ni activación |
| Volver al firmware anterior | Reinstalar sólo la aplicación B/2I en `0x20000` (hash de recuperación en `phase2i.md`); NVS no se toca |

## 6. Pendiente (requiere hardware y autorización independiente)

- Confirmar que BOOT está en GPIO0 y su polaridad; que 5 s de pulsación abre el portal y que la corta, no.
- Probar desde Idle, Listening y **Speaking/música**: cierre de sesión, retardo de 1 s, estado `WifiConfiguring`, regreso y reconexión; y que OTA/activación persisten.
- Probar el cierre a los 600 s (o con un valor reducido) y la repetición dentro de los 10 s.
- Medir si el muestreo de 20 ms modifica el audio; no se midió (50 llamadas/s a la tarea `esp_timer`, sin cambios de prioridad).
- Compilar y comprobar antes de instalar: hash de la aplicación, tabla real en dispositivo y copia de seguridad de NVS. Cualquier instalación necesita autorización expresa y un preflight nuevo; esta fase no instaló nada.

Evidencias privadas (ignoradas por Git): `tmp/phase2j-evidence/` con helper de compilación, opciones, logs S3/C3/P4, suite completa, comparación de símbolos, artefactos y `finalize.py`.

## 7. Preflight final offline (sin cambios de código ni nueva compilación)

**Veredicto: APTO CON LIMITACIONES.** Binario revisado: SHA-256 `92e53de14ba24dc502dd525844c193f06351a67fc0f6905c595a8b17de39a80a` (coincide en `build/` y en el archivo; ninguna fuente posterior a la compilación; 14 hashes del índice y la integridad de G-O, 2I y Waveshare, sin diferencias).

| Comprobación | Resultado |
| --- | --- |
| Callback `esp_timer` | Sólo `gpio_get_level`, `LongPress::Sample` y `Application::Schedule` (mutex y vector breves + bit de evento). El único log es el aviso de «suprimida». No entra en el portal ni bloquea. Tarea `esp_timer`: prioridad fija de IDF 22, núcleo 0, pila 3584 B |
| Quién cierra el audio y abre el portal | `HandleTrigger` y `ResetProtocol` (cierre del canal y destrucción del protocolo) en la **tarea principal, prioridad 10**. La parada de estación y la apertura del portal en la tarea `wifi_cfg_delay` (prioridad 2, pila 4096) tras 1 s fijo; si el estado es Starting, en la principal |
| BOOT en el reinicio | Con GPIO0 bajo en el reset, la ROM entra en descarga: el firmware no se ejecuta. Si ya está pulsado al primer muestreo se ignora hasta soltar; soltar antes de 5 s no dispara (pruebas); un hueco de muestreo >250 ms reinicia la cuenta |
| Durante OTA | Upgrading, Activating y Connecting se ignoran (sólo log); `Decide` se evalúa al ejecutar en la tarea principal |
| Repeticiones | Una sola petición por pulsación (latch), 10 s mínimos entre disparos y `request_pending_`; mantener pulsado no repite |
| Cierre a 600 s | `StopConfigAp()` → `ConfigModeExit` → `TryWifiConnect()` → `StartStation()` con la lista guardada; no escribe NVS. La conexión puede actualizar el canal de una red guardada (`UpdateSsidChannel`, ya existente). Si el portal ya se cerró, no hace nada (`IsConfigMode()` real del gestor) |
| LCD y SKU | `LCD_SUPPRESS_REFRESH` desactivado, 0 símbolos `RefreshSuppressedLcdDisplay`, `SpiLcdDisplay` enlazado; `BOARD_NAME` y `BOARD_TYPE` = `spuc-s3-n16r8-dualmic-st7789`; ninguna cadena `wifi-boot` en el binario |

**Limitaciones (a validar en hardware):**

1. **Carrera heredada en Speaking/Listening.** `EnterWifiConfigMode()` cuenta 1 s desde que crea `wifi_cfg_delay`, pero la tarea principal tiene antes que ejecutar `ResetProtocol`, cuyo `protocol_.reset()` espera la parada del cliente MQTT (la espera de lectura del cliente es de hasta 1 s; con un RTT de 0,2–0,4 s al servidor suele resolverse antes). Si ese cierre supera ≈1,1–1,3 s: `SetDeviceState(WifiConfiguring)` se rechaza desde Speaking/Listening, y `HandleNetworkDisconnectedEvent` (se procesa antes que las tareas programadas) puede llamar a `protocol_->CloseAudioChannel()` con `protocol_` nulo → reinicio por excepción; o, si no, queda el portal abierto con el estado Idle y sin protocolo hasta reiniciar. En Idle y Notifying no ocurre. No afecta a NVS ni a datos, y se recupera con reinicio; no se ha podido medir sin hardware. Es el flujo común de todas las placas con botón; aquí se expone por primera vez en la ruta de música. Si el ensayo muestra `LoadProhibited`/«Protocol not initialized», la corrección es una variante 2J.1 que cierre primero la sesión, espere a Idle (sin bloquear) y sólo entonces llame a `EnterWifiConfigMode()`.
2. El cierre automático a 600 s cuenta desde la pulsación y puede cortar un portal en uso.
3. Las pulsaciones ignoradas (Busy) sólo dejan log por UART, sin aviso en pantalla.
4. Pendientes del apartado 6 (cableado de BOOT, flujos reales, impacto del muestreo de 20 ms).

**Orden de prueba si se autoriza la instalación:** Idle (portal, guardar red, regreso) → pulsación corta → Speaking breve, repetida al menos 10 veces con el monitor UART abierto → música → OTA/Activating (debe ignorarse). Detener y notificar ante cualquier excepción, `Protocol not initialized` o portal abierto sin que la pantalla indique configuración.
