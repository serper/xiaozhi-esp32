# XiaoZhi ESP32-S3 Voice v1.0 — placa SPuC S3 N16R8 DualMic

Cierre de la versión estable del audio de la placa
`main/boards/custom/spuc-s3-n16r8-dualmic-st7789`. Corresponde al firmware **2K.6f-opus-core1**,
instalado y validado físicamente. Datos de reproducción en `docs/esp32s3-voice-v1.0/`; herramienta
en `scripts/release/esp32s3_voice_v1.py`.

| | |
|---|---|
| Versión | `esp32s3-voice-v1.0.0` (firmware XiaoZhi `2.6.0`, variante 2K.6f-opus-core1) |
| Imagen de aplicación | `xiaozhi.bin`, 2 633 536 B, SHA-256 `48e274723de9932e9dd6a8161fc1e1e5e5139fcdbfd6ad58c1bc758fbd14eaa9` |
| ELF | `43f63097f9d3c89764f360160fd62937c4121ac9fdf8c4c5ad70073af21929de` (también en el descriptor de la imagen) |
| SDK | ESP-IDF `release/v6.0` @ `90f3513994c7109a23f6a60599e340ba9a5e2673`; toolchain `xtensa-esp-elf esp-15.2.0_20251204` |
| Base upstream | `78/xiaozhi-esp32` `aaf1eb7` (2026-11-16) |
| Identidad OTA/SKU | `spuc-s3-n16r8-dualmic-st7789` (`BOARD_NAME`) |

## 1. Hardware y pines

ESP32-S3-WROOM-1-N16R8: 16 MiB de flash y 8 MiB de PSRAM octal.

| Dispositivo | Bus | Señales | GPIO |
|---|---|---|---|
| 2 × INMP441 (L/R en slots opuestos) | I²S1 RX, Philips estéreo 32 bit | BCLK / WS / DIN | 18 / 7 / 17 |
| MAX98357A (mono duplicado en L/R) | I²S0 TX | BCLK / WS / DOUT | 14 / 15 / 16 |
| ST7789 240 × 240 | SPI2, modo 3, 1 MHz, sin CS | MOSI / CLK / DC / RST / BLK | 8 / 9 / 12 / 13 / 10 |
| Botón BOOT | GPIO0 | pulsación larga: portal Wi-Fi (`CONFIG_SPUC_BOOT_WIFI_CONFIG`) | 0 |

- Audio a 16 kHz.
- Particiones `partitions/v2/16m.csv`: `ota_0` en `0x20000` (`0x3f0000`) y assets en `0x800000`.
- Modelo WakeNet `wn9_alexa` en los assets; idioma `es-ES`.

## 2. Pipeline de audio

```
INMP441 ×2 ─I²S1 DMA─► callback RX (cola propia 4×10 ms) ─► DualMicI2sAudioCodec: MMR = M0,M1,R (PCM16)
MAX98357A ◄─I²S0 DMA─┐            ▲ referencia = PCM realmente transmitido (callback TX, historial 160 ms)
                     │            │
audio_output (p4) ◄─ cola PCM (2) ◄─ opus_codec (p2, núcleo 1): decodificación 24 kHz + remuestreo 24→16 kHz
                                     ▲ cola de decodificación (20 × 60 ms)
udp_receive (p1) ◄─ socket UDP (lwIP, buzón 6) ◄─ Wi-Fi           (AES-CTR, cabecera con secuencia)
audio_input (p8, núcleo 0) ─► cola MMR acotada (12 × 10 ms, edad máx. 120 ms) ─► afe_ingress (p3, núcleo 0): feed AFE
audio_afe (p3, núcleo 1): fetch por créditos (2 resultados por feed aceptado, timeout 20 ms) ─► VAD/WakeNet ─► codificación Opus ─► MQTT+UDP
```

- **AFE** (ESP-SR 2.4.7): FD/LOW_COST, `AEC(FD_LOW_COST, NLP_VERY_AGGRESSIVE) → SE(BSS) → VAD(WebRTC)
  → WakeNet(wn9_alexa)`, entrada de 3 canales (2 micrófonos y 1 de referencia), feed de 1 024 × 3 y
  fetch de 512 × 1, en PSRAM. AEC en el dispositivo (`CONFIG_USE_DEVICE_AEC=y`).
- **Referencia AEC:** se copia en la callback TX a partir de las muestras **ya transmitidas** por DMA,
  incluidos los silencios. TX mantiene los relojes y envía silencio en idle.
- **Opus:** tramas de 60 ms. Subida a 16 kHz; bajada a 24 kHz con remuestreo a 16 kHz
  (`esp_ae_rate_cvt`).

