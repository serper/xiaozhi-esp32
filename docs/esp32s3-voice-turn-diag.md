# SPuC Voice — Diagnóstico del final de turno (P5/P6, solo observación)

**Estado.** Diseño e implementación validados offline. No instalado, sin commit. Rama
`dev/spuc-turn-diag`, creada desde `79225b98` (shadow-gate instalado como `74e79ce6…`).
Flag `CONFIG_SPUC_TURN_DIAG`, desactivado por defecto, independiente de `CONFIG_SPUC_SHADOW_GATE`.

**Objetivo.** Saber qué puede ver el dispositivo alrededor del final de un turno de Speaking para
distinguir, con datos y no con suposiciones, los cortes espontáneos del servidor de los turnos
largos sin corte y de los episodios con STT inesperado. Lo que decide el servidor y por qué queda
fuera de alcance: solo se registra lo que llega al equipo, lo que sale de él y cuándo.

## 1. Qué no cambia

- La entrada del AFE, AEC, NLP, SE/BSS, VAD, WakeNet, EPWT60 y la lógica P4.
- El PCM que llega a Opus, la codificación, las colas, los paquetes, las secuencias y la cadencia.
  Los ganchos de audio se ejecutan **después** de entregar las tramas al codificador o de
  preparar el bloque para el AFE, y solo leen.
- El protocolo: ningún mensaje nuevo, ningún cambio en `Protocol`, MQTT/UDP ni WebSocket. Los
  ganchos de transporte solo marcan instantes.
- Las políticas del shadow-gate: `main/audio/shadow_gate.h` es idéntico a `79225b98` (test).
- La configuración: el flag está apagado por defecto y ninguna variante de `config.json` ni
  `build-options.json` lo activa.

## 2. Mapa de eventos que pueden terminar Speaking (entregable A)

| Evento | Dónde (código) | Transporte | Resultado local | Qué registra `td` |
|---|---|---|---|---|
| JSON `tts` `state=stop` | `application.cc`, `OnIncomingJson` → `Schedule` | ambos | Speaking → Listening (Idle si ManualStop) | `td-ev k=tts_stop` (llegada, estado leído, `rxage`) y `k=state 6→5` (o 6→3) en `main` |
| `goodbye` del servidor con `session_id` coincidente | `mqtt_protocol.cc` → `Schedule(CloseAudioChannel(false))` | MQTT | canal cerrado → Idle | `k=goodbye`, después marca `close kind=2` y `k=state 6→3 close=2 cage=…` |
| `goodbye` con otra sesión | `mqtt_protocol.cc` | MQTT | se ignora | `k=goodbye` sin marca `close kind=2` ni transición posterior |
| Desconexión WebSocket | `websocket_protocol.cc`, `OnDisconnected` | WS | canal cerrado → Idle | marca `close kind=3`, transición con `cage` |
| Caída de red (Wi-Fi) | `HandleNetworkDisconnectedEvent` → `CloseAudioChannel()` | ambos | Idle | `k=net_down`, transición; marca `close kind=1` (MQTT) o `kind=3` (WS, si el socket notifica la desconexión) |
| Error de protocolo / timeout | `OnNetworkError` → `MAIN_EVENT_ERROR` → Idle + alerta | ambos | Idle | `k=net_error`, transición |
| Timeout de canal (120 s sin mensajes) | `Protocol::IsTimeout`, consultado por `IsAudioChannelOpened()` | ambos | el canal se considera cerrado en la siguiente comprobación | sin evento propio: `rxage` y huecos de `rx` muy largos; transición posterior |
| Caída del broker MQTT | `mqtt_->OnDisconnected` | MQTT | reconexión programada | `td-mark k=broker_down` |
| Abort local (wake word en Speaking, botón, `StartListening`) | `AbortSpeaking` | ambos | envía `abort` al servidor | `k=abort reason=…` en `main` |
| Reinicio / OTA | sistema | — | arranque | se pierde el contexto (solo la captura UART lo ve) |

