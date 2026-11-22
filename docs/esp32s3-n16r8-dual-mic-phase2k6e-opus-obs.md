# Fase 2K.6e-opus-obs — Observación de la colocación de `opus_codec` (implementación offline)

Estado: **implementado y probado solo offline**. No se ha instalado nada. La placa sigue con
2K.6d etapa 1 (`e823f261…`) y el puerto está libre. Análisis previo:
`docs/esp32s3-n16r8-dual-mic-phase2k6e-opus-analisis.md`.

Objetivo: comprobar si la fijación de `opus_codec` al núcleo 0, provocada por su primer uso de FPU,
explica la reproducción entrecortada, y distinguirla de las esperas por `decoder_mutex_`.

## 1. Qué contiene

- **Variante:** `spuc-s3-n16r8-dualmic-st7789-2k6e-opus-obs` = `-2k5-lvgl-content` con:
  - `CONFIG_SPUC_OPUS_AFFINITY_PROBE=y` (sonda G-O existente, sin cambios);
  - `CONFIG_SPUC_DIAG_OPUS_PLACEMENT=y` (nueva).
- **Sin** D2K6 ni hooks del kernel, y **sin** cambios de prioridad, afinidad, colas ni parámetros de
  audio.
- **Kconfig:** `SPUC_DIAG_OPUS_PLACEMENT`, default `n`. Depende de
  `SPUC_DIAG_2K2 && SPUC_OPUS_AFFINITY_PROBE && !SPUC_DIAG_2K6`.
- **Código nuevo:**
  - `main/audio/diag_opus_placement.h`: modelo `diagopus::Placement`, con un solo escritor y solo
    enteros;
  - `main/audio/diag_opus_placement.cc`: adaptador y línea de informe.
- **Sondas** en `main/audio/audio_service.cc`, cada una en su propio bloque
  `#if CONFIG_SPUC_DIAG_OPUS_PLACEMENT`, sin anidarse en los bloques D2K2:
  - **Decodificación:** `Begin` después de `SetDecodeSampleRate()` y antes de
    `diag2k2::Op diag_decode`; `End` después de `diag_decode.End()`. Así `RateOpen` se mide por
    separado, nunca anidado.
  - **`decoder_mutex_`:** se toma la marca de tiempo justo antes del `unique_lock` del bucle de
    decodificación y `DecoderLockWait` justo después.
  - **Codificación:** `Begin` y `End` alrededor de `diag2k2::Op diag_encode`.
  - **Remuestreador de salida:** `Begin` y `End` alrededor de `esp_ae_rate_cvt_open`, tanto en la
    rama G-O como en la normal. El orden de inicialización no cambia.
- **Informe:** una línea `D2K2: opusp …` nueva, justo después de la línea `opus`. Va aparte por el
  límite de 400 bytes.

### Desviaciones respecto a la propuesta del análisis (§5–6)

- **`oaff` no se lee con el handle de la tarea desde el informador.**
  - `opus_codec` publica en atómicos su propia afinidad, con `xTaskGetCoreID(nullptr)`, y su
    núcleo, con `xPortGetCoreID()`, en cada límite de operación.
  - El informador solo lee esos atómicos. Así nunca se usa un handle que todavía no existe o que ya
    se ha destruido.
- **Evento de fijación propio, además del de G-O.**
  - La sonda G-O se congela tras 128 intentos en contexto de voz (unos 8 s de escucha) y puede
    hacerlo antes del primer `RateOpen`.
  - El evento de `diagopus` no tiene ese límite.
- **Campos nuevos `daff`/`eaff`** (operaciones, lentas y máximo por afinidad). Cubren la precaución
  de que una operación lenta con afinidad 1 quede registrada como evidencia contra la hipótesis.

## 2. Formato de la línea `opusp`

```
D2K2: opusp oaff=A chg=N dcore=d0/d1 ecore=e0/e1 daff=nU,sU,mU/n0,s0,m0/n1,s1,m1 eaff=… dlk=… pin=… rate_open=…
```

| Campo | Significado | Tipo de magnitud |
|---|---|---|
| `oaff` | Última afinidad vista por `opus_codec`: `-2` sin datos, `-1` sin fijar, `0` o `1` | estado |
| `chg` | Cambios de afinidad desde el arranque, contados contra el último valor publicado (un cambio anidado se cuenta una vez) | contador acumulado |
| `dcore`/`ecore` | Decodificaciones/codificaciones de la ventana por núcleo de ejecución al terminar | contador por ventana |
| `daff`/`eaff` | Por afinidad al terminar (sin fijar / 0 / 1): `operaciones,lentas(≥20 ms),máximo_µs` | **tiempo de pared** |
| `dlk` | Espera por `decoder_mutex_` en el bucle de decodificación: `máx_µs@inicio_ms,lentas(≥5 ms)/n` | **tiempo de pared** |
| `pin` | Primer cambio de afinidad: `op@ms:antes>después/cX>cY`, con `op` igual a `decode`, `encode`, `rate_open` o `between` (fuera de las operaciones medidas) | evento único, congelado |
| `rate_open` | Primera apertura del remuestreador: `inicio_ms+duración_µs:afinidad_antes>después/cX>cY` | evento único, congelado |

