# Fase 2K.6f — `opus_codec` con afinidad explícita al núcleo 1 (implementación offline)

Estado: **implementado y validado solo offline**. No se ha hecho ninguna operación física. La placa
sigue con 2K.6e-opus-obs (`7d755eb6…`), la UART cerrada y el puerto libre.

Antecedente: `docs/esp32s3-n16r8-dual-mic-phase2k6e-opus-obs.md` §8–9.
- 6 arranques sin afinidad.
- La primera FPU (`RateOpen`) fijó `opus_codec` al núcleo en el que se ejecutaba: 5 veces el
  núcleo 1, con audio fluido, y 1 vez el núcleo 0, con audio muy entrecortado, el 53 % de las
  decodificaciones ≥ 20 ms y `dlk` despreciable.

## 1. Cambio

- **Kconfig:** `CONFIG_SPUC_OPUS_PIN_CORE1`, default `n`. Depende de la placa SPuC y de
  `!FREERTOS_UNICORE`.
- **`main/audio/audio_service.cc`, `AudioService::Start()`:**
  - con la opción apagada se mantiene, carácter a carácter, la llamada original
    `xTaskCreate(…, "opus_codec", 2048 * 12, this, 2, &opus_codec_task_handle_)`;
  - con la opción activada se llama a `opus_task::CreatePinned(<misma lambda>, this,
    &opus_codec_task_handle_)` y, si falla, se emite
    `ESP_LOGE("Failed to create opus_codec task on core 1")`.
- **`main/audio/opus_task_affinity.h`:**
  - hace una sola llamada, `xTaskCreatePinnedToCore(entry, "opus_codec", 2048 * 12, arg, 2,
    handle, 1)`;
  - si falla, devuelve `false` y deja el handle a `nullptr`, sin reintento ni `abort`.
  - Es el mismo comportamiento que antes: la llamada original ignoraba el resultado y, si fallaba,
    no había tarea. Lo único nuevo es el log.
- **Variante:** `spuc-s3-n16r8-dualmic-st7789-2k6f-opus-core1` = `-2k6e-opus-obs` +
  `CONFIG_SPUC_OPUS_PIN_CORE1=y`.
- **Sin cambios:**
  - prioridad, pila (tamaño y ruta de asignación) y orden de creación;
  - procesamiento Opus y remuestreador;
  - colas, mutex y tiempos;
  - D2K2 y las sondas de 2K.6e (`opusp`, G-O, `daff`/`eaff`, `dlk`);
  - ausencia de D2K6 y de hooks;
  - la afinidad de las demás tareas.
- **Sondas sin tocar:** siguen leyendo la afinidad real con `xTaskGetCoreID(nullptr)` y el núcleo
  con `xPortGetCoreID()`.

## 2. Observabilidad esperada en la placa

Si la intervención funciona como está previsto, se verá:
- `opusp`: `oaff=1` desde la primera operación, `chg=0`, `pin=-`;
- `rate_open=…:1>1/c1>c1`;
- `dcore=0/n` y `ecore=0/n`;
- G-O: `RateOpen before=1 after=1`.

Lo verifica el test `test_opusp_reports_affinity_1_from_creation`, que usa el modelo de 2K.6e sin
modificar. Si apareciera otra afinidad, las sondas la registrarían (último paso del mismo test).

## 3. Validación offline