Cierres de canal: `kind=1` = cierre local con `goodbye` enviado; `kind=2` = cierre sin `goodbye`
(tras uno del servidor); `kind=3` = WebSocket desconectado.

**Orden respecto a los resets de sesión.** En un `tts stop` normal la secuencia es causal y
siempre la misma: llegada del JSON (tarea de control) → `Schedule` → transición en `main` →
`UpdateActiveState()` → `ResetInputSession()` (con `CONFIG_SPUC_ASYNC_CAPTURE`) → reset servido
en `audio_afe` (StreamTrace: unos 36 ms después de la transición; primer fetch nuevo unos 137 ms
después). El reset **sigue** a la transición y no la provoca. Efecto observable: unos 100–140 ms
de uplink se descartan justo después de cada `tts stop`. En `td`, el reset se cuenta por bin
(`rst=` en el encabezado del volcado) con resolución de 100 ms; la transición y el `tts stop`
llevan su instante exacto. Los tres relojes son `esp_timer`.

## 3. Cortes espontáneos sin STT frente a STT inesperado (entregable B)

**Datos disponibles (D2, shadow-gate, 30/11).** 13 periodos de Speaking. 9 cortes claros a mitad
de frase por `tts stop` del servidor (S1, S3, S6–S9, S11–S13), todos con las tres puertas
simuladas cerradas y VAD local ≤ 96 ms o nulo en el intervalo previo; el siguiente STT llegó 4,9–
15,6 s después y fue el «continúa» del usuario (10 B). S2, S5 y S10, indeterminados. La
interrupción voluntaria S4 tuvo VAD de 640 ms, abrió p0 y p1/p2 antes del `stop` (310–520 ms
antes) y produjo un STT de 20 B 1,43 s después del `stop`. Sin asociación con los episodios P4
(4/9 frente a un 50 % de base). Con `rel1` (23:02): corte del servidor a los 72 s con STT de 8 B
(como L6).

**Lectura.** Son dos fenómenos distintos con los datos actuales:

| | Corte espontáneo sin STT | Episodio con STT inesperado |
|---|---|---|
| VAD local antes del `stop` | nulo o ≤ 96 ms | presente (S4: 640 ms) o desconocido (L6, 23:02: sin VAD registrado en `rel1`) |
| STT | ninguno hasta que habla el usuario (≥ 4,9 s) | corto (8–20 B) en ≤ 1,5 s |
| Hipótesis compatibles | fin de la generación o del flujo TTS en el servidor; límite de duración/tokens; error interno; VAD del servidor disparado por eco residual que no produce texto | el servidor transcribe algo del uplink durante Speaking: voz real, eco residual o ruido |
| Lo que lo distingue localmente | `rxage` en el `stop` (el audio dejó de llegar mucho antes o justo antes), `rx1s`, frase en curso (`sent=edad/len/rx`), energía de `m1/m2/rf/out` y `vad` en −3 s…0 | lo mismo y, además, si hubo energía en `out` (salida del AFE, lo que va al uplink) sin VAD local |

Ninguna de las hipótesis del servidor se puede confirmar desde el equipo. Lo que sí se puede
medir es si el downlink se había agotado antes del `stop` (sugiere que el servidor terminó de
generar y el `stop` es «natural» aunque la frase quede cortada), si el `stop` llega con audio
todavía fluyendo (sugiere una interrupción decidida en el servidor) y si el uplink llevaba energía
en la salida del AFE en el último segundo.

## 4. Instrumentación (entregable C)

**Series por bin de 100 ms, 16 s de historia (`main/audio/turn_diag.h`):**