**Recordatorio de las líneas D2K2 existentes.** `dec`/`enc` tienen el formato
`máx@inicio/aux,lentas/interrumpidas/n`:
- `máx` es el **tiempo de pared** máximo de la ventana;
- `aux` es la **variación del contador de tiempo de ejecución** de la tarea. Es un discriminador,
  **no tiempo de CPU**: 0 significa que la tarea no salió de la CPU;
- `interrumpidas` es el **contador de interrupciones**: operaciones en las que la tarea salió de la
  CPU al menos una vez.

Los tiempos `ms` son de `esp_timer`. Hay que correlacionarlos solo con otros tiempos D2K2: la marca
de tiempo de los logs va unos 168 ms por delante.

## 3. Precauciones y cómo se verifican

| Precaución | Evidencia |
|---|---|
| La sonda no introduce FPU | Las 14 funciones `diagopus::*` y `opus_affinity::*` (842 instrucciones) y sus llamadas directas no tienen ninguna instrucción FPU ni TIE. `OpusCodecTask` y `SetDecodeSampleRate` tampoco tienen ninguna en `off`, `probe` ni `obs` (`machine-review.txt`) |
| El orden de inicialización del remuestreador no cambia | Test `test_probe_placement`: `Begin` va después de `esp_ae_rate_cvt_close` y de `esp_opus_dec_open`, y la apertura sigue en el mismo sitio. La secuencia de llamadas de `SetDecodeSampleRate` en el ELF lo confirma |
| Sin esperas, locks ni logs síncronos en la ruta de audio | Test de contrato y revisión del ELF; detalle debajo de la tabla |
| No se consulta ningún handle ajeno | Solo aparece `xTaskGetCoreID(nullptr)`; no hay ninguna referencia a `opus_codec_task_handle_` (test y simulación con contador de consultas igual a 0) |
| Afinidad observada antes y después de `RateOpen` | Campo `rate_open=…:antes>después`, registrado aunque la apertura no fije la tarea |
| Una operación lenta con afinidad 1 se conserva | `daff`/`eaff` por afinidad; escenario 1 del test (`daff=…/2,1,30000`) |
| El planificador no cambia | 25 funciones del planificador más 7 del kernel (`xTaskGetCoreID`, `xTaskGetCurrentTaskHandle`, ISR de cola, `prvIdleTask`, `_frxt_coproc_exc_hook`, `_xt_coproc_exc`): idénticas instrucción a instrucción a 2K.5, en `off`, `probe` y `obs` |

Detalle de la ruta de audio:
- **Atómicos.** Con `CONFIG_STDATOMIC_S32C1I_SPIRAM_WORKAROUND=y`, que ya estaba en 2K.5, cada RMW
  atómico llama a `__atomic_*_4`. Esa función usa `s32c1i`, sin lock, salvo que el objeto esté en
  el rango 0x3C000000–0x3DFFFFFF. Los datos de la sonda están en DRAM interna (`placement` en
  `0x3fc9cdc8`), igual que `diag2k2::g`.
- **`xTaskGetCoreID(nullptr)`.** Llama a `xTaskGetCurrentTaskHandle`, que eleva el nivel de
  interrupción (`rsil 3`) solo para leer `pxCurrentTCBs[núcleo]`, unas pocas instrucciones. No toma
  `xKernelLock` ni ningún spinlock.

## 4. Pruebas offline

- **`scripts/tests/test_diag_opus_placement.py`: 13 tests, OK.**
  - Compila el adaptador **real** contra cabeceras falsas de `esp_timer` y FreeRTOS. El test
    controla el reloj, la afinidad y el núcleo.
  - Escenarios:
    1. sin fijar → 1 dentro de `rate_open`, con una decodificación lenta en afinidad 1 conservada,
       reinicio por ventana y segunda apertura que no sustituye la primera;
    2. fijación a 0 entre operaciones (`between`);
    3. fijación dentro de una decodificación, contada una vez, con el primer evento congelado
       aunque haya cambios posteriores;
    4. afinidad 0 desde el inicio, sin evento, y `rate_open` sin fijación;
    5. mutex sin espera (`dlk=0`) y con espera de 8 ms en contención real (`dlk=8000@30000,1/1`);
    6. escritor y lector concurrentes, 200 000 operaciones, sin pérdidas;
    7. saturación: valores mayores que UINT32_MAX acotados, línea menor de 300 bytes y búferes de
       1 a 63 bytes.
  - Sanitizadores: ASan + UBSan en todos los escenarios y ThreadSanitizer en el 5 y el 6.
  - Contratos: Kconfig, variante y CMake; ámbito del flag; ubicación exacta de las sondas; ruta
    productora sin lock, log, asignación, FPU ni handle ajeno; sonda G-O intacta.
