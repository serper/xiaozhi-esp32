# Fase 2K.6f-udp — Pérdidas y huecos de llegada UDP de bajada: análisis offline

Estado:
- **Solo análisis offline.** No se ha hecho ninguna operación física ni ningún cambio funcional.
- **Placa:** sigue con 2K.6f-opus-core1, con la UART cerrada.
- **Evidencias:** `tmp/phase2k6f-udp-evidence/`, con `manifest.json` (`c8ce7df0…`). Los scripts
  `udp_sessions.py`, `udp_patterns.py` y `fpu_reach.py` son de solo lectura sobre las capturas y el
  ELF archivados.

## 1. Ruta de bajada (código de este árbol e IDF `release/v6.0`)

| Etapa | Dónde | Tarea / contexto | Prioridad | Afinidad | Buffer | Descarte |
|---|---|---|---|---|---|---|
| Radio y MAC 802.11 (A-MPDU RX, BA win 3) | driver Wi-Fi (binario) | `wifi` | 23 | núcleo 0 | RX estáticos 3, dinámicos 6 | interno del driver; no observable |
| IP/UDP | lwIP `tcpip_input` → `ip4_input` → `udp_input` → `recv_udp` | `tcpip` (tiT) | 18 | sin afinidad | buzón tcpip 16 | `recv_udp`: si el buzón del socket está lleno, `sys_mbox_trypost` devuelve `ERR_MEM` y el datagrama **se libera en silencio, sin contador** (`lwip/src/api/api_msg.c`, `recv_udp`) |
| Socket UDP | `recvmbox` del netconn | — | — | — | **`CONFIG_LWIP_UDP_RECVMBOX_SIZE=6`** (unos 300–360 ms de audio); `SO_RCVBUF` no compilado | ídem |
| Lectura | `EspUdp::ReceiveTask` (`managed_components/78__esp-ml307/src/esp/esp_udp.cc`): `recv()` bloqueante con `SO_RCVTIMEO` de 1 s | **`udp_receive`**, creada en cada apertura del canal con `xTaskCreate` | **1** | **sin afinidad** (§3.3) | `std::string` de 1 500 B | — |
| Validación | `MqttProtocol` `udp->OnMessage` (`mqtt_protocol.cc:356`): PONG, generación, tamaño y tipo; luego la secuencia con `channel_mutex_` | `udp_receive` | 1 | — | — | secuencia ≤ última → `udp_old` y descarte; salto → `udp_jump` y **`ESP_LOGW` síncrono** a UART de 115 200 baud; se acepta el paquete |
| Descifrado | `CryptAesCtr` (mbedTLS AES por hardware, `AES_USE_INTERRUPT=y`) | `udp_receive` | 1 | — | — | error → `ESP_LOGE` (no aparece en ninguna sesión) |
| Entrega | `Application` `OnIncomingAudio` → `PushPacketToDecodeQueue(wait=false)` con `audio_queue_mutex_` | `udp_receive` | 1 | — | cola de decodificación de **20** (1 200 ms / 60 ms) | no en Speaking → `dnspk`; cola llena → `dfull`; generación antigua → `dstale` |
| Decodificación | `OpusCodecTask` | `opus_codec` | 2 | núcleo 1 (2K.6f) | cola PCM de 2 | — |
| Reproducción | `AudioOutputTask` → I2S | `audio_output` | 4 | sin afinidad | DMA I2S | — |

Contexto de planificación, de los listados D2K6 de 2K.6c y 2K.6d:
- **Núcleo 0:** `afe_ingress` 3, `audio_input` 8, `main` 10, `esp_timer` 22, `wifi` 23.
- **Núcleo 1:** `audio_afe` 3, `taskLVGL` 1.
- **Sin afinidad:** `tcpip` 18, `mqtt_task` 5, `audio_output` 4, `Tmr Svc` 1, `udp_receive` 1.

Configuración de red y Wi-Fi **idéntica** en 2K.5, 2K.6e y 2K.6f (comparación de `sdkconfig`).
Otros datos de la configuración:
- `CONFIG_LWIP_TCPIP_RECVMBOX_SIZE=16`, `CONFIG_ESP_WIFI_TASK_PINNED_TO_CORE_0=y`, `FREERTOS_HZ=100`;
- sin `LWIP_STATS` ni `LWIP_SO_RCVBUF`;
- `ESP_WIFI_ENABLE_WIFI_RX_STATS` no existe en el S3, porque requiere `SOC_WIFI_HE_SUPPORT`.