| # | Comprobación | Resultado |
|---|---|---|
| 1–2 | Kconfig activada y desactivada; con la opción apagada queda el `xTaskCreate` original (test de texto exacto) | OK (`test_opus_pin_core1`, 6 tests) |
| 3 | ELF de ON: `xTaskCreatePinnedToCore` con `a11=opus_task::kName` («opus_codec»), `a12=3<<13=24576`, `a13=this`, `a14=2`, `a15=this+216`, 7.º argumento `movi.n a8, 1`. En OFF, el 7.º argumento es `0x7FFFFFFF` (`tskNO_AFFINITY`) | OK (`machine-review.txt`) |
| 4 | Diferencia funcional única: en `Start()` cambian solo el argumento de núcleo y la rama de fallo (`beqi a10,1`; handle a 0 y `esp_log`). Objetos de OFF frente a ON: 2 344 comparados; solo difieren `audio_service.cc.obj`/`libmain.a` y los descriptores de aplicación y bootloader (hora de compilación). `vfs_null_open` y `__ieee754_sqrtf`, que se desplazan en la imagen, tienen objetos idénticos | OK (`objects-*.sha`) |
| 5 | 25 funciones del planificador + 7 del kernel idénticas a 2K.5, a 2K.6e y a OFF; 0 símbolos `spuc_k6_`/`diag2k6` | OK |
| 6 | Memoria frente a 2K.6e: IRAM, `.dram0.data`, `.dram0.bss` y PSRAM (`.ext_ram`) sin cambios; `.flash.text` +36 B; `.flash.rodata` +64 B. La pila de `opus_codec` es la misma: 24 576 B, asignada por la misma ruta de `xTaskCreatePinnedToCore` | OK |
| 7 | Fallo de creación con FreeRTOS simulado: devuelve `false`, handle `nullptr`, 1 solo intento. Mutaciones detectadas: `kCore=0` y eliminar el reinicio del handle | OK (ASan + UBSan) |
| 8 | Suite host completa: 371 tests, OK, 5 omisiones de entorno (cJSON, OpenSSL, numpy). Ver nota debajo de la tabla | OK |
| 9 | S3 reproducible: binario, ELF y mapa idénticos tras `touch` y recompilación sin cambiar `sdkconfig`. Si cambia `sdkconfig`, el descriptor recibe una nueva hora de compilación (`CONFIG_APP_COMPILE_TIME_DATE=y`, como en 2K.5 y 2K.6e) y nada más | OK |
| 10 | OFF frente a 2K.6e: `sdkconfig` idéntico, mismos símbolos, byte-diff solo del descriptor y la cabecera. C3/P4 frente a 2K.6e: mismo `sdkconfig`, mismos símbolos, solo metadatos | OK |
| 11 | Archivado con hashes | §4 |

**Nota sobre la suite host.** Una primera ejecución, en paralelo con las compilaciones, falló en
`test_spuc_lcd_refresh` (fase 2I). Es un driver LCD con hilos y `sleep_for(100us)`, sensible a los
tiempos. Pasó 5 de 5 veces en aislado y en la suite completa sin carga. El log del fallo se
conserva en `host-full-under-build-load.log`.

## 4. Artefacto (`tmp/phase2k6f-evidence/artifacts/`)

| Archivo | Bytes | SHA-256 |
|---|---|---|
| `build/xiaozhi.bin` | 2 633 536 | `48e274723de9932e9dd6a8161fc1e1e5e5139fcdbfd6ad58c1bc758fbd14eaa9` |
| `build/xiaozhi.elf` | — | `43f63097f9d3c89764f360160fd62937c4121ac9fdf8c4c5ad70073af21929de` |
| `build/xiaozhi.map` | — | `9d7b219ab37cbaf752a311b8663ad472234b1f07565adaad3192dd96d479d5fd` |
| `sdkconfig` | — | `3bcf94a6e74733dbb978c223b30f272d09d296a9dbc9aa17058fa60a39db77af` |
| `sha256.json` (38 entradas) | — | `cb12c662aeb0b37b6836f3b2d893b35f8e64e5cd5877fb4563564ddabba04bc7` |

- **Frente a 2K.6e:**
  - bootloader, tabla de particiones, assets, `ota_data_initial` y `flash_args` idénticos;
  - `sdkconfig` = 2K.6e + `CONFIG_SPUC_OPUS_PIN_CORE1=y`;
  - la aplicación (2,63 MB) cabe en `ota_0` (4 032 KB).
- **Evidencias anteriores intactas** (`finalize.py`):
  - binarios de 2K.5, 2K.6d y 2K.6e;
  - índice de 2K.6e;
  - registros de los 6 arranques y el comparativo.