- **Mutaciones**, aplicadas y revertidas: el test las detecta todas.
  - permitir sobrescribir el primer evento;
  - no reiniciar los contadores por ventana;
  - cambiar el atómico de afinidad por una variable normal (TSan informa de la carrera).
- **Regresión host completa:** 365 tests, OK, con 5 omisiones de entorno (cJSON, OpenSSL y numpy),
  las mismas que en 2K.6d (`host-full.log`).
- **Listas de variantes** actualizadas en `test_spuc_dualmic`, `test_diag_2k2`, `test_lvgl_2k3/4/5`,
  `test_afe_fetch_credits` y `test_spuc_boot_wifi`.

## 5. Compilaciones (`tmp/phase2k6e-evidence/`)

| Compilación | Bytes | SHA-256 | Comprobación |
|---|---|---|---|
| S3 OFF (opciones de 2K.5) | 2 626 992 | `01daf1ba…` | `sdkconfig` idéntico a 2K.5, mismos símbolos y tamaños. El byte-diff solo muestra constantes de línea (`lvgl_display`, `application`, `afe_audio_engine`, ya conocidas en 2K.6d) y metadatos. `OpusCodecTask` y `SetDecodeSampleRate` son idénticas a 2K.5 |
| S3 solo G-O (referencia) | 2 631 264 | `090c5f97…` | Solo para el diff de instrucciones |
| **S3 obs** | 2 633 440 | `7d755eb6089cfb174dc2046b21f1b2041e5f82b1067376da6358234e1f59d160` | Reproducible: binario y ELF idénticos tras `touch` y recompilación. `sdkconfig` = 2K.5 + las 2 opciones. Bootloader, tabla de particiones, assets y `dependencies.lock` idénticos a 2K.5 |
| C3 | 2 130 512 | `deff7e21…` | Frente a 2K.6d: mismos símbolos y mismo `sdkconfig`; solo cambian el descriptor (SHA del ELF) y la cabecera |
| P4 | 3 406 944 | `e229a35e…` | Igual que C3 |

- **Diff de instrucciones entre obs y G-O:**
  - `OpusCodecTask` pasa de 730 a 761 instrucciones y añade solo `diagopus::Begin`, `End`,
    `NowUs` y `DecoderLockWait`;
  - `SetDecodeSampleRate` pasa de 173 a 182 y añade solo `Begin` y `End`.
- **Memoria:**
  - DRAM `.data` +3 328 B: 3 112 B son el modelo G-O y el resto `placement` y `decoder_lock`;
  - `.bss` +16 B; IRAM sin cambios;
  - la aplicación ocupa 2,63 MB de una partición de 4 032 KB.
- **Artefactos** en `tmp/phase2k6e-evidence/artifacts/`:
  - binario, ELF (`21970c5d…`), map (`a732afea…`), `sdkconfig` (`2cf6700f…`), bootloader,
    particiones, assets y `flash_args`;
  - índice `sha256.json` (`58075422553370fa82244510211db65b3ba76805bf1607b100ff47217c2fd00b`,
    38 entradas);
  - `finalize.py` comprueba también que siguen intactos 2K.5 … 2K.6d, incluido el binario
    instalado `e823f261…`, y los registros de sesión físicos.

## 6. Plan físico de 6 arranques (no ejecutado; cada paso requiere autorización)

**Preparación (autorización 1):**
1. Instalar `artifacts/build` con `flash_args`: solo la aplicación y las particiones habituales, sin
   borrar NVS.
2. Verificar el SHA-256 del binario leído.
3. Guardar un registro de instalación, como en 2K.6d.

Vuelta atrás disponible: 2K.5 (`4558d97c…`) o 2K.6d etapa 1 (`e823f261…`).

**Cada arranque (autorizaciones 2–7, una por arranque, o un bloque si se autoriza así):**
1. Reinicio con RTS/EN. Captura UART desde el arranque.
2. Esperar Idle. Anotar `opusp` en reposo: lo esperable es `oaff=-2` (sin operaciones todavía) o
   `-1`.
3. "Alexa" + 3 turnos, uno de ellos largo (≥ 20 s de TTS), + despedida. Unos 3 minutos.
4. Esperar ≥ 10 s en Idle para que G-O informe (`OpusAffinity …`) y cerrar la captura.