## 2. Qué miden los contadores existentes (y qué no)

| Contador D2K2 | Qué es | Distingue |
|---|---|---|
| `udpg` | Intervalo entre datagramas aceptados, con la marca tomada en `udp_receive` **después** de `recv()` y de validar la cabecera | Retraso de entrega **a la aplicación**. No separa llegada tardía al socket de lectura tardía. Incluye las pausas del servidor entre frases |
| `lost` (`udp_jump`) | Números de secuencia que faltan (peso) y saltos (hits) | **Pérdida efectiva** antes de la aplicación, en cualquier punto: servidor, Internet, AP, radio, driver o buzón del socket |
| `old` | Secuencia ≤ la última | Desorden o duplicados. **Vale 0 en las 16 sesiones**: los paquetes que faltan nunca llegaron después. Son pérdidas, no llegadas tardías desordenadas |
| `burst` | Datagramas a menos de 5 ms entre sí justo después de un hueco ≥ 150 ms | Agrupamiento tras un hueco. No dice si los paquetes esperaban en el socket o llegaron juntos |
| `wri` | Intervalo entre escrituras I2S | Hambre de la reproducción |
| `udpp` | Descifrado y entrega de un datagrama (tiempo de pared) | Coste del lector. `switched` ≈ 90 % en todas las sesiones, por el AES con interrupción y los mutex: no discrimina |

**No observable hoy:**
- tiempos por datagrama (`stream_trace` solo guarda las primeras 16 muestras de cada tipo);
- ocupación y descartes del buzón del socket;
- reintentos y RX del driver Wi-Fi;
- RSSI durante la sesión (solo se registra al asociarse);
- núcleo de ejecución de `udp_receive`.

## 3. Hechos

### 3.1 Sesiones comparadas

16 capturas con D2K2: 9 fases, de 2K.2 a 2K.6f, y los 6 arranques de 2K.6e. Hora local CET.
`udp_sessions.py` → `report.txt` / `sessions.json`.

| Sesión | Inicio | Firmware / `opus_codec` | Speaking (s) | Datagramas | Perdidos (‰) | Saltos | Huecos ≥ 150 ms por 100 datagramas | Huecos `wri` ≥ 200 ms (cubiertos por hueco de llegada) |
|---|---|---|---|---|---|---|---|---|
| 2K.2 | 13:36 | 2K.2 / ? | 297 | 4 428 | 56 (**12,6**) | 19 | **3,79** | 12 (12) |
| 2K.3 | 15:23 | 2K.3 / ? | 198 | 2 450 | 153 (**62,4**) | 29 | **5,88** | 14 (14) |
| 2K.6 | 17:06 | 2K.6 (hooks) / ? | 290 | 4 253 | 83 (**19,5**) | 21 | **3,53** | 9 (9) |
| **2K.6f** | **12:25** | 2K.6f / c1 explícito | 93 | 1 288 | 26 (**20,2**) | 8 | **4,97** | 6 (6) |
| 2K.4 | 18:22 | 2K.4 / ? | 327 | 4 834 | 5 (1,0) | 5 | 1,86 | 7 (7) |
| 2K.5-rb | 20:48 | 2K.5 / ? | 174 | 2 853 | 4 (1,4) | 2 | 1,02 | 2 (2) |
| 2K.6c | 21:26 | 2K.6c / ? | 285 | 4 441 | 5 (1,1) | 2 | 1,31 | 7 (7) |
| 2K.5 | 23:18 | 2K.5 / ? | 566 | 9 026 | 18 (2,0) | 8 | 1,71 | 8 (8) |
| 2K.6d | 00:49 | 2K.6d / c0 (deducido) | 38 | 512 | 0 (0) | 0 | 1,76 | 1 (0) |
| 2K.6e b1–b6 | 02:25–03:03 | 2K.6e / c1 ×5, c0 ×1 | 28–98 | 282–1 431 | 0–5 (0–5,2) | 0–2 | 0,92–1,87 | 0–3 (todos) |

La sesión 2K.6b (19:34) se excluye: 5,6 s de Speaking y 109 datagramas.