## 3. Afinidades y prioridades (verificadas con D2K6 y `opusp`)

| Tarea | Prioridad | Afinidad |
|---|---|---|
| `audio_input` | 8 | núcleo 0 |
| `afe_ingress` | 3 | núcleo 0 |
| `audio_afe` | 3 | núcleo 1 |
| **`opus_codec`** | **2** | **núcleo 1 (explícita, `CONFIG_SPUC_OPUS_PIN_CORE1`)** |
| `audio_output` | 4 | sin afinidad |
| `udp_receive` | 1 | sin afinidad (se crea en cada sesión) |
| `taskLVGL` | 1 | núcleo 1 |
| `main` | 10 | núcleo 0 |
| `wifi` / `esp_timer` | 23 / 22 | núcleo 0 |
| `tcpip` / `mqtt_task` | 18 / 5 | sin afinidad |
| `D2K2` (informador de diagnóstico) | 0 | sin afinidad |

**Opus (2K.6e y 2K.6f).**
- **El problema:** sin afinidad, FreeRTOS fija la tarea al núcleo que la ejecuta en su primera
  excepción de coprocesador (`_frxt_coproc_exc_hook`). En `opus_codec`, esa primera instrucción FPU
  está en `esp_ae_rate_cvt_open`, la apertura del remuestreador.
  - En 6 arranques medidos, 5 la fijaron al núcleo 1 (audio fluido) y 1 al núcleo 0.
  - En el núcleo 0 compite con `afe_ingress` (prioridad 3): 53 % de decodificaciones ≥ 20 ms, 100 %
    interrumpidas, descartes y audio muy entrecortado.
- **La solución de v1.0:** crear `opus_codec` con `xTaskCreatePinnedToCore(…, 1)`, con el mismo
  nombre, pila (24 576 B), prioridad y orden. Es el único cambio de 2K.6f.

## 4. Problemas originales y soluciones (internos del firmware)

| Fase | Problema | Solución en v1.0 | Documento |
|---|---|---|---|
| 2A–2B | Integración de 2 INMP441, referencia AEC y ST7789 | Codec dual propio, referencia desde TX DMA, colas sin asignación por bloque | `phase2a`, `phase2b*` |
| 2C–2D | Captura continua, arranque LCD, esperas AFE | LCD en modo 3 a 1 MHz, captura continua | `phase2c*`, `phase2d*` |
| 2E–2I | Regresión TX, planificación y refresco ST7789 | Aislados con experimentos A/B; cola MMR asíncrona (`SPUC_ASYNC_CAPTURE`) | `phase2e*`–`phase2i*` |
| 2J | Acceso al portal Wi-Fi | Pulsación larga de BOOT, sin carrera con el cierre del protocolo | `phase2j*` |
| 2K/2K.1 | Sondeo improductivo del AFE y descartes MMR en el cierre | Fetch guiado por créditos (`SPUC_AFE_FETCH_CREDITS`) | `phase2k*-afe-fetch`, `phase2k1*` |
| 2K.3–2K.5 | La tarea principal esperaba al lock LVGL y retrasaba audio y cierres | La tarea principal no espera; los visuales los aplica la tarea LVGL (`SPUC_MAIN_LVGL_*`) | `phase2k3*`–`phase2k5*` |
| 2K.6–2K.6d | Bloqueos de `audio_afe` durante LVGL; assert SMP con hooks de diagnóstico (solo en diagnóstico, retirados) | Diagnóstico por etapas; sin hooks en v1.0 | `phase2k6*` |
| 2K.6e–2K.6f | Reproducción entrecortada según el núcleo de `opus_codec` | Afinidad explícita al núcleo 1 | `phase2k6e*`, `phase2k6f-opus-core1` |

**Incidencia externa (no es del firmware).** Las pérdidas y huecos UDP de bajada dependían de la
hora del día y no de la versión ni de la carga de CPU (`phase2k6f-udp-analisis`). La localización
posterior apuntó al router de la red doméstica:
- con el tráfico pasando por él aparecen picos de cientos de ms;
- con un switch en su lugar no;
- con el hotspot móvil la pérdida baja a 0,3 ‰.

El usuario la resolvió operativamente configurando el router en bridge con PPPoE en otro equipo.
**No se ha modificado el firmware por esta causa.**

## 5. Instrumentación incluida (activa en la imagen validada)

La imagen v1.0 es exactamente la validada y **conserva su diagnóstico**:
- **D2K2:** cada 5 s, líneas `ing`, `afe`, `main`, `opus`, `opusp`, `net` y `cpu`, con una tarea de
  prioridad 0 que consume ~0,5–0,9 % de CPU.