**Datos de cada arranque:**
- de `opusp`: `oaff`, `chg`, `pin`, `rate_open`, `dcore`/`ecore`, `daff`/`eaff` y `dlk`;
- el evento G-O;
- de D2K2 `opus`: porcentaje de `dec`/`enc` interrumpidas y lentas, `encdrop` y `dfull`;
- de `cpu`: `idle0`/`idle1` y la CPU de `opus`;
- descartes MMR y tiempos LVGL;
- impresión subjetiva: entrecortado sí o no.

Se separan siempre hechos, correlaciones e hipótesis.

**Criterios de parada:**
- un reinicio inesperado, `assert` o pánico;
- más de un arranque sin audio;
- pérdida de Wi-Fi o de OTA.

En cualquiera de esos casos se para, se conserva la captura y se propone volver a 2K.5.

**Interpretación (por arranque):**

| Observación | Lectura |
|---|---|
| `pin=rate_open@…:-1>0`, `dcore=n/0`, `daff=…/n0,s0>0,…/0,0,0`, ~100 % interrumpidas, `dlk`≈0, entrecortado | Coherente con H1: fijada al núcleo 0 por la FPU y sin CPU |
| `pin=rate_open@…:-1>1`, `dcore=0/n`, sin lentas, ~10 % interrumpidas, audio fluido | Núcleo 1, sana |
| Lentas en `daff` con `dlk` alto (lentas en `dlk` > 0) | H2: espera por `decoder_mutex_` |
| Lentas con afinidad 1 (`daff=…/…/n1,s1>0,…`) y `dlk`≈0 | **Evidencia contra H1**: otra causa (carga del núcleo 1, LVGL). Hipótesis nueva |
| `pin` en `decode`, `encode` o `between` en vez de `rate_open` | Corrige el análisis estático: hay otro uso de coprocesador. `between` incluye `DecoderOpen` |
| `rate_open=…:-1>-1` y `chg=0` | La apertura no fijó la tarea; el análisis estático no se confirma en ese arranque |
| `rate_open=-` | No hubo remuestreo de salida: la frecuencia del servidor coincide con la del códec. El mecanismo de §2 no aplica en ese arranque |

- **Muestra:** 6 arranques es poco. Si todos fijan al mismo núcleo, hay que ampliar la muestra antes
  de concluir nada sobre la probabilidad.
- **Correlación, no causa:** que H1 encaje en todos los arranques no la demuestra. La prueba sería
  el A/B posterior con afinidad explícita, que no forma parte de esta fase.

## 7. Limitaciones

- `oaff` es la última afinidad vista en un límite de operación. Con `opus_codec` inactiva el valor
  puede ser antiguo, pero la afinidad solo cambia por la excepción de coprocesador en su propio
  contexto: el siguiente límite lo detecta (`between`).
- `daff`/`eaff` clasifican por la afinidad **al final** de la operación. La única operación con
  cambio interno es la de `pin`.
- Sin hooks no se distingue «lista sin CPU» de «bloqueada» salvo por `dlk`. El análisis estático no
  encontró bloqueos dentro de Opus ni del remuestreador.
- La sonda G-O solo informa con el audio en reposo y se congela; `diagopus` no depende de ella.
- La sonda añade 3,3 KB de DRAM interna (sobre todo el modelo G-O). Conviene vigilar el heap
  interno en las líneas D2K2 durante la validación.
- Una compilación correcta no valida el hardware. Nada de esto se ha ejecutado en la placa.

## 8. Arranque 1 de 6 (instalación y primera sesión física)

Evidencias: `tmp/phase2k6e-physical/`. Registro `session-record.json`
(`c0007cb3a8759dd732ce4855cfbc6d70b072fb9b717de343709083d6a7037a13`, 43 archivos).

### 8.1 Instalación

- **Preflight** (`installation/fresh-preflight.json`):
  - índice (38 entradas), binario, ELF, map y `sdkconfig` coherentes;
  - el descriptor de la aplicación lleva `app_elf_sha256 = 21970c5d…`;
  - revisión de código máquina del ELF archivado idéntica a la offline;
  - identidad del dispositivo: USB `1a86:55d3`/`<USB_SERIAL>`, ESP32-S3 v0.2,
    `<MAC_ESP32>`, 16 MB de flash y 8 MB de PSRAM;
  - tabla de particiones intacta y `otadata` válido apuntando a `ota_0`;
  - 2K.6d etapa 1 instalada, confirmada con `verify-flash` y relectura;
  - assets iguales a la imagen archivada.
- **Escritura:** una sola (`0x20000`, 2 633 440 B).
- **Verificación posterior:**
  - `verify-flash` correcto;
  - relectura independiente con SHA `7d755eb6…`;
  - bootloader, tabla, NVS, `otadata`, `phy_init` y assets idénticos byte a byte;
  - `ota_0` activa.

### 8.2 Arranque y estado