- **Huecos de reproducción y llegada.** Los huecos de reproducción de 200 ms o más coinciden **siempre** con un hueco de
  llegada que los cubre, salvo 1 ventana de 2K.6d. Tras la entrega a la aplicación no hay pérdidas
  ocultas:
  - `dfull` = 0, salvo cuando la cola llega a 20 en 2K.6d y en 2K.6e-b6;
  - `dstale` = 0;
  - sin errores de descifrado ni de tamaño;
  - `dnspk` solo en los finales de turno: 8 paquetes en 2K.6f, con el estado ya fuera de Speaking,
    descarte previsto.
- **El servidor envía más rápido que el tiempo real.** Hasta 90–120 datagramas en 5 s, frente a los
  83 de tiempo real con tramas de 60 ms, y la cola de decodificación llega a 17–18 de 20.
- **Radio al asociarse.** Siempre el mismo AP (`<BSSID_ROUTER_2G>`) y el canal 6, con RSSI entre
  −35 y −54 dBm. La sesión con peor RSSI (2K.5, −54 dBm) tuvo pocas pérdidas.

### 3.2 Patrones entre sesiones (`udp_patterns.py` → `patterns.txt`)

- **Hora del día.**
  - Sesiones de 12–17 h: 21 % de las ventanas de streaming con salto, 12,6–62 ‰ de pérdida y
    3,5–5,9 huecos por 100 datagramas.
  - Sesiones de 18–03 h: 5 % de ventanas con salto, 0–5,2 ‰ y 0,9–1,9 huecos por 100 datagramas.
  - La separación se mantiene **con la misma carga de CPU**: con `idle1` < 150 ‰, 22 % de día
    frente a 4 % de noche; con `idle1` ≥ 150 ‰, 21 % frente a 6 %.
- **Firmware.** No separa las sesiones: cuatro versiones distintas de día dan pérdidas altas (2K.2,
  2K.3, 2K.6 y 2K.6f) y cinco de noche dan pérdidas bajas (2K.4, 2K.5, 2K.6c, 2K.6d y 2K.6e).
- **Carga de CPU.** No hay dosis-respuesta. Con el núcleo 0 casi saturado (`idle0` < 50 ‰) se da la
  **menor** tasa de saltos (1 %, 74 ventanas). 2K.6e-b6, con `idle0` = 8 ‰ y `opus_codec` fijada al
  núcleo 0, tuvo 0 pérdidas. Las medianas de las ventanas con salto y sin salto son parecidas:
  `idle0` 86 frente a 105, `idle1` 155 frente a 201, `ing` 808 frente a 783, `lvgl` 492 frente a 472.
- **Colocación de Opus.** En 2K.6e b1–b5, `opus_codec` quedó fijada al núcleo 1 tras el primer
  `RateOpen`, el mismo estado estable que en 2K.6f, y las pérdidas fueron bajas (de noche). 2K.6f es
  la única sesión de 2K.6f y fue de día: firmware y hora están confundidos en ella, pero las sesiones
  diurnas de otras versiones muestran la misma magnitud.
- **Forma de los saltos** (99 eventos de todas las sesiones):
  - tamaño: 1 paquete en 33, 2 en 26, de 3 a 8 en 33 y más de 8 en 7;
  - 60 de los 99 ocurren **entre 60 y 500 ms después del final** del mayor hueco de entrega de su
    ventana, que dura de 0,4 a 1,8 s;
  - 9 coinciden con el final del hueco;
  - el patrón típico es: pausa de entrega, reanudación con varios paquetes en orden y uno o varios
    saltos pequeños en los cientos de ms siguientes;
  - `burst` máximo de 5–6 en la mayoría de sesiones y de 9 una vez.

### 3.3 Ruta UDP y FPU

En el ELF archivado de 2K.6f (`fpu-reach.txt`), lo que se alcanza estáticamente desde
`EspUdp::ReceiveTask`, el callback UDP de `MqttProtocol`, `CryptAesCtr`, `PushPacketToDecodeQueue`
y el handler de audio de `Application` son **155 funciones, sin ninguna instrucción FPU/TIE**.
- **Lectura:** `udp_receive` no debería fijarse por la excepción de coprocesador y puede ejecutarse
  en ambos núcleos.
