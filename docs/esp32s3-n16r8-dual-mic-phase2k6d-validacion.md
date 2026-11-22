# Fase 2K.6d etapa 1 — Validación física suspendida por reproducción entrecortada

Placa SPuC ESP32-S3 N16R8 dual-mic. Firmware `2k6d-diag` (`e823f261…`), instalado sobre 2K.6c
etapa 1 con una sola escritura verificada. Evidencias en `tmp/phase2k6d-physical/`
(`session-record.json`, SHA-256 `5c9b09e2…`). La placa queda con 2K.6d etapa 1 y la UART cerrada.

## 1. Instalación y arranque

- **Instalación:**
  - preflight completo correcto (artefacto, configuración, identidad, 2K.6c instalada,
    particiones y evidencias previas);
  - una sola escritura; `verify-flash` correcto y la relectura da `e823f261…`;
  - regiones protegidas idénticas a la lectura inmediatamente anterior.
- **Arranque:** `POWERON` al abrir el puerto; ELF `2136ae58…`;
  `trigger=120 ms origin=close drop_trigger=1 max_dumps=3 kernel_hooks=0`.
- **Idle:**
  - SRAM mínima 33 468 B;
  - pila libre mínima: `audio_afe` 1804 B, `afe_ingress` 1964 B, `taskLVGL` 2452 B, `main` 5816 B;
  - MMR `drop=0`; diagnóstico con 0,9 % de CPU.
- **Captura:** 1 220 s con un solo arranque y ningún panic, assert ni WDT. Se cerró al comunicar
  la degradación.

## 2. Hechos observados

**Reproducción entrecortada** (sesión `<sesión-2K.6d>`, 853–1019 s, tiempos de D2K2):

- **La bajada por red llega limpia:** UDP `lost=0`, `old=0`, ningún aviso `wrong sequence`; el
  mayor hueco de llegada durante el habla fue de unos 77 ms.
- **La tarea `opus_codec` tarda unas 6 veces más de reloj con el mismo trabajo de CPU:**

  | Sesión | dec, reloj (mediana) | dec, CPU (mediana) | enc, reloj (mediana) | `dfull` | `encdrop` |
  |---|---|---|---|---|---|
  | 2K.6d | 61,2 ms (máx. 112) | 6,8 ms | 60,7 ms (máx. 191) | 8 | 118 |
  | 2K.6c etapa 1 | 11,0 ms | 6,4 ms | 9,9 ms | 0 | 0 |
  | 2K.5 | 11,2 ms | 5,8 ms | 10,0 ms | 0 | 0 |

  La tarea pasa unos 54 ms por paquete **sin ejecutarse**.
- **Consecuencias:**
  - la cola de decodificación se llena 8 veces y se descartan paquetes recibidos;
  - la cola de codificación descarta 118 tramas de micrófono (111 en el último aviso
    `Encode queue is full`);
  - el hueco máximo entre codificaciones llega a 266 ms;
  - el intervalo de escritura a reproducción llega a 228 ms.
- **CPU durante el habla** (medianas, ‰):

  | Sesión | `afe_ingress` | `opus_codec` | `taskLVGL` | idle0 | idle1 |
  |---|---|---|---|---|---|
  | 2K.6d | 655 | 135 | 89 | 138 (mín. 18) | 817 |
  | 2K.6c | 762 | 218 | 525 | 130 | 184 |

  En 2K.6d, el núcleo 1 estaba libre el 82 % del tiempo mientras `opus_codec` esperaba.
- **Afinidad de `opus_codec`:** al armarse el diagnóstico (17,7 s) estaba sin fijar en todas las
  sesiones. Sin hooks del kernel no se puede ver en qué núcleo quedó fijada después.
- **Memoria y entrada:** SRAM y pilas normales. Sin descartes MMR; fetch sin timeouts.

**Despedida:**

- El usuario se despidió 5 veces. Cada vez el servidor respondió con el texto `¡Adiós!` +
  `Hasta prontoEND` (892,2 · 899,5 · 906,5 · 924,0 · 944,1 s, marcas de log) y **no envió ningún
  MQTT goodbye**.
- El dispositivo hizo Speaking → Listening y siguió en la sesión, que es lo correcto sin goodbye.
- Tras 69 s en Listening sin voz, el servidor dijo `Parece que te has ido. ¡Hasta pronto!`
  (1016,1 s), envió el goodbye (1019,29 s) y el dispositivo pasó a Idle.

**Diagnóstico 2K.6d:**

- 10 cierres; el mayor reset de un cierre fue de 57 ms.
- El reset de 132 ms (890,63 s) fue una petición Listening → Speaking (`late` speak=1) y no
  disparó.
- `trig=0`, `dtrig=0`, `cdrop=0`, MMR `drop=0`; ningún volcado, ninguno pendiente ni repetido.
  Presupuesto 0/3.
- **El cierre lento queda no reproducido** en esta sesión.

## 3. Correlaciones

- El tiempo que `opus_codec` pasa sin ejecutarse coincide con la carga del núcleo 0 (`afe_ingress`
  con prioridad 3, por encima de la 2 de `opus_codec`, al 65 %; idle0 bajando hasta el 1,8 %),
  mientras el núcleo 1 está casi libre.
- En 2K.6c y 2K.5, con cargas parecidas en el núcleo 0, `opus_codec` no sufría.

## 4. Hipótesis (sin demostrar)

- **H1 (la mejor respaldada):** `opus_codec` se crea sin afinidad y FreeRTOS la fija al núcleo en
  el que ejecuta su primera instrucción de coprocesador (FPU). La fase 2G documentó su fijación al
  núcleo 0 en la apertura del remuestreador 24→16 kHz. En ese núcleo compite con `afe_ingress`,
  de mayor prioridad. El núcleo elegido depende del arranque, lo que explicaría por qué 2K.6c y
  2K.5 no lo sufrieron. **Esta sesión no permite verlo**, porque la etapa 1 no tiene hooks.
- **H2:** `opus_codec` bloqueada en un lock durante la decodificación o el remuestreo. No hay
  evidencia de ello.
- **H3: efecto de las sondas de 2K.6d.**
  - **Hechos:** `MmrDrop` no se ejecutó (0 descartes) e `IngressWait` solo se ejecuta durante los
    resets; ninguna toca `opus_codec`.
  - **No se descarta:** el binario difiere de 2K.6c y la distribución de memoria de flash cambia.
- **El "END" sin goodbye es del servidor.** No se sabe si los descartes de subida influyeron en
  cómo el servidor decidió terminar la sesión.

No hay evidencia para atribuir la degradación ni a la antena (la bajada llegó limpia) ni a 2K.6d.

## 5. Limitaciones

- Una sola sesión, con 16–18 ventanas de habla.
- Sin hooks del kernel no se ve la afinidad ni el estado de `opus_codec`.
- El assert de 2K.6b **no se reprodujo** en 1 220 s; eso no lo descarta.