## 5. Protocolo físico propuesto (no ejecutado; requiere autorización independiente)

**Instalación (autorización 1).**
- Mismo procedimiento que en 2K.6e: preflight solo de lectura, una escritura en `0x20000`,
  `verify-flash`, relectura con SHA, regiones protegidas byte a byte y `otadata` en `ota_0`.
- Antes de escribir se verifica en la placa la aplicación instalada, 2K.6e `7d755eb6…`.
- Vuelta atrás disponible: 2K.6e, 2K.5.

**Hasta 6 arranques (autorizaciones 2–7, o un bloque).**
- Un reset por arranque, el `POWERON` de la apertura del puerto, con `start_boot.py` (registro
  anti-repetición, reset planificado solo si la apertura no reinicia).
- Para reducir la variabilidad de carga, la misma conversación en todos los arranques:
  1. «Alexa».
  2. «¿Qué hora es?»
  3. «¿Qué tiempo hace en Barcelona?», con llamada a herramienta.
  4. «Cuéntame una historia de un minuto», respuesta larga con LVGL desplazando subtítulos.
  5. «Adiós».
  6. Al menos 10 s en Idle para el informe de G-O.
- Sin llamadas a luces, para no añadir pausas largas del servidor.

**Datos por arranque.**
- Colocación: `oaff`, `chg`, `pin`, `rate_open`, `dcore`/`ecore`, `daff`/`eaff`, G-O.
- Opus: n, porcentaje de operaciones ≥ 20 ms, porcentaje de interrumpidas (total y en escucha
  tranquila), máximos, `dlk`, `encdrop`, `dfull`.
- Carga: `idle0`/`idle1` (mediana y mínimo), CPU de `opus_codec`, `afe_ingress`, `audio_afe` y LVGL.
- LVGL: `lvrefr` y esperas; latencias `rlat`/`clat` de los cierres.
- MMR, Fetch Credits y desbordamientos de recepción I2S.
- Red: UDP perdidos y huecos.
- Fin de sesión: goodbye o END.
- Usuario: calidad de reproducción y del reconocimiento.

Se usará el analizador v2 (división en la palabra de activación).

**Referencia de comparación** (2K.6e, núcleo 1 tras la fijación, arranques 1–5):
- decodificaciones ≥ 20 ms: 0–0,2 %;
- decodificaciones interrumpidas: 15–49 %;
- codificaciones interrumpidas: 10–15 %, y 0,6–5,6 % en escucha tranquila;
- `dlk` ≤ 1,4 ms;
- `encdrop`/`dfull` = 0;
- `idle1` mediano 173–723 ‰.

**Criterios por arranque.**
- **Nominal:**
  - colocación esperada (§2);
  - decodificaciones ≥ 20 ms ≤ 0,5 %;
  - `encdrop` = `dfull` = 0;
  - sin degradación audible sostenida;
  - cifras dentro de la banda de referencia o explicadas.
- **Anomalía de colocación:** `chg≠0`, `oaff≠1` o `pin≠-`. Parar e investigar sin repetir: indica un
  fallo de la intervención o de la instrumentación.
- **Evidencia contraria:** con afinidad 1, audio entrecortado, decodificaciones ≥ 20 ms > 5 % o
  descartes. Se conserva íntegra, se para y se analiza. Indicaría que el núcleo 1, con LVGL, no
  basta.

**Finalización anticipada.**
- Mínimo 3 arranques.
- Si los 3 primeros son nominales y no hay ninguna regresión en LVGL, cierres ni MMR, se puede
  terminar o seguir hasta 6 según se decida en ese momento. 6 arranques dan más margen contra la
  variabilidad de carga.
- Ante cualquier caso de evidencia contraria, se termina.

**Criterios de parada.** Los de 2K.6e:
- `assert` SMP, pánico, WDT o reinicio espontáneo;
- SRAM < 15 KB;
- fallo persistente de AFE, audio, Wi-Fi o MQTT;
- corrupción de captura o de instrumentación;
- degradación grave.