- **Límite:** quedan 80 funciones con llamadas indirectas sin resolver.

## 4. Hipótesis (sin probar)

- **H-A, origen anterior a la placa** (servidor, Internet o red doméstica). Explica la dependencia
  de la hora del día y la falta de relación con la CPU y la versión. Con estos datos no se puede
  separar el servidor del enlace WAN ni del AP.
- **H-B, radio o MAC 802.11** (interferencia diurna en el canal 6, reintentos agotados). También
  podría depender de la hora. La RSSI al asociarse no lo descarta, porque no mide la interferencia.
- **H-C, desbordamiento del buzón del socket (6) en la placa ante llegadas agrupadas.**
  - Encaja con el patrón «pausa, varios en orden, huecos» y con `burst` ≤ 5–6.
  - Requiere que la llegada venga agrupada (por H-A o H-B) y que el lector (prioridad 1, AES y mutex)
    vaya por detrás.
  - Sería una pérdida **en la placa** provocada por la irregularidad de origen. Es compatible con la
    hora del día y no requiere más carga de CPU.
  - No se puede confirmar ni descartar: el descarte es silencioso.
- **H-D, el lector sin CPU** (`udp_receive`, prioridad 1). Poco probable como causa principal:
  - no hay dosis-respuesta con la carga;
  - el núcleo 0 saturado no aumenta los saltos;
  - la tarea puede usar cualquier núcleo.

  No se excluyen retrasos cortos: `ESP_LOGW` síncrono por salto (unos 7 ms por línea a 115 200
  baud) y espera del bloqueo de stdout mientras otra tarea imprime líneas D2K2 de hasta 400
  caracteres (unos 35 ms).
- **H-E, pérdida tras la recepción y antes de Opus.** No hay indicios (§3.1).

**Lo que percibe el usuario.** Los «cortes» de 2K.6f pueden ser contenido ausente (26 paquetes ×
60 ms ≈ 1,6 s de voz) y paradas de la reproducción (7 ventanas con `wri` ≥ 200 ms, todas cubiertas
por huecos de llegada). No hay ninguna degradación de Opus.

## 5. Límites de observabilidad

| Pregunta | Observable en la placa sin cambios | Con instrumentación ligera (§6) | Requiere medida externa |
|---|---|---|---|
| ¿El datagrama llegó al socket y se descartó por buzón lleno? | No | **Inferible:** hueco precedido de lecturas ya encoladas | — |
| ¿Llegó tarde al socket o el lector leyó tarde? | No | **Sí:** espera dentro de `recv()` por datagrama | — |
| ¿Se perdió o retrasó en la radio (reintentos, BA) o el AP no lo envió? | No | No | **Sí:** captura 802.11 en modo monitor en el canal 6 (tiempos, bit de reintento y tasa son visibles aunque el contenido vaya cifrado con WPA3) |
| ¿Viene del servidor o de Internet? | No | No | Captura en el router (lado WAN o LAN). La capa de servidor no es accesible |
| ¿Hay buffers agotados en el driver Wi-Fi? | No | Parcial: `esp_wifi_statis_dump` en Idle (formato no documentado, exploratorio) | — |

## 6. Instrumentación ligera propuesta (no implementada)

**`CONFIG_SPUC_DIAG_UDP_RX`**, que depende de D2K2 y es solo de observación. Todo va en el callback
UDP de `MqttProtocol`: código propio, sin tocar `managed_components`, lwIP ni el planificador.
- **Registro por datagrama** de 16 B en un anillo de 2 048 entradas en PSRAM, con un solo escritor
  (`udp_receive`) y el índice publicado con un atómico en RAM interna:
  - `t_in`, en µs relativos, al entrar al callback **antes** de cualquier validación;
  - `wait = t_in − t_out(previo)`, que aproxima el tiempo bloqueado en `recv()`, siendo `t_out` el
    final del callback anterior;
  - `seq`, `timestamp` de cabecera (semántica del servidor no documentada; solo informativo) y
    longitud;
  - núcleo (`xPortGetCoreID`) y bandera: salto, antiguo, inválido, PONG o fuera de generación.
- **Restricciones de la ruta del datagrama:** sin logs, sin locks, sin asignaciones (el anillo se
  reserva una vez) y solo enteros.