- **Reset:** al abrir la UART (DTR/RTS a `false`) se produjo `rst:0x1 (POWERON)`. Es el único
  arranque; no hubo más resets.
- **Firmware:** ELF `21970c5d…`, partición `ota_0`.
- **Servicios:** Wi-Fi, MQTT, AFE (AEC, BSS, VAD) y WakeNet `wn9_alexa` operativos.
- **Diagnóstico:**
  - siete líneas D2K2 más `opusp` cada 5 s (68 ventanas);
  - 0 líneas D2K6;
  - sin pánico, WDT ni `assert`.
- **Memoria:** SRAM libre mínima 129 319 B; mínimo histórico 33 468 B.
- **Usuario:**
  - voz fluida, con «apenas un par de cortes pequeños»;
  - ningún «END»;
  - pantalla con estados y texto sincronizados.

### 8.3 Sesiones (hechos)

En este arranque hubo **dos conversaciones**, cerradas ambas con goodbye MQTT y sin texto «END».

| Sesión | Log (s) | Turnos |
|---|---|---|
| `<sesión-2K.6e-b1-1>` | 138,5–157,8 | «Alexa», «¿Qué hora es?», «Adiós» |
| `<sesión-2K.6e-b1-2>` | 162,5–264,4 | «Alexa», «¿Cómo me llamo?», «¿Qué tiempo hace en Barcelona?», «Cuéntame una historia de un minuto», «Adiós» |

El servidor envía audio a 24 kHz y la salida es de 16 kHz, así que hay remuestreo 24→16 kHz.

### 8.4 Colocación de `opus_codec` (hechos)

- **Antes del primer audio de voz:** `oaff=-2` y después `-1`. Las 18 decodificaciones del sonido
  de arranque (16 kHz, sin remuestreo) se hicieron sin fijar: 3 en el núcleo 0 y 15 en el 1.
- **Primera y única fijación:** `pin=rate_open@141027:-1>1/c1>c1`.
  - `rate_open=141026+1296:-1>1/c1>c1`: la tarea estaba sin fijar y en el núcleo 1 antes de
    `esp_ae_rate_cvt_open`, y fijada al núcleo 1 después.
  - G-O lo confirma: `op=2` (`RateOpen`) a 141 026 136 µs, 1 275 µs, de `2147483647` a `1`, c1→c1.
    `DecoderOpen` (`op=1`) no cambió la afinidad.
- **Desde la fijación:**
  - `chg=1` hasta el final y `oaff=1`;
  - 1 299 decodificaciones y 1 941 codificaciones, todas con afinidad 1 y en el núcleo 1
    (`daff=…/0,0,0/1299,0,12425`, `eaff=…/0,0,0/1941,0,10966`);
  - 0 operaciones con afinidad 0.
- **Coherencia con el análisis estático:** la fijación ocurre en el primer uso de FPU, la apertura
  del remuestreador, y queda en el núcleo donde se ejecutaba en ese momento.

### 8.5 Rendimiento Opus y espera por mutex

Hechos:
- **Decodificación:** 1 299 operaciones, **0 lentas** (≥ 20 ms) y 19,9 % interrumpidas. Máximo de
  pared por ventana 12,4 ms (mediana 11,0 ms).
- **Codificación:** 1 973 operaciones, **0 lentas** y 14,7 % interrumpidas. Máximo 10,9 ms
  (mediana 10,1 ms).
- **Escucha tranquila** (ventanas sin decodificar): 2,8 % de codificaciones interrumpidas (5/176).
- **`dlk` (espera de `decoder_mutex_`):** 1 317 muestras, máximo 1 234 µs (a 246,1 s), 0 ≥ 5 ms.
  La espera por el mutex no influye en la decodificación.
- **Colas:** `encdrop=0`, `dfull=0`, `dstale=0`. Las 3 `dnspk` son paquetes tardíos al final de
  turnos.
- `aux` es la variación del contador de tiempo de ejecución (discriminador), no tiempo de CPU.

| Sesión | Fijación | Decodificaciones ≥ 20 ms | Decodificaciones interrumpidas | Codificaciones interrumpidas | Codificaciones interrumpidas en escucha tranquila |
|---|---|---|---|---|---|
| **2K.6e arranque 1** | **núcleo 1** (medido) | **0 %** | 19,9 % | 14,7 % | 2,8 % |
| 2K.6d | núcleo 0 (deducido) | 46,7 % | 97,5 % | 99,1 % | 100 % |
| 2K.6c | — | 0 % | 16,6 % | 11,6 % | — |
| 2K.5 | — | 0 % | 22,8 % | 12,7 % | 5 % |

### 8.6 Carga, AFE, MMR y LVGL (hechos)