Ante cualquiera, se preservan las evidencias, se cierra el puerto, no se hace rollback automático y
se informa.

## 6. Qué demostraría y qué incertidumbre queda

- **Demostrable directamente:** que la colocación deja de variar. En cada arranque, `opusp` y G-O
  deben mostrar afinidad 1 y ejecución en el núcleo 1 desde la primera operación, sin depender del
  momento del primer `RateOpen`.
- **Correlación, no prueba:** que no haya audio entrecortado en 6 arranques es coherente con H1,
  pero tiene poca potencia estadística.
  - Con la tasa observada sin afinidad (1 de 6), la probabilidad de no ver ningún caso de núcleo 0
    en 6 arranques sin la intervención ya es (5/6)^6 ≈ 33 %.
  - La propia tasa es muy incierta: con 1 de 6, el intervalo al 95 % va aproximadamente del 0,4 %
    al 64 %.
  - Por eso 6 arranques sanos **no** son una prueba causal definitiva.
- **Lo que aporta la intervención:** comprueba que fijar la tarea al núcleo 1 desde la creación no
  introduce regresiones, en especial por la contención con LVGL ya vista en el arranque 3 de 2K.6e,
  y elimina el modo de fallo observado por construcción.
- **Contraste causal más fuerte (opcional, a decidir aparte):** un control simétrico con afinidad
  explícita al núcleo 0, en una variante separada y con autorización propia.
  - Si H1 es correcta, reproduciría la degradación de forma determinista.
  - Es un experimento que degrada el audio a propósito y solo conviene si se necesita la prueba
    causal.
- **Incertidumbre que permanece:**
  - sin hooks no se distingue «lista sin CPU» de «bloqueada»;
  - la contención en el núcleo 1 (LVGL) puede producir interrupciones e incluso operaciones lentas
    aisladas;
  - la calidad es una valoración subjetiva;
  - las conversaciones no son idénticas.

## 7. Estado

- No se ha hecho ninguna operación física ni Git.
- La placa sigue con 2K.6e-opus-obs, la UART cerrada y el puerto libre.
- El directorio `build/` contiene la compilación final de 2K.6f.

## 8. Instalación y arranque 1 (único autorizado)

Evidencias en `tmp/phase2k6f-physical/`. Registro `session-record.json`
(`176360b8d763b8c655a8433d5efab020d83bb6031563f574bf2b9f829c752301`, 47 archivos).

### 8.1 Instalación

- **Preflight**, `installation/fresh-preflight.json`, solo de lectura:
  - índice (38 entradas), ELF, mapa y `sdkconfig` coinciden con los hashes autorizados;
  - el descriptor de la aplicación lleva `app_elf_sha256 = 43f63097…`;
  - `sdkconfig` = 2K.6e + `CONFIG_SPUC_OPUS_PIN_CORE1=y`, con D2K2, G-O y
    `DIAG_OPUS_PLACEMENT` activos, sin D2K6 ni hooks.
- **Desensamblado nuevo del ELF archivado** (`installation/start-disassembly-archived-elf.txt`):
  la 3.ª llamada de `Start()` a `xTaskCreatePinnedToCore` recibe estos argumentos.
  - `a11 = opus_task::kName` («opus_codec»);
  - `a12 = 3<<13` = 24 576 B de pila;
  - `a14 = 2`, la prioridad;
  - núcleo `1` en la pila.
- **Placa:**
  - `1a86:55d3`/`<USB_SERIAL>`, ESP32-S3 v0.2, `<MAC_ESP32>`, 16 MB de flash y 8 MB de PSRAM;
  - tabla de particiones intacta, `otadata` válido en `ota_0`;
  - 2K.6e instalada, confirmada con `verify-flash` y relectura;
  - assets iguales a la imagen archivada.