| Serie | Fuente | Tarea | Contenido |
|---|---|---|---|
| `m1`, `m2`, `rf` | `StageBlock`, bloque entregado al AFE | `audio_input` | suma exacta de cuadrados (dBFS en el informe) |
| `out`, `vad` | `HandleVoiceResult`, tras el bucle de tramas; `ApplyPendingReset` | `audio_afe` | energía de la salida del AFE, ms con VAD local, fetches, resets servidos |
| `rx` | `OnIncomingAudio` | recepción del transporte | paquetes TTS, bytes, mayor hueco, primer/último instante en el bin |
| `up` | bucle `MAIN_EVENT_SEND_AUDIO` | `main` | paquetes entregados a `SendAudio`, bytes, fallos, mayor hueco |

No se guarda ninguna muestra ni ningún paquete: solo sumas y contadores. Los bins de entrada usan
el instante de captura del bloque; los de salida del AFE, el instante del fetch (incluye la
latencia del AFE, decenas de ms): sirven para correlacionar, no para alinear con precisión.

**Eventos (dos anillos SPSC de 64):**
- control (tarea de mensajes del transporte): `tts_start`, `tts_stop`, `sentence` (longitud del
  texto en bytes), `tts_other`, `stt` (longitud), `llm`, `mcp`, `json` (código de tipo),
  `goodbye` (sin leer el identificador de sesión: la coincidencia se ve por la marca
  `close kind=2` y la transición a Idle que la siguen). Cada uno lleva el estado leído a la
  llegada y `rxage`, los ms desde el último paquete TTS;
- local (solo la tarea `main`, registrada en `Application::Initialize`): transiciones (antiguo,
  nuevo, modo de escucha, tipo y edad de la última marca de cierre), `abort` (motivo),
  `net_error`, `net_down`. Las transiciones hechas desde otra tarea (activación, portal Wi-Fi) no
  se encolan; solo se guarda la última (`fst=`).

**Anclas y volcados.** El reportero (D2K2, prioridad 0, cada 5 s) recorre los dos anillos en orden
temporal, imprime `td-ev` y crea un ancla en cada `tts_stop`, `stt`, `goodbye`, fin de Speaking y
evento de red, más una de **control** cada 10 s de Speaking continuo sin otra ancla (con Speaking
durante toda la ventana previa). Las anclas a menos de 1 s se fusionan (`why` es una máscara: 1
stop, 2 stt, 4 goodbye, 8 fin de Speaking, 16 red, 32 control). Cola de 4 anclas; como máximo 2
volcados por informe; un ancla cuya ventana previa ya no está en la historia se descarta y se
cuenta (`late`).

**Formato.**
- `td-snap t= why= st= spk= rxage= rx1s= gap2s= sent=edad/len/rx rxc= rst= fail= delay= b0= n=41 at=30`
  y siete líneas `td-m1|m2|rf|out|vad|rx|up t= v=…` con 41 valores (−3 s … +1 s, el ancla en el
  índice 30). `x` = sin datos en ese bin, `e` = sobrescrito, `?` = lectura incoherente, `c` = bin
  de `rx` sospechoso (§6). `rxc` = bins de `rx` sospechosos en la ventana; si alguno cae en su
  intervalo, `rxage`, `rx1s`, `gap2s` y el último campo de `sent` valen −1.
- `td-ev …`, `td-mark k=close kind= t=`, `td-mark k=broker_down t=`.
- `td t= st= spk= ev= pend= drop= fst= anch=hechas/volcadas/fusionadas/tarde/llenas torn= in=n/sum_us/max_us
  afe=n/sum_us/max_us rx=paquetes/bytes up=paquetes/fallos rxsw=cambios/solapes`.
- `td-hwm udp=actual/mínimo n=tareas mqtt=…` (con `CONFIG_SPUC_AFE_RECOVERY_EPISODE`): bytes de
  pila nunca usados de `udp_receive` (la menor de las vivas y la menor desde el arranque), número
  de `udp_receive` vivas y `mqtt_task`, de la instantánea de tareas que el informe ya toma.

Las políticas simuladas no se duplican: si `CONFIG_SPUC_SHADOW_GATE` también está activo, sus
líneas `sg-ev` llevan el mismo reloj y se correlacionan offline.