| Media de ventanas con audio (‰) | `taskLVGL` | `afe_ingress` | `audio_afe` | `opus_codec` | `idle0` | `idle1` |
|---|---|---|---|---|---|---|
| 2K.6e arranque 1 | 377 | 750 | 26 | 218 | 149 | 342 |
| 2K.6d | 153 | 640 | 22 | 123 | 163 | 780 |
| 2K.5 (validación) | 453 | 770 | 24 | 238 | 125 | 248 |

- **Carga:** el perfil se parece al de 2K.5, no al de 2K.6d. En 2K.6d, `opus_codec` usaba menos CPU
  con el núcleo 1 libre al 78 %.
- **Picos:** durante la historia, `idle0`/`idle1` bajaron a 33/41 ‰ en una ventana (249,3 s) sin
  operaciones lentas.
- **MMR:** 0 descartes, 0 expirados, edad máxima 102,8 ms; `rlat` máximo de 435 ms en la apertura
  por palabra de activación.
- **AFE (Fetch Credits):** 10 453 intentos y 10 453 resultados, 0 timeouts, 0 errores, 5 `stale`.
- **I2S RX:** `rx_ovf=5`, en 147,4 s y 172,4 s. En 2K.6d hubo 3.
- **LVGL:**
  - la espera máxima del lock (934 ms) fue durante el arranque (3,9 s, `main`), no en la sesión;
  - `vstale=0`, `vcoal=0`; `lvto`/`tskip` > 0, como prevé el diseño no bloqueante de 2K.5.

### 8.7 Pequeños cortes (correlación)

- **Hechos.** Hubo cuatro ventanas con intervalo lento entre escrituras de reproducción (`wri`):
  515 ms a 141,7 s, 113 ms a 150,0 s, 190 ms a 165,5 s y 335 ms a 262,4 s.
- **Correlación.** Las cuatro coinciden, en la misma ventana, con huecos de llegada UDP ≥ 150 ms:
  674 ms a 141,5 s, 254 ms a 149,8 s, 324 ms a 165,3 s, y tres huecos más una ráfaga de 9 paquetes
  a 262,7 s.
  - No hubo pérdidas UDP (`lost=0`, `old=0`).
  - La decodificación no tuvo operaciones lentas ni colas llenas en esas ventanas.
- **Hipótesis.** Los cortes percibidos se deben a la cadencia de llegada de los paquetes (servidor
  o red), no a `opus_codec`. No está demostrado: falta una marca de tiempo por paquete.

### 8.8 Interpretación de este arranque

- Se cumple el caso «fijada al núcleo 1»: **reproducción fluida** según el usuario, 0 operaciones
  lentas, interrupciones como en 2K.5 y `dlk` despreciable.
- No hay ninguna operación lenta con afinidad 1, así que no aparece evidencia en contra de H1 en
  este arranque.
- **No se demuestra la causalidad.** Es un solo arranque y la fijación salió al núcleo 1. El caso que
  distinguiría H1, la fijación al núcleo 0, no se ha observado todavía. 2K.6d se clasificó como
  fijada al núcleo 0 por eliminación, no midiéndolo.
- La fijación no se ha forzado ni reproducido; quedan 5 arranques del plan, pendientes de una nueva
  autorización.

### 8.9 Cierre

- **Captura:** cerrada de forma ordenada a los 356 s, con 1 arranque. El puerto quedó libre.
- **Placa:** sigue con 2K.6e-opus-obs instalada en `ota_0` y en ejecución.
- Sin operaciones Git.

## 9. Arranques 2–6 e informe comparativo

Evidencias en `tmp/phase2k6e-physical/`:
- `boot-N/`: captura, líneas extraídas, `analysis.json` (v1), `session-record.json`;
- `comparison/`: análisis v2 y `table.json`;
- `comparison-record.json` (`a1da1956…`).

### 9.1 Procedimiento

- **Un reset por arranque.** En los cinco arranques, la apertura del puerto con la aplicación en
  marcha produjo `rst:0x1 (POWERON)`. No hizo falta enviar ningún reset planificado; el script
  `start_boot.py` lo habría enviado una sola vez en caso contrario, y un registro impide repetir un
  arranque.
- **Ninguna escritura.** No se usó esptool. La MAC se comprobó en el log de arranque. Cada arranque
  se cerró ordenadamente y el puerto quedó libre.
- **Cada arranque:** 1 arranque observado, ELF `21970c5d…`, `ota_0`, 0 líneas D2K6, sin pánico, WDT
  ni `assert`, y cierre con goodbye MQTT sin END.

### 9.2 Incidencias de análisis (no afectan a los datos medidos)

1. **`analysis.json` del arranque 1 sobrescrito.** Al probar el analizador por arranque sobrescribí
   este archivo derivado. Lo regeneré idéntico byte a byte (SHA `aed6d2d6…`, el del registro) antes
   del arranque 2. Desde entonces, el analizador rechaza el directorio del arranque 1.