- **Evidencias anteriores intactas:** 2K.5, 2K.6e (6 arranques y comparativo) y el assert de 2K.6b.
- **Escritura:** una sola, en `0x20000` (2 633 536 B).
- **Verificación posterior:**
  - `verify-flash` correcto;
  - relectura con SHA `48e27472…`;
  - bootloader, tabla, NVS, `otadata`, `phy_init` y assets idénticos byte a byte;
  - `ota_0` activa.

### 8.2 Arranque

- **Reset:** `rst:0x1 (POWERON)` al abrir la UART (DTR/RTS a `false`). Es el único arranque; no se
  envió ningún reset.
- **Firmware:** ELF `43f63097…`, `ota_0`.
- **Servicios:** Wi-Fi, MQTT, AFE y WakeNet `wn9_alexa` operativos.
- **Diagnóstico:** D2K2 y `opusp` activos; 0 líneas D2K6; sin pánico, WDT, `assert` ni fallo de
  creación.
- **Memoria:** SRAM libre mínima 127 511 B; mínimo histórico 33 468 B.
- **Pilas:** no hay high-water marks disponibles en este firmware; los imprimía D2K6, que está
  desactivado.

### 8.3 Colocación (hechos): la intervención funciona

| | Esperado | Observado |
|---|---|---|
| Primera operación (sonido de arranque, 16 kHz) | `oaff=1` | `oaff=1`, `dcore=0/18` |
| Cambios / fijación | `chg=0`, `pin=-` | `chg=0` y `pin=-` durante todo el arranque |
| `rate_open` | `1>1/c1>c1` | `95268+1080:1>1/c1>c1` (1,08 ms) |
| G-O `RateOpen` | before=1 after=1 | `before=1 after=1 core 1>1`. G-O no se congeló por cambio de afinidad: agotó su presupuesto de voz (`reason=2`, 50 entradas) |
| Operaciones | solo afinidad 1 en el núcleo 1 | `dcore=0/1299`, `ecore=0/1887`; 0 operaciones sin fijar o con afinidad 0 |

### 8.4 Opus y carga (hechos)

- **Decodificaciones:** 1 281 en la sesión. **1 lenta** (25,9 ms, a 207,99 s, al final de la
  despedida) y **17,3 % interrumpidas**. Máximo de ventana mediano 11,0 ms.
- **Codificaciones:** 1 887. 1 lenta (24,5 ms) y **13,6 % interrumpidas**; **1,7 %** en escucha
  tranquila.
- **`dlk`:** máximo 28 µs, 0 esperas ≥ 5 ms.
- **Colas:** `encdrop=0`, `dfull=0`, `dstale=0`.
- **Carga mediana (‰):** `afe_ingress` 779, `opus_codec` 256, LVGL 351, `audio_afe` 19, `idle0`
  117, `idle1` 291.
  - Mínimos: `idle0` 43, `idle1` 64.
- **Resto:**
  - MMR: 0 descartes, 2 expirados, edad máxima 110 ms;
  - Fetch Credits: 9 451 intentos y 9 451 resultados, 0 timeouts, 3 `stale`;
  - I2S RX: 3 desbordamientos (97,4 s);
  - cierres: `rlat`/`clat` máximo 126 ms (`rlat` a 202,4 s) y 363 ms en la apertura por WakeNet;
  - LVGL: la espera de 1 009 ms fue al arrancar (4,1 s, `main`), como en arranques anteriores; en
    la sesión, refrescos de unos 160–310 ms.
- **Sonido de arranque:** decodificación máxima de 16,8 ms, frente a 3,4–3,6 ms en los arranques
  2–6 de 2K.6e y 11,1 ms en el arranque 1. Por debajo de 20 ms, en el arranque. Queda anotado.

Todas las cifras de Opus están dentro de las bandas de referencia de 2K.6e (núcleo 1).

### 8.5 Cortes de reproducción (correlación, no causa)