## 5. Observable localmente frente a decisiones del servidor

| Observable en el equipo | Solo lo sabe el servidor |
|---|---|
| Instante de llegada de cada `tts`/`stt`/`goodbye` y el estado local en ese momento | Por qué se envía el `stop` (fin de generación, límite, error, barge-in) |
| Si el audio TTS seguía llegando (`rxage`, `rx1s`, `gap2s`) | Si quedaban frases sin sintetizar o sin enviar |
| Longitud de la frase en curso y paquetes recibidos desde su comienzo | El texto, el final real de la frase y su duración prevista |
| Energía de m1/m2/referencia/salida del AFE y VAD local | Qué detectó su VAD/ASR en el uplink |
| Paquetes de uplink entregados y fallos de envío locales | Qué paquetes llegaron, con qué retardo y en qué orden |
| Cierres de canal y su tipo; caídas de red y del broker | Por qué cerró la sesión el servidor |

El final de una frase TTS no se señaliza: solo se infiere por el siguiente `sentence_start`, el
`stop` o los huecos del downlink.

## 6. Concurrencia, registro y privacidad

**Productores y lector.** Cada serie de bins tiene un productor: `audio_input` (entrada),
`audio_afe` (AFE), `main` (uplink) y la tarea receptora del transporte (`rx`, ver más abajo). El
anillo de control lo produce la tarea de mensajes del transporte; el local, solo `main`. El único
lector es el reportero D2K2. Ningún productor usa locks, reservas ni log; solo se usan `load`,
`store` y barreras sobre atómicos de 4 bytes o punteros (sin RMW, CAS, `exchange`, `fetch_*` ni
atómicos de 64 bits). Los búferes (19 584 B) se reservan una vez en PSRAM al arrancar el
reportero y se publican con un `store` release que los productores leen con acquire.

**Seqlock de bins (P1).** Cada ranura guarda un contador `seq`, el número de bin y las palabras
del registro, todos atómicos.
- Escritor (uno por anillo): lee su propio `seq` anterior (es el único que lo escribe; carga y
  almacenamiento normales, no RMW), almacena `impar = (seq + 1) | 1` (relaxed), ejecuta una
  barrera release, almacena el bin y las palabras (relaxed) y por último `impar + 1` con release.
  Los valores de `seq` crecen estrictamente (impar, par, impar…) y nunca dependen del bin.
- Lector: `s1 = seq` (acquire); rechaza impar; `0` = nunca escrito; lee el bin y las palabras
  (relaxed); barrera acquire; `s2 = seq` (relaxed). Acepta solo si `s1 == s2` (par, distinto de 0);
  si no, reintenta (3 veces) y cuenta `torn`.
- **Garantía (modelo C++).** Si se acepta con `s1 = s2 = e_k` (el par de la actualización k):
  (a) `s1` lee el almacenamiento release de `e_k`, que sincroniza con la carga acquire; todas las
  palabras de k suceden antes de las lecturas, y por coherencia ninguna lectura devuelve un valor
  anterior a k. (b) Si alguna lectura devolviera una palabra de una actualización j > k, la
  barrera release de j (posterior a su `impar_j`) sincroniza con la barrera acquire del lector
  (regla barrera–barrera de [atomics.fences]); `impar_j` sucede antes de `s2`, que debe leer
  `impar_j` o un valor posterior, nunca `e_k`: se rechaza. Por tanto, un registro aceptado
  procede de una sola actualización y su bin es el de esa actualización.
- Supuestos: un único escritor por anillo y que no haya 2³¹ actualizaciones de la misma ranura
  durante una lectura (el contador da la vuelta en 2³² valores; en la vuelta, un `seq` 0 se lee
  como «nunca escrito» durante una actualización). El defecto anterior (sello `2·bin+1`/`2·bin+2`,
  repetido en cada actualización del mismo bin) permitía aceptar palabras de dos actualizaciones;
  se reprodujo en el host y está corregido.