2. **División entre sonido de arranque y sesión.** El analizador v1 la hacía con un umbral fijo de
   100 s. En los arranques 2–6, la sesión empezó antes y parte de sus decodificaciones se contaron
   como del arranque. El análisis v2 (`comparison/boot-N-analysis-v2.json`) divide en la palabra de
   activación.
   - Sus totales coinciden exactamente con `daff`/`eaff` de `opusp`.
   - Los `analysis.json` v1 archivados no se han tocado.
   - Las cifras de este informe son las de la v2.

### 9.3 Tabla comparativa (hechos medidos)

| Arranque | Fijación (operación → núcleo) | Núcleo antes>después | `rate_open` | Decodificaciones: n / ≥20 ms / interrumpidas / máximo | Codificaciones: ≥20 ms / interrumpidas | Codificaciones interrumpidas en escucha tranquila | `dlk` máximo | `encdrop` / `dfull` | UDP perdidos | Calidad (usuario) |
|---|---|---|---|---|---|---|---|---|---|---|
| 1 | `rate_open` → **1** | c1>c1 | 1,3 ms | 1 299 / 0 % / 19,9 % / 12,4 ms | 0 % / 14,7 % | 2,8 % | 1,23 ms | 0 / 0 | 0 | fluida, un par de cortes pequeños |
| 2 | `rate_open` → **1** | c1>c1 | 1,2 ms | 958 / 0 % / 28,5 % / 11,8 ms | 0,1 % (1) / 11,6 % | 2,4 % | 24 µs | 0 / 0 | 5 | muy fluida, algún corte pequeño |
| 3 | `rate_open` → **1** | c1>c1 | 1,2 ms | 1 430 / 0,1 % (2) / 48,8 % / 24,9 ms | 0,05 % (1) / 10,2 % | 0,6 % | 23 µs | 0 / 0 | 2 | fluida; fin de la historia marcado por el servidor |
| 4 | `rate_open` → **1** | c1>c1 | 1,3 ms | 644 / 0,2 % (1) / 17,5 % / 24,3 ms | 0 % / 10,1 % | 2,6 % | 1,36 ms | 0 / 0 | 1 | muy fluida, un pequeño corte |
| 5 | `rate_open` → **1** | c1>c1 | 1,3 ms | 1 180 / 0 % / 15,5 % / 11,7 ms | 0 % / 11,2 % | 5,6 % | 43 µs | 0 / 0 | 1 | muy fluida, sin cortes |
| **6** | `rate_open` → **0** | **c0>c0** | **46,4 ms** | 258 / **53,1 %** / **100 %** / **117 ms** | **16,4 %** / **91,9 %** | **82,6 %** | 192 µs | **87 / 22** | 0 | **muy entrecortada en todo momento** |

Detalle y estado de los seis arranques:
- **Afinidad 0:** ninguna operación con afinidad 0 en los arranques 1–5. En el 6, todas las
  operaciones posteriores a la fijación tuvieron afinidad 0 y se ejecutaron en el núcleo 0
  (`daff` afinidad 0 = 258, de las que 137 fueron lentas).
- **G-O:** confirma en los seis arranques que la operación es `RateOpen`, con
  `before=2147483647` (sin afinidad) y `after` igual al núcleo de ejecución. `DecoderOpen` nunca
  cambió la afinidad.
- **Estado del sistema en los seis:**
  - SRAM mínima 33 468 B y libre ≥ 128 KB;
  - 0 descartes MMR;
  - Fetch Credits con 0 timeouts y 0 errores (1–6 `stale`);
  - entre 1 y 5 desbordamientos de recepción I2S por arranque.

Carga mediana por sesión (‰):

| Arranque | `afe_ingress` | `opus_codec` | `taskLVGL` | `idle0` | `idle1` |
|---|---|---|---|---|---|
| 1 | 670 | 161 | 68 | 240 | 723 |
| 2 | 757 | 230 | 460 | 142 | 294 |
| 3 | 814 | 258 | 503 | 75 | 173 |
| 4 | 748 | 212 | 338 | 147 | 353 |
| 5 | 707 | 185 | 268 | 200 | 402 |
| 6 | 682 | 131 | 623 | 115 | 303 |

En el arranque 6, en la ventana de 68,6–73,7 s:
- decodificaciones de hasta 117 ms, 29 lentas y 67 interrumpidas de 67;
- `idle0` = **8 ‰** e `idle1` = **887 ‰**;
- `afe_ingress` al 721 ‰.

### 9.4 Correlaciones