- **Volcado:** solo en Idle con el canal ya cerrado (sin escritor activo), desde el informador D2K2
  de prioridad 0, en líneas compactas de 8 registros y como máximo 40 líneas/s. Una sesión de unos
  2 minutos son unas 250 líneas.
- **Sin cambios funcionales:** se mantiene el `ESP_LOGW` por salto y su coste.
- **Reglas de clasificación** (offline):
  - **Leído de la cola:** `wait` < 200 µs; `recv()` volvió con el datagrama ya encolado y el lector
    iba por detrás.
  - **Hueco tras cola llena (H-C):** salto precedido de 5 o más lecturas consecutivas ya encoladas.
  - **Hueco con el lector esperando (H-A/H-B):** salto con `wait` ≥ 20 ms antes del paquete posterior
    al salto y sin cola.
  - **Hueco por llegada tardía:** `wait` ≈ hueco, seguido de llegadas a ritmo normal.
  - **Hueco por lectura tardía (H-D):** `wait` grande seguido de una racha de lecturas ya encoladas.

  La expulsión de la tarea entre el final del callback y `recv()` infla `wait`. Se distingue porque
  después aparece una racha de lecturas encoladas.
- **Opcional, con autorización aparte:**
  - `--wrap=sys_mbox_trypost` en la biblioteca lwIP, sin editar fuentes ni tocar el planificador,
    para contar los `ERR_MEM` por dirección de buzón. Sería el **recuento directo** de descartes del
    socket. Añade una llamada por cada post de lwIP;
  - `esp_wifi_sta_get_rssi()` cada 5 s en el informador;
  - `esp_wifi_statis_dump(WIFI_STATIS_BUFFER | WIFI_STATIS_RXTX)` una vez en Idle.

## 7. Experimento mínimo recomendado (no ejecutado; requiere autorización)

**Variante `2k6g-udp-obs`** = 2K.6f-opus-core1 + `CONFIG_SPUC_DIAG_UDP_RX`.
- **Sin cambios** de buffers (`UDP_RECVMBOX` sigue en 6), prioridades, afinidades ni reproducción.
- **Validación offline** como en 2K.6e/2K.6f: OFF ≡ 2K.6f, TSan del anillo y revisión de código
  máquina sin FPU.

**Protocolo.**
- 3 arranques de día (12–17 h) y 3 de noche (≥ 21 h), con el mismo guion de 2K.6f y un reset por
  arranque.
- En al menos un arranque diurno, si es posible, una captura 802.11 en modo monitor en el canal 6
  con un segundo equipo, o una captura en el router.

**Decisión.**
1. Si de día dominan los **huecos tras cola llena**, la pérdida ocurre en la placa por llegadas
   agrupadas. El siguiente experimento cambiaría **una sola variable**:
   `CONFIG_LWIP_UDP_RECVMBOX_SIZE` de 6 a 32, por ejemplo, manteniendo todo lo demás.
2. Si dominan los **huecos con el lector esperando**, el paquete no llegó al socket. La captura
   externa decide entre radio (reintentos y tramas no confirmadas) y origen (el AP no transmite
   durante el hueco). Ningún cambio en la placa recuperaría esos paquetes; como mucho se podría
   mitigar la percepción con un jitter buffer o PLC, en un experimento aparte.
3. Si son frecuentes los **huecos por lectura tardía**, el experimento sería la prioridad de
   `udp_receive`, como variable única.

Una noche sin pérdidas y un día con pérdidas confirmarían el factor horario, pero no su origen. Para
atribuir la responsabilidad al servidor, a la red o a la antena hace falta la medida externa.

## 8. Conclusión

- **Hechos:**
  - las pérdidas son reales, no desorden (`old` = 0);
  - preceden a la entrega a Opus;
  - siguen la **hora del día**, de forma consistente en 15 sesiones y 3 días;
  - **no** dependen de la versión de firmware, de la carga de CPU ni de la colocación de
    `opus_codec`.
- **Sin determinar:** si se pierden antes de la placa (origen o radio) o en el buzón de 6 del
  socket ante llegadas agrupadas. El firmware actual no permite distinguirlo; la instrumentación del
  §6 sí, y la medida externa separaría la radio del origen.
- **No se atribuye** a la versión 2K.6f: su única sesión fue diurna.