**`rx` y receptores solapados (P2).** Con las rutas actuales, todos los poseedores del socket UDP
y todas las llamadas a `CloseAudioChannel()` se ejecutan en `main`, y el destructor del socket
espera a que termine la tarea receptora antigua antes de que `main` pueda abrir otro canal. Dos
tareas receptoras **solo pueden coexistir si se agota la espera de 10 s del destructor**, lo que
además deja un uso tras liberar en el transporte (incidencia independiente, sin corregir:
`docs/esp32s3-voice-transport-teardown-incident.md`). Para que el diagnóstico no añada una carrera
en ese caso:
- todos los acumuladores de `rx` son palabras atómicas (relaxed): la carrera de datos que existía
  sobre ellos desaparece aunque escriban dos tareas;
- cada llamada lleva la tarea que recibe; si cambia y la anterior recibió hace menos de 1 s
  (`kRxHandoverMs`), los bins `b−1…b+1` se marcan como sospechosos; la comprobación se repite
  al terminar la actualización, por si otra tarea tomó el relevo mientras tanto;
- los bins sospechosos se imprimen como `c` y las métricas de `rx` que los incluyen salen como −1;
  `rxsw=cambios/solapes` cuenta los cambios de tarea;
- con dos escritores el seqlock de `rx` pierde su garantía (el contador puede repetirse); el
  escritor fuerza la paridad, de modo que la ranura vuelve a ser legible en cuanto queda uno.

Límites: la marca no garantiza detectar todos los solapamientos (heurística temporal de 1 s; un
traspaso legítimo de menos de 1 s también se marca, de forma conservadora); el solapamiento de
receptores sigue siendo posible y el uso tras liberar del transporte no se corrige aquí. La
completitud de la marca se apoya en el orden de memoria del ESP32-S3; en C++ solo se garantiza la
ausencia de carrera de datos.

**Listener (P4).** `listening_mode_` pertenece a `main`: el gancho solo lo lee cuando la
transición la hace la tarea propietaria registrada en `Initialize()` (misma tarea que `Run()`).
Las transiciones de otras tareas (activación, portal Wi-Fi) no lo leen, no se encolan y solo dejan
el último estado en `fst=`.

**Goodbye (P5).** El gancho no lee `session_id_` (también lo escribe `main`); el evento ya no
lleva el campo «coincide». La coincidencia se reconoce por la marca `close kind=2` y la
transición a Idle que la siguen.

**Otras palabras compartidas.** Estado, marca de cierre, caída del broker y `fst` tienen varios
escritores: un `store` de 4 bytes, gana el último. Anillos de eventos SPSC: la ranura se escribe
antes del `store` release de la cabeza y se lee tras su carga acquire; el productor solo
reutiliza una ranura después del `store` release de la cola que hace el lector tras copiarla.

**Qué garantiza cada cosa.**
- Modelo C++: ausencia de carreras de datos; seqlock con un escritor (argumento anterior); SPSC;
  publicación de los búferes. El puntero `storage` del reportero se escribe antes de crear la
  tarea D2K2 (garantía de FreeRTOS, no de C++).
- Código generado para ESP32-S3 (objetos y ELF): cada acceso atómico es `l32i`/`s32i` con `memw`,
  las barreras son `memw`, ninguna llamada a `__atomic_*`, ni `s32c1i`, ni `rsil`, ni secciones
  críticas, mutex o semáforos en los ganchos.
- Pruebas en x86 (orden TSO): consistencia del seqlock con actualizaciones repetidas del mismo
  bin, SPSC, productores concurrentes, cambios de productor de `rx`, sin informes de UBSan ni TSan.
  TSan no modela `atomic_thread_fence` y x86 no reordena como un procesador débil.
- Sin verificar hasta ejecutar en el equipo: temporización real entre tareas y núcleos, coherencia
  de PSRAM bajo carga, pilas reales, el agotamiento de la espera de 10 s.