- **El único arranque fijado al núcleo 0 es el único con audio muy entrecortado.** Es también el
  único con operaciones Opus lentas masivas (53 %), interrupción casi total (100 % y 92 %),
  descartes en codificación y decodificación, y una apertura del remuestreador 36 veces más lenta.
  Reproduce la firma de 2K.6d: 46,7 % lentas, 97,5 % y 99,1 % interrumpidas, 100 % en escucha
  tranquila.
- **Los cinco arranques fijados al núcleo 1 suenan fluidos** y sus cifras coinciden con 2K.5 y
  2K.6c.
- **`dlk` es despreciable en todos los arranques** (≤ 1,4 ms, 0 esperas ≥ 5 ms), también en el 6.
  La degradación no se corresponde con esperas por `decoder_mutex_`.
- **En el arranque 6, `opus_codec` no avanzaba mientras el núcleo 1 estaba casi libre.** Es
  coherente con una tarea fijada al núcleo 0, donde compite con `afe_ingress` (prioridad 3), y no
  con una falta global de CPU.
- **Los pequeños cortes de los arranques 1–5** coinciden con huecos de llegada UDP, pausas del
  servidor en llamadas a herramientas o paquetes perdidos, y no con operaciones Opus lentas.

### 9.5 Evidencia que no encaja con H1 (conservada)

- **Operaciones lentas con afinidad 1:**
  - 1 codificación en el arranque 2 (26,4 ms);
  - 2 decodificaciones y 1 codificación en el arranque 3 (24,9 / 22,1 / 20,8 ms);
  - 1 decodificación en el arranque 4 (24,3 ms).

  Casi todas coinciden con cambios de turno, refrescos LVGL de 300 ms o más e `idle1` por debajo de
  130 ‰. Son 5 de unas 9 400 operaciones en el núcleo 1 y no produjeron cortes audibles.
- **Arranque 3:** en la continuación de la historia, el 77–87 % de las decodificaciones fueron
  interrumpidas en el núcleo 1, junto a LVGL entre el 415 y el 657 ‰ y refrescos continuos de unos
  164 ms. En el núcleo 1 también hay contención, con LVGL; es menor y no se percibe.

### 9.6 Hipótesis

- **H1, fijación accidental al núcleo 0:** la explicación más coherente de la reproducción
  entrecortada. La primera instrucción FPU, en `esp_ae_rate_cvt_open` dentro de `opus_codec`, fija
  la tarea al núcleo donde se ejecuta en ese momento. En el núcleo 0, `afe_ingress` (prioridad 3)
  deja a `opus_codec` (prioridad 2) sin CPU suficiente.
- **H2, espera por `decoder_mutex_`:** no encaja con los datos.
- **No es causalidad demostrada.** Hay un solo caso de núcleo 0 en 6 arranques (más 2K.6d,
  deducido) y la colocación no se ha controlado. La prueba causal requiere el A/B con afinidad
  explícita.

### 9.7 Limitaciones

- **Muestra pequeña:** 1 de 6 arranques fijado al núcleo 0. No permite estimar la probabilidad
  (sesgo posible: el núcleo de ejecución en el primer `RateOpen` depende del momento).
- **Sin hooks:** no se distingue «lista sin CPU» de «bloqueada» salvo por `dlk`. El análisis
  estático no encontró bloqueos en Opus ni en el remuestreador.
- **Calidad:** subjetiva y comunicada por el usuario.
- **Conversaciones:** distintas en cada arranque, con contenidos y llamadas a herramientas que
  varían la carga de LVGL y de la red.

### 9.8 Estado final

- **Placa:** sigue con 2K.6e-opus-obs (`7d755eb6…`) en `ota_0`, en ejecución tras el arranque 6.
- **UART:** cerrada y el puerto libre.
- **Escrituras y control de versiones:** ninguna escritura, ningún rollback y ninguna operación
  Git.

### 9.9 Siguiente paso propuesto (no ejecutado; requiere autorización independiente)

**Experimento A/B con afinidad explícita** de `opus_codec` al núcleo 1:
- **Cambio:** `xTaskCreatePinnedToCore(…, 1)` en `AudioService::Start()`, en una variante nueva
  (p. ej. `-2k6f-opus-core1`) bajo Kconfig, con el resto idéntico a 2k6e-opus-obs. Así `opusp`
  mantiene las mismas medidas y debería mostrar `oaff=1` desde la primera operación y `chg=0`.
- **Validación:** offline, como en 2K.6e; después 6 arranques con el mismo protocolo.
- **Criterio:** 0 arranques entrecortados, 0 lentas masivas y `encdrop`/`dfull` = 0.
- **Vigilancia específica en el núcleo 1:** LVGL, refrescos, cierres y descartes MMR.

**Riesgo conocido:** la contención con LVGL en el núcleo 1 que se vio en el arranque 3. Como
alternativa, a valorar por separado, se puede abrir el remuestreador fuera de `opus_codec` para
que la tarea siga sin afinidad.