- **`SpucAudio`:** MMR, AFE fetch, RX diag y frames.
- **`StreamTrace`, sonda G-O (`OpusAffinity`) y `SystemInfo`.**

Significado: `docs/esp32s3-n16r8-dual-mic-phase2k2-diag.md` y `docs/…-phase2k6e-opus-obs.md`.

Sin hooks del kernel ni D2K6. Los contadores no dan marcas por paquete, underruns de reproducción
ni high-water marks de pila.

## 6. Validación

| Prueba | Resultado |
|---|---|
| Host (Python/C++ con ASan, UBSan y TSan) | 371 tests OK (5 omisiones de entorno) |
| Código máquina | Única diferencia frente a 2K.6e: el argumento de núcleo de `opus_codec`; planificador idéntico a 2K.5 (32 funciones) |
| Instalación física 2K.6f | Escritura única verificada; `opus_codec` siempre en el núcleo 1 (`chg=0`); Opus dentro de las bandas de referencia |
| Hotspot móvil | 3 355 datagramas, 1 perdido (0,3 ‰); 1 decodificación ≥ 20 ms; sin errores de audio |
| Funcional (validado por el usuario) | Voz y música por MAX98357A; WakeNet «Alexa»; conversación multiturno; AEC con interrupción de una respuesta hablada (grabación de voz limpia en la consola XiaoZhi); barge-in |

**Limitaciones:**
- validación física en un número reducido de arranques y sesiones;
- calidad subjetiva valorada por el usuario;
- el buzón UDP de 6 y `udp_receive` de prioridad 1 no se han modificado (pérdida silenciosa
  posible ante llegadas agrupadas);
- `AUDIO_REFERENCE_DELAY_US=0`, sin calibración por correlación;
- compilada con IDF 6.0 (el proyecto recomienda 6.1).

## 7. Compilación y recuperación

**Reproducir la configuración validada** (en un worktree propio):

```sh
source <esp-idf release/v6.0 @ 90f35139>/export.sh
python3 scripts/release/esp32s3_voice_v1.py build
```

`build` usa `docs/esp32s3-voice-v1.0/build-options.json`, `dependencies.lock` y
`BOARD_NAME=spuc-s3-n16r8-dualmic-st7789`.

**No** usar `scripts/build.py … --name spuc-s3-n16r8-dualmic-st7789-2k6f-opus-core1`: cambiaría la
SKU, el idioma y la wake word.

**Identificar binarios.**
- `docs/esp32s3-voice-v1.0/SHA256SUMS` lista las imágenes publicadas.
- Por la fecha y hora incrustadas (`CONFIG_APP_COMPILE_TIME_DATE=y`), una recompilación solo es
  idéntica en código. Para comprobarlo:
  `ESP32S3_VOICE_V1_BIN=<xiaozhi.bin publicado> python3 scripts/release/esp32s3_voice_v1.py compare build/xiaozhi.bin build/xiaozhi.elf`.
  El resultado esperado es `ONLY_BUILD_METADATA`.
- Para la imagen instalada: `python3 scripts/release/esp32s3_voice_v1.py verify-device <puerto>`
  lee `ota_0` (solo lectura; deja el chip en modo descarga hasta el siguiente reset).

**Recuperación.**
1. Escribir solo `xiaozhi.bin` en `0x20000`
   (`esptool --chip esp32s3 write-flash 0x20000 xiaozhi.bin`).
2. Verificar con `verify-flash` y releer comparando el SHA-256.

Bootloader, tabla de particiones, assets y `ota_data_initial` son los de `flash_args`, con hashes en
`SHA256SUMS`. No borrar NVS: guarda las credenciales Wi-Fi y la activación.

## 8. Pendiente (fuera del cierre del audio)

- **Variante de producción sin diagnóstico:** sin D2K2, G-O, `opusp` ni TX_TRACE. Requiere una
  compilación y una validación física propias.
- **Migración a ESP-IDF 6.1.**
- **Calibración de `AUDIO_REFERENCE_DELAY_US`.**
- **Robustez de recepción UDP** (buzón, prioridad del lector o jitter buffer). Un experimento por
  variable.
- **Consumo energético:** TX mantiene los relojes.
- **Pantalla:** offsets y colores verificados solo visualmente; GIF y emojis animados no activados.
- **Hardware no usado:** batería, LED, cámara y táctil, no inicializados.
- **Contribución upstream:** separar la placa del diagnóstico.