**Privacidad.** Nunca se registra PCM, audio codificado, texto de STT/TTS ni el identificador de
sesión: solo longitudes, tamaños, tiempos y códigos. Las líneas `ESP_LOGI` que ya existían
(`<< texto`, `>> texto`, `goodbye session_id`) no son de este diagnóstico; las sigue tratando la
captura redactada.

**Corrección anterior (revisión).** El anillo local lo registra explícitamente `Initialize()`
antes de añadir el listener (antes se asignaba a la primera tarea que registraba una transición,
que podía ser la de activación).

## 7. Presupuesto de recursos (entregable D)

Medido en las compilaciones A (shadow-gate) y B (shadow-gate + turn-diag) con P1–P5. Las pilas son
**estimaciones estáticas** (`-fstack-usage` y `entry a1, N` del ELF), no mediciones.

| Recurso | Valor | Fuente |
|---|---|---|
| Flash | +10 800 B de `.bin` (2 652 160 → 2 662 960); `.text` +9 964, `.rodata` +848 | `esp_idf_size`, A frente a B |
| Partición | 0x165dd0 B libres (36 %) de 0x3f0000 | log de compilación de B |
| SRAM interna | +32 B de `.bss` | `esp_idf_size` |
| PSRAM | 19 584 B (`State` 18 912 + `Reporter` 672); antes de P1–P5, 16 384 B (+3 200 B: palabra de bin por ranura y marcas de `rx`) | `sizeof` compilado para el target |
| Pila `audio_input` | `StageBlock` 48 → 80 B; más `SumSq`/`Publish`/`Add` (32 B, hojas): cota +64 B | `.su`, ELF |
| Pila `audio_afe` | `HandleVoiceResult` (80 B) y `ApplyPendingReset` (96 B) sin cambio; `OnAfeOutput` 32 → `PublishAfe` 64 B: cota +96 B tras los callbacks | `.su`, ELF |
| Pila `main` | listener 32 → 64 B (+ `LocalOwner`/`Push` 32 B); `OnSend` 64 → `Publish` 32 B | `.su`, ELF |
| Pila `mqtt_task` (4 096 B) | `OnCtrl` 48 → `Push` 32 B: cota +80 B | `.su` |
| Pila `udp_receive` (3 072 B) | lambda 48 → 64 B; `OnRx` 64 → `Publish`/`Add`/`MarkRxSuspect` 32 B: cota +112 B | `.su`, ELF |
| Pila D2K2 | ruta más profunda nueva `ReporterTask` 144 → `Report` 160 → `td::Report` 320 → `Series` 96 → `snprintf` 112 B; frente a la ruta de `sg::Report` (… 96 → `Put` 80 → `vsnprintf` 96 B): unos +256 B. Con el mínimo físico anterior de 2 296 B libres se esperan unos 2 040 B si la ruta del shadow-gate era la más profunda (los marcos de printf en ROM no se ven) | `.su`, ELF |
| Medición de pila (P3) | sin recorrido nuevo: lee la instantánea de `uxTaskGetSystemState()` que `PutCpu()` ya toma (FreeRTOS calcula ahí la marca de todas las tareas); un bucle de ≤ 64 tareas y una línea de log en el reportero; 4 B de estado | código |
| CPU `audio_input` | unos 2 700 ciclos por bloque de 10 ms (~11 µs, ~0,1 % de un núcleo), más `BinOf` y dos `esp_timer_get_time` | desensamblado, estimación |
| CPU `audio_afe` | unos 2 800 ciclos por fetch de 512 muestras (~12 µs cada 32 ms) | estimación |
| CPU `rx` | unos 20 accesos atómicos más por paquete TTS (unos 16 paquetes/s) | estimación |
| CPU reportero | `log10` en doble precisión por software: unos 164 valores por volcado, varios ms a prioridad 0 | estimación |

Mediciones reales pendientes de ejecutar en el equipo: `hwm` (incluida `td-hwm`), `in=`/`afe=`
(n/suma/máximo, µs) y el mínimo de D2K2.