| Hueco de escritura (`wri`) | Hueco de llegada UDP en la misma ventana | Paquetes perdidos | Opus en la ventana |
|---|---|---|---|
| 200 ms @126,4 s | 440 ms, 11 huecos ≥ 150 ms | 0 | máximo 11,3 ms, 0 lentas |
| 411 ms @136,1 s | 833 ms | 6 | máximo 12,2 ms, 0 lentas |
| 653 ms @160,8 s | 822 ms | 3 | máximo 12,0 ms, 0 lentas |
| 207 ms @165,4 s | 807 ms | 2 | máximo 10,9 ms, 0 lentas |
| 336 ms @173,1 s | 731 ms | 7 | máximo 10,6 ms, 0 lentas |
| 307 ms @192,3 s | 848 ms | 7 | máximo 14,1 ms, 0 lentas |
| 1 545 ms @205,9 s | 1 745 ms | 1 | final de la despedida |

- En todas esas ventanas, la cola de decodificación estaba casi vacía (`decd` ≤ 9) y `dfull=0`. Es
  coherente con que la reproducción esperara a los paquetes y no con un consumidor lento.
- Comparación de red con 2K.6e:

  | | Huecos UDP ≥ 150 ms por minuto | Paquetes perdidos | Huecos de reproducción ≥ 200 ms |
  |---|---|---|---|
  | 2K.6f arranque 1 | **33** | **26** | 7 |
  | 2K.6e arranques 2–6 | 4–10 | 0–5 | 0–3 |

- **Hipótesis.** Los cortes de esta sesión vienen de la llegada de los paquetes de bajada, no de
  `opus_codec`.
- **No determinable con estos contadores** (no se atribuye automáticamente):
  - si la pérdida y los retrasos se producen en el servidor, en la red o dentro de la recepción
    Wi-Fi/LwIP de la placa;
  - si hay alguna relación con la nueva colocación. La recepción Wi-Fi está en el núcleo 0 y no
    cambia de afinidad, pero el núcleo 1 tenía `idle1` mediano de 291 ‰.

  Cambió el momento del día: 2K.6e se hizo hacia las 02:00 y 2K.6f a las 12:25.

### 8.6 Pregunta no entendida (hechos)

- **Hecho:** el servidor transcribió «Buenas.» (101,999 s, log) en la ventana de escucha
  99,2–102,0 s. El usuario indica que hizo su primera pregunta y tuvo que repetirla; la repetición
  «¿Qué hora es?» se entendió a los 110,3 s.
- **Uplink en esa ventana:** `encdrop=0`, 0 descartes MMR, sin nuevos desbordamientos de I2S RX (los
  3 ocurrieron antes de 97,4 s, durante el saludo) y `rlat` de 82 ms.
- **Lectura:** no se mide ninguna pérdida en el uplink del dispositivo. La causa (momento en que
  empezó a hablar, AEC o reconocimiento del servidor) no se puede determinar.

### 8.7 Interpretación

- **Demostrado en este arranque:** la afinidad explícita elimina la colocación variable. `opus_codec`
  se ejecutó solo en el núcleo 1, con afinidad 1 desde la primera operación y sin ninguna fijación
  por FPU.
- **Sin regresión medible en Opus:**
  - operaciones lentas 1+1;
  - interrupciones del 17 % y 14 %;
  - escucha tranquila 1,7 %;
  - `dlk` despreciable, sin descartes;
  - LVGL, cierres, MMR y Fetch Credits normales.
- **No es evidencia contraria a la intervención.** No hay operaciones lentas masivas: la
  degradación audible no va acompañada de una degradación de Opus.
- **Sí es una incidencia nueva:** la sesión tuvo bastantes cortes, que se corresponden con huecos y
  pérdidas en la llegada UDP, unas 3–8 veces más frecuentes que en 2K.6e. Hace falta separar la red
  de la placa antes de valorar la calidad percibida de 2K.6f.
- **Un solo arranque:** no permite conclusiones sobre la estabilidad ni sobre la causa.

### 8.8 Estado

- **Placa:** 2K.6f-opus-core1 instalada en `ota_0` y en ejecución.
- **UART:** cerrada y el puerto libre.
- **Operaciones:** una sola escritura, sin rollback ni Git.
- **Arranques 2–6:** no iniciados.