## 8. Validación offline (30/11/2026, ESP-IDF v6.0.3 `90f35139`, con P1–P5)

- **Suite completa** (`python3 -m unittest discover -s scripts/tests`, entorno IDF): 488 tests,
  OK, 5 omitidos por dependencias del host (cabeceras de cJSON/mbedTLS para `test_mcp_server` y
  `test_protocol_capabilities`, numpy/Pillow, OpenSSL). Ninguno de turn-diag ni de shadow-gate.
  Una ejecución anterior falló una vez en `test_spuc_lcd_refresh` (aserción de temporización de
  su driver de hilos, sin relación con estos archivos); 15 repeticiones aisladas y la ejecución
  completa final pasaron.
- **Sanitizadores** (`turn_diag_driver.cc` y `shadow_gate_driver.cc`, `-O1` y `-O2`): UBSan y
  ThreadSanitizer sin informes. TSan no modela `atomic_thread_fence`.
- **Seqlock con actualizaciones repetidas del mismo bin** (escritor y lector concurrentes):
  test de modelo y sonda de la auditoría (3 × 30 millones de escrituras): 0 registros mezclados
  aceptados; antes de P1, 1 000 en cada ejecución.
- **Tests de modelo (sintéticos):** energías frente a un cálculo exacto (fondo de escala a
  −80 dBFS, ±1 dB), AFE, `rx`/`up`, seqlock, SPSC, seis productores y el reportero en hilos, turno
  cortado tras agotarse el downlink, STT, ventanas de control, anclas, marcas de cierre, orden
  temporal de los anillos, propietario del anillo local, y en `rx`: traspaso tras una pausa sin
  marca, cambio de tarea en menos de 1 s con 3 bins `c` y métricas −1, `rxsw=3/2`, dos productores
  realmente concurrentes y lectura correcta de la ranura cuando vuelve a haber un solo escritor.
- **Contratos:** los anteriores más P1 (orden exacto del escritor y del lector, sello no derivado
  del bin), P2 (acumuladores `rx` solo atómicos, comprobación antes y después, `c`/−1/`rxc`/
  `rxsw`, tarea pasada desde la aplicación), P3 (línea `td-hwm` sobre la instantánea existente, sin
  recorrido ni reserva nuevos), P4 (`listening_mode_` solo con la tarea propietaria) y P5 (el
  gancho del `goodbye` no lee `session_id_`). Comprobado que quitar la barrera release del
  escritor, leer `listening_mode_` sin condición o quitar la comprobación posterior de `rx` hace
  fallar el test correspondiente.
- **`test_shadow_gate.py`:** su comprobación «sin el flag del shadow-gate, los archivos son
  idénticos a `bae533b`» elimina también los bloques `CONFIG_SPUC_TURN_DIAG`; los bloques del
  shadow-gate siguen siendo la única diferencia permitida frente a `bae533b`, y `test_turn_diag.py`
  exige que los de turn-diag sean la única diferencia frente a `79225b98`.
- **Compilaciones** (configuración de release + `tmp/p4extra.txt` + `CONFIG_SPUC_DIAG_2K2=y`
  `CONFIG_SPUC_SHADOW_GATE=y`; B añade `CONFIG_SPUC_TURN_DIAG=y`), desde las mismas fuentes, sin
  avisos:
  - `sdkconfig` A frente a B: solo la línea del flag. A frente al candidato instalado
    (`ed667753…`): solo el comentario por defecto del flag nuevo.
  - A frente al candidato instalado (`2a9315d4…`): mismo tamaño (2 652 160 B) y mismas funciones;
    5 difieren únicamente en constantes `__LINE__`.
  - Objetos A frente a B: solo cambian los seis objetos con ganchos (más los metadatos de
    compilación) y, dentro de ellos, solo las funciones con gancho y las nuevas `turndiag::`.
  - Reubicaciones por función: las únicas llamadas nuevas a log/heap son el arranque del
    reportero (`heap_caps_calloc` + 2 logs), su impresión y la línea `td-hwm`; ninguna a
    `__atomic_*`, secciones críticas, mutex ni semáforos. `State::OnRx` solo llama a `Add`,
    `Publish`, `MarkRxSuspect` y a la división de 64 bits de libgcc.
  - `s32c1i` y `rsil`: 0 en los objetos de `main` de A y B; en el ELF, iguales en secciones de
    código (22/20). `memw` +105 en los objetos (accesos atómicos y barreras).
  - Desensamblado de `BinRing::Publish`/`Read`: escritor `l32i seq` → `s32i impar` → `memw` →
    `s32i bin` → `s32i` palabras → `memw` → `s32i par`; lector `l32i seq` → paridad →
    `l32i bin`/palabras → `memw` → `l32i seq` → comparación.
  - A nivel de ELF aparecen falsas diferencias en funciones cuyo objeto es idéntico (relleno de
    alineación y palabras de los pools de literales); se comprobó desensamblando desde el símbolo.

## 9. Riesgos (entregable E)

- Pila de `udp_receive` (3 072 B): cota estática +112 B; su margen real solo se conocerá con
  `td-hwm` en el equipo.
- Pila de D2K2: cota estática unos +256 B frente a la ruta del shadow-gate (mínimo físico anterior
  2 296 B libres).
- Coste real por bloque/fetch desconocido hasta medirlo (`in=`, `afe=`).
- Receptores solapados: solo si se agota la espera de 10 s del destructor del socket; el
  diagnóstico no tiene carrera y marca los bins, pero la heurística de 1 s no garantiza detectarlo
  todo. El uso tras liberar del transporte sigue abierto
  (`docs/esp32s3-voice-transport-teardown-incident.md`).
- Volumen de UART: hasta 2 volcados de 8 líneas y 32 eventos por informe; con el shadow-gate y el
  resto de D2K2 aumenta la carga del reportero de prioridad 0. Un informe tardío no pierde datos
  mientras la historia (16 s) cubra la ventana; si no, `late`.
- Granularidad de 100 ms en las series; la latencia del AFE desplaza `out`/`vad` respecto a
  `m1`/`m2`/`rf`.
- Las longitudes de texto son metadatos del contenido; si se considera necesario, pueden
  cuantizarse o retirarse sin cambiar el resto.

## 10. Protocolo propuesto para una validación física futura (no autorizada)

**Imagen.** Variante B compilada desde esta rama una vez revisada y con commit. Instalación como
`rel1`/shadow-gate: una sola escritura en `0x20000` con `verify-flash` y lectura de vuelta,
regiones protegidas idénticas; recuperación a `74e79ce6…` (shadow-gate) o `8227cfad…` (`rel1`).
Separada de la validación de 120 s de `rel1`.

**Sesiones (captura redactada, hora de cada paso).**
1. 5 min en Idle: línea `turn diag: 19584 B in PSRAM`, `td` sin `drop`/`torn`, `hwm` de todas las
   tareas y `td-hwm`.
2. Tres TTS largos (≥ 2 min) sin hablar: ventanas de control y cortes espontáneos que aparezcan.
3. Repetición del D2 (pedir narración larga y decir «continúa» tras cada corte).
4. Diez interrupciones voluntarias anotadas (voz normal, suave, a 2–3 m, órdenes cortas).
5. Incidencias espontáneas con STT corto (tipo L6 / 23:02).

**Análisis offline.** Por ancla: `rxage`, `rx1s`, `gap2s`, frase en curso, energía y VAD en
−3 s…0, `rst`, `fail`; comparar cortes sin STT, STT inesperado y ventanas de control. Sin
atribuir causas del servidor.

**Paradas.** `Tmr Svc`, `audio_afe`, `udp_receive` o D2K2 con menos de 512 B libres; panic/WDT;
cascada P4; `drop` o `torn` sostenidos; `late` en cada informe; regresión audible.
