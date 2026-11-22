# Fase 2K.5 — desacoplar las actualizaciones visuales del procesamiento de audio (offline)

**Estado.** Candidata validada en host y compilación. El dispositivo sigue con 2K.4 (`26db91f9…`)
y la incidencia MMR de 2K.4 sigue abierta. No se ha tocado el dispositivo: no se abrió la UART, no
se escribió nada ni se reinició. Tampoco hay commit, merge ni push.

**Candidata vigente (tras la revisión final, sección 9):**
`spuc-s3-n16r8-dualmic-st7789-2k5-lvgl-content`, en
`tmp/phase2k5-evidence/artifacts/build/xiaozhi.bin` (2 626 992 B).
SHA-256: **`4558d97c2e3a3bea5808804c514b896ad0b436d3a2c1b5bb3b7412dabf9764de`**.

Sustituye a la primera candidata `b4aaaa43…` (2 627 120 B), cuyas evidencias se conservan en
`tmp/phase2k5-evidence/superseded-b4aaaa43/` y `artifacts-superseded-b4aaaa43/`. Las secciones 1–8
describen esa primera candidata; los cambios y los resultados nuevos están en la sección 9.

## 1. Análisis previo: inventario de escrituras de pantalla desde la tarea principal

La SPuC usa el estilo de mensajes por defecto (`CONFIG_USE_DEFAULT_MESSAGE_STYLE=y`). Con ese
estilo la pantalla tiene un solo hueco para cada cosa:

- una etiqueta de estado, sobre la que puede aparecer una notificación temporal;
- una emoción;
- una línea de chat. `SetChatMessage(role, …)` reemplaza el texto sea cual sea el rol (no hay
  historial de burbujas como en el estilo WeChat).

Cada hueco es un registro: solo se ve su último valor. Entre huecos distintos el orden no cambia el
resultado. Hay tres excepciones:

1. el estado y la notificación comparten la etiqueta: `SetStatus` oculta una notificación anterior;
2. `AddTextGlyphs` tiene que ir justo antes del `SetChatMessage` que usa esos glifos (con glifos
   vacíos libera la caché);
3. `RemoveChatMessage` borra el texto solo si coincide con el que se está mostrando.

| Ruta | Origen y tarea | Huecos | Orden necesario | Espera en 2K.4 | ¿Coalescible? | 2K.5 |
|---|---|---|---|---|---|---|
| Subtítulo TTS `sentence_start` | MQTT → `Schedule` (main) | glifos y chat | glifos → texto; respecto a la transición de estado | **hasta ~260 ms** (episodios de 386 y 925 s) | Sí, gana el último; los anteriores ya no se verían | modelo |
| Texto del usuario `stt` | MQTT → main | glifos y chat | ídem | hasta ~250 ms | Sí | modelo |
| Emoción `llm` | MQTT → main | emoción | después del neutral de la transición (2K.4) | hasta ~180 ms | Sí | modelo |
| Mensaje `custom` | MQTT → main | chat | — | bloqueante | Sí | modelo |
| `Alert` (error, alerta del servidor) | main (`MAIN_EVENT_ERROR`), MQTT → main | estado, emoción y chat | debe verse | bloqueante | **No conviene**: es un aviso | modelo con barrera (segundo lote) |
| `DismissAlert` | **tarea MQTT** (`OnConnected`) | estado, emoción y chat | después de la alerta | bloqueante | Sí | modelo (seguro desde cualquier tarea) |
| Visuales de estado (2K.3/2K.4) | main | estado, emoción y chat | programa | ≤ 10 ms | Sí | modelo (`DrawStateVisuals` escribe en él) |
| Limpieza de chat al cerrar | main | chat | antes de los visuales de Idle | — | Sí | modelo |
| Notificación de versión y chat al activar | main | notificación y chat | — | bloqueante | Sí | modelo |
| Pista de arranque y su retirada | main | chat (y retirada condicional) | después de los visuales de Idle | bloqueante | Sí | modelo |
| Subtítulos de notificación (`notify`) y su borrado | `notify_player` → main | chat | — | bloqueante | Sí | modelo |
| Notificación de modo AEC | main | notificación | — | bloqueante | Sí | modelo |
| Barra de estado (tick) | main | estado (reloj) e iconos | después de los visuales pendientes | intento sin espera (2K.4) | — | sin cambios (un intento por tick) |
| Arranque, red, OTA, `UpdateStatusBar(true)`, MCP (tema, vista previa, captura) | main / MCP | varios | — | bloqueante | — | **sin cambios**: fuera de la conversación, raros |
| Ocultar la notificación al vencer | tarea esp_timer | estado | — | bloqueante | — | sin cambios (riesgo residual, sección 7) |

**Contenido que debe conservar su secuencia:** la alerta frente a lo que venga después. Todo lo
demás es sustituible por el valor más reciente, porque el hueco solo muestra el último valor.

**Contenido obsoleto:** el que llega de una sesión que ya terminó y entra en la cola de `Schedule`
después del Idle. Por ejemplo, un subtítulo que el servidor envía junto al `goodbye`. En 2K.4 ese
subtítulo se pinta encima de la pantalla de reposo; el host lo reproduce: `final_chat=old`.

## 2. Diseño

### Modelo de pantalla (`main/display/screen_updates.h`)

Es un modelo de último valor. Cada lote tiene un estado, una notificación (con su orden respecto al
estado), una emoción y una operación de chat (`Set`, `Clear` o `RemoveIf`) con su carga de glifos.

- **Escritores:** cualquier tarea, con un `std::mutex` interno que solo copia cadenas. **Nunca**
  toman el lock LVGL.
- **Dibujo:** `ApplyTo()` lo llama quien ya tiene el lock de pantalla:
  - el temporizador LVGL de 50 ms de 2K.4, en `taskLVGL`;
  - el intento de la tarea principal (10 ms en las transiciones, como 2K.3/2K.4; intento puro de
    0 ticks tras las escrituras de contenido);
  - el tick.

  `ApplyTo()` saca el lote más antiguo bajo el mutex y lo dibuja fuera de él, en este orden: glifos
  y chat, estado, notificación posterior y emoción.
- **Barrera de alerta:** `Alert()` cierra su lote. Lo que se escriba después va a un segundo lote,
  que se dibuja en la siguiente aplicación, así que la alerta queda al menos un frame en pantalla.
  - **Capacidad: 2 lotes.** La alerta es el único contenido que no se puede reducir al último
    valor, y basta con conservar una.
  - **Saturación:** si llega una tercera generación con dos lotes en cola, se funde en el segundo y
    se cuenta en `vcoal`. Nunca se pierde nada sin contarlo, y la memoria está acotada: dos lotes
    de tres cadenas y una carga de glifos.
  - No es una cola: no hay `deque`, `list` ni `push_back`, y un test de contrato lo comprueba.
- **Sesión visual:** `visual_session_` avanza en cada transición a Idle o Connecting. Los
  callbacks de protocolo (`stt`, `sentence_start`, `llm` y `custom`) capturan la sesión al
  **recibir** el mensaje, en la tarea MQTT. Si cuando el main lo ejecuta la sesión ya terminó, se
  descarta y se cuenta en `vstale`.

### Integración (`CONFIG_SPUC_MAIN_LVGL_UI_CONTENT`, default `n`)

- **Macros de las 12 escrituras de contenido.** `SPUC_UI(display)->X(...)` y `SPUC_UI_FLUSH()`, más
  `SPUC_UI_SESSION` y `SPUC_UI_SESSION_CHECK()` en los 4 callbacks de protocolo. Con la opción
  apagada se expanden a `display->X(...)` y a nada, así que el código queda idéntico.
- **`DrawStateVisuals`.** Con la opción activa escribe en el modelo, de modo que los visuales de
  estado y el contenido comparten el mismo orden de programa.
- **Funciones de 2K.4 que cambian.** `RequestStateVisuals`, `VisualsPending`,
  `ApplyPendingVisuals` y `FinishAudioChannelClosed` tienen una versión 2K.5. `TryApplyStateVisuals`
  y `HandleClockTick` se reutilizan sin cambios.
- **`VisualOrderGuard` de 2K.4.** Queda desactivado: el orden ya lo da el modelo.
- **Diagnóstico D2K2.** Se mantiene, con tres contadores nuevos que solo existen con la opción
  activa:
  - `vcoal`: escrituras superadas antes de dibujarse;
  - `vstale`: contenido de una sesión terminada que se descarta;
  - `lvrefr`: duración de cada ciclo de refresco LVGL, de `LV_EVENT_REFR_START` a `REFR_READY`.

  `lvrefr` sirve para discriminar el episodio de 633 s en una futura prueba física. Con la opción
  activa, `vrec` mide cada lote dibujado desde su primera escritura.
- **Sin cambios:** prioridades, afinidades, SPI/DMA, `flush_wait_cb`, AFE, Fetch Credits, Opus, UDP,
  buffers, bootloader, particiones y assets.

### Concurrencia

- **Orden de locks único:** lock de pantalla → mutex del modelo. El intercambio de lotes ocurre en
  `ApplyTo` con la pantalla tomada. Ningún escritor toma la pantalla con el mutex tomado. No hay
  ciclos.
- **Coste del mutex del modelo:** se retiene unos microsegundos, el tiempo de copiar o mover
  cadenas. Si `taskLVGL` (prioridad 1) lo tiene durante el intercambio, la herencia de prioridad lo
  resuelve en microsegundos. No hay esperas largas.
- **`ApplyTo` en la tarea LVGL** solo hace llamadas de pantalla con el lock recursivo ya tomado. Las
  mismas funciones las llamaba antes el main con ese mismo lock.
- **`DismissAlert`** (tarea MQTT) ya escribía en la pantalla desde fuera del main. Ahora escribe en el
  modelo, que es seguro entre tareas, y su intento de dibujo es sin espera.
- **Generación:** la sesión se lee de forma atómica al recibir el mensaje y se compara al
  ejecutarlo. No es necesario invalidar lotes ya escritos: los registros los sustituye la escritura
  siguiente (por ejemplo, el borrado de Idle o los visuales de Connecting).

## 3. Pruebas en host con código de producción

`scripts/tests/test_lvgl_2k5.py` (14 tests) compara 2K.4 (k4) con 2K.5 (k5). Usa el mismo arnés y
la misma extracción del código real que `test_lvgl_2k4`:
- bucle de `esp_lvgl_port`, con frames continuos de 200–250 ms;
- modelo de acoplamiento `pi`;
- `AfeAudioEngine` real con Fetch Credits y un feed de 55 ms.

Log: `tmp/phase2k5-evidence/host-lvgl-2k5.log`. Tabla: `host-table.txt`.

| # | Escenario | Espera máx. del main k4 → k5 | rlat k4 → k5 | Drops MMR k4 → k5 | Resultado k5 |
|---|---|---|---|---|---|
| 1 | Speaking + subtítulo inmediato, LVGL retenido 250 ms (×3) | 240 → **10** ms | 251 → **35** ms | **36 → 0** | correcto; subtítulo tras el render (0,26 s) |
| 2 | Ídem con 30 s de render continuo (frames de 250 ms) | 172 → **10** ms | 182 → **37** ms | **91 → 0** | 23 estados dibujados, 0 superados; latencia visual ≤ 0,26 s |
| 3 | 5 cierres consecutivos | 10 → 10 ms | 55 → 52 ms | 0 → 0 | correcto, sin duplicados |
| 4 | STT/TTS frecuentes (cada 20 ms, 100 subtítulos) | 190 → **0** ms | — | 0 → 0 | el último («fast 99») siempre dibujado, en orden; 89 superados antes de un frame (`vcoal`) |
| 4b | Conversación con subtítulos (5 s) | 187 → **10** ms | 132 → **55** ms | **1 → 0** | correcto |
| 5 | Seis emociones seguidas | 179 → **0** ms | — | 0 → 0 | en orden y gana la última; 4 coalescidas |
| 6 | Alerta durante visuales pendientes | 161 → **10** ms | — | 0 → 0 | **error/sad/mensaje** final (como OFF y 2K.4) |
| 6b | Alerta descartada al instante (reconexión) | 104 → **10** ms | — | 0 → 0 | **la alerta se dibuja** (barrera) y luego el reposo |
| 7 | Mensaje de la sesión anterior ejecutado tras el Idle | 10 → 10 ms | — | 0 → 0 | k4 pinta «old» sobre el reposo; **k5 lo descarta** (`vstale=1`) |
| 8 | Saturación: 30 subtítulos seguidos durante un render de 300 ms | 300 → **0** ms | — | 0 → 0 | el último dibujado, 29 coalescidos y contados; memoria constante |
| 9 | Fin de sesión y nueva sesión durante el render | 52 → **10** ms | 62 → 41 ms | 0 → 0 | queda el contenido nuevo; nada antiguo encima |
| 10 | Cambio de estado justo en el tick de 1 Hz (×4) | 10 → 10 ms | — | 0 → 0 | sin duplicados; un intento por tick |
| — | Emoción tardía, contención de 30 s, LVGL retenido 310 ms, LVGL libre | ≤ 162 → **≤ 10** ms | — | 0 → 0 | sin regresiones frente a 2K.4 |

En todos los escenarios de k5:
- la espera del main es ≤ 10,2 ms (el intento de transición heredado);
- **0 drops del MMR**;
- `audio_under_lvgl` 0 y `lock_violations` 0;
- `order_errors` 0 y `old_epoch_processed` 0, y Fetch Credits intacto (`c_invalidated` 0);
- el orden de subtítulos y emociones es correcto y ningún estado se queda sin dibujar.

Sin el acoplamiento `pi`, el escenario 1 no da drops en ninguna versión (prueba de honestidad).

**Dos «duplicados» visibles:** en el escenario 9, k4 y k5 muestran Listening seguido de Listening.
Idle y Connecting se superan antes de un frame; no es un redibujado.

**Suite completa:** 326 tests OK y 5 omitidos (`host-full.log`). Para incorporar la nueva variante
o volver deterministas las aserciones se ajustaron varios tests:
- `test_lvgl_2k3` y `test_lvgl_2k4`: la extracción de la configuración correspondiente;
- `test_startup_wake_word_hint`: las macros con la opción apagada;
- las listas de variantes.

En `test_lvgl_2k4` se quitó una aserción que dependía de la carga del host: los drops de OFF con
30 s de contención aparecen o no según la temporización, porque en el orden original el reset va
después del dibujo bloqueante.

**Fallo puntual no reproducible:** en una ejecución, k5 `seq5` dio `old_epoch_processed=2`
(`host-lvgl-2k5-run1-flake.log`).
- No se repitió en 138 ejecuciones posteriores (k3/k4/k5 `seq5` ×12 cada una y 102 escenarios
  completos con 10 procesos en paralelo).
- La métrica del arnés compara con el contador de peticiones de reset, que la fake de
  `AudioService` incrementa **antes** de llamar al motor. Un resultado de voz en curso en ese
  instante cuenta como antiguo aunque el reset todavía no exista para el motor.
- Es una carrera de la medida y no se ha demostrado un fallo del motor. Queda abierta para afinar
  la métrica (contar contra el reset ya aplicado).

## 4. Episodio independiente de los 633 s (7 drops del MMR)

**Secuencia en la tarea principal** (cierre por fallo de la prueba UDP):
1. `SetError` dispara `OnNetworkError`, que guarda `last_error_message_` y activa `MAIN_EVENT_ERROR`;
2. `CloseAudioChannel(send_goodbye=1)`: publicación MQTT/TLS desde main, `udp_.reset()`,
   `SetPowerSaveLevel(LOW_POWER)` (`esp_wifi_set_ps`) y `Schedule(Finish…)`;
3. en el bucle, `MAIN_EVENT_ERROR`: `SetDeviceState(Idle)` y luego **`Alert` antes del manejador
   de estado**. `Alert` escribe estado, emoción y chat de forma bloqueante y lanza
   `PlaySound(OGG_EXCLAMATION)`, que demultiplexa en main y encola al decodificador;
4. lote `Schedule` (`FinishAudioChannelClosed`, intento de 10 ms) y manejador de Idle, que hace el
   reset y los controles a 633,311 s (reloj D2K2).

**Evidencia:**

| Medida | Valor | Lectura |
|---|---|---|
| `rlat` / `clat` | 202 ms (633,311 → 633,513) | el reset tardó 202 ms en aplicarse |
| `ing wait` | 193 ms desde 633,328 | la ingesta terminó su feed y esperó: el lock de entrada **estaba libre** |
| `rbusy` | 2 | `audio_afe` intentó aplicar el reset **solo dos veces en ~185 ms**, cuando con trabajo pendiente reintenta cada 10 ms. No se ejecutó en ese intervalo |
| Esperas LVGL del main | ≤ 9,6 ms; ninguna tarea esperó más de 10 ms | **no hay espera larga del mutex LVGL**, así que el mecanismo de herencia de prioridad de los episodios de 386 y 925 s no aparece |
| `vrec` | 216 ms | `taskLVGL` dibujó los visuales pendientes a 633,527, justo después del reset (633,513) |
| CPU de la ventana (‰) | `afe` 96, `opus` 69, `tmr` 32, `main` 12, `idle0` 294, `idle1` 726 | ningún núcleo saturado de media |

**Conclusión:** no se puede atribuir a LVGL. El main no esperó el mutex y solo hay una coincidencia
temporal con un render de ~200 ms, sin un mecanismo conocido que lo explique.

**Candidatos aún no discriminados** (todos exclusivos de este cierre, que es el único con
`send_goodbye=1` y sonido de alerta):
1. la publicación MQTT/TLS desde main con la red degradada;
2. el arranque del sonido de alerta: `EnableOutput`, el timer de potencia, la decodificación y el
   `FlushOutput` del cambio de generación en `audio_output` (prioridad 4);
3. el cambio a `MAX_MODEM` de Wi-Fi;
4. un render LVGL largo (el glifo grande de la X) con contención de PSRAM o caché.

Para discriminarlos en una futura prueba física sirven `lvrefr` (nuevo) junto con `rbusy`, `afe` y
la CPU por tarea. Sin intervención física no se puede cerrar. 2K.5 hace además no bloqueantes las
tres escrituras de `Alert`.

## 5. Compilaciones y regresiones

| Build | SHA-256 | Comparación |
|---|---|---|
| S3 2K.5 primera candidata (sustituida) | `b4aaaa43…ed` | Recompilación: solo metadatos |
| S3 con la opción OFF | `54130acb…` | Frente a 2K.4 instalada (`26db91f9…`): solo 5 constantes de línea (`ESP_ERROR_CHECK`) y metadatos. Diff de símbolos vacío; sdkconfig idéntico |
| C3 | `8f40fb9d…` | Frente a 2K.4 (`a687a012…`): solo constantes de línea. Diff de símbolos vacío; sin opciones LVGL |
| P4 | `c7ecb06c…` | Frente a 2K.4 (`f44713ff…`): ídem |

Candidata frente a 2K.4:
- sdkconfig: solo añade `CONFIG_SPUC_MAIN_LVGL_UI_CONTENT=y`;
- bootloader, particiones, `ota_data`, assets, `flash_args` y dependencias idénticos;
- `.flash.text` +2,4 KB, `.dram0.data` +64 B y `.bss` +384 B (el modelo y los contadores);
- `finalize.py` verifica la integridad de todas las fases (G-O … 2K.4, físicas 2K.1–2K.4),
  Waveshare y SPuCAssistant. Índice `artifacts/sha256.json` con 19 entradas: `verified`.

## 6. Comparación de comportamiento (2K.4 frente a 2K.5)

| Aspecto | 2K.4 | 2K.5 |
|---|---|---|
| Espera del main en subtítulos, emociones y alertas | hasta ~260 ms (campo) | **ninguna** (modelo + intento sin espera) |
| Reset tras Speaking con subtítulo inmediato | bloqueado por el subtítulo (36/91 drops en host; 15+15 en campo) | 0 drops en host |
| Subtítulos muy seguidos | todos dibujados, con el main bloqueado | se ve el último de cada frame; los intermedios se cuentan (`vcoal`) |
| Alerta seguida de más contenido | dibujada (bloqueando) | dibujada al menos un frame (barrera) |
| Contenido de una sesión terminada | se dibuja sobre el reposo | se descarta (`vstale`) |
| Visuales de estado | temporizador LVGL de 2K.4 | igual, compartiendo el modelo |

## 7. Riesgos residuales

- **Siguen bloqueantes** (fuera de la conversación): arranque, eventos de red y
  `UpdateStatusBar(true)`, OTA y MCP (tema, vista previa, captura).
- **Ocultar la notificación** se hace con un callback de esp_timer (prioridad 22) que toma el lock
  LVGL de forma bloqueante. Si coincide con un render largo, bloquea esa tarea y hereda prioridad.
  Solo ocurre tras notificaciones (versión, modo AEC). Existía ya; no se ha cambiado.
- **Subtítulos intermedios:** pueden no llegar a verse si se superan antes de un frame. En el
  diseño bloqueante se veían al menos un frame. La medida está en `vcoal`.
- **Glifos:** cada `AddTextGlyphs` se copia una vez al modelo, porque la lambda es `const`. La
  memoria transitoria es de un payload de glifos por lote.
- **Pila de `taskLVGL` (7 168 B):** ahora dibuja también subtítulos y alertas. En 2K.4 no se observó
  ningún desbordamiento, pero no hay forma de medir la pila sin instrumentación.
- **El intento de 10 ms en las transiciones** se mantiene (validado en campo en 2K.3 y 2K.4).
- **Pendiente:** el episodio de 633 s y la métrica `old_epoch` del arnés.

## 8. Plan físico (requiere autorización nueva)

1. Instalar la candidata vigente `4558d97c…` (sección 9) en `0x20000` con el procedimiento de 2K.4 (preflight, una sola escritura,
   regiones protegidas idénticas).
2. Repetir el guion B, C y D:
   - más de 5 cierres;
   - conversación larga con transiciones a Speaking seguidas de subtítulo;
   - música;
   - al menos un fallo de red o alerta, si ocurre de forma natural.
3. Criterios:
   - 0 drops del MMR en las transiciones a Speaking;
   - espera LVGL del main ≤ ~10 ms en todos los lotes (`batch`, `lvgl`);
   - `vrec` ≤ ~0,5 s;
   - `vstale` y `vcoal` coherentes;
   - `lvrefr` registrado, para el episodio de los 633 s;
   - sin warnings de LVGL ni desbordamientos.
4. Rollback, si se autoriza: 2K.4 `26db91f9…`.

## 9. Revisión final offline (candidata `4558d97c…`)

### A. `old_epoch_processed=2`: falso positivo de la métrica del arnés

**Ciclo real de un reset en el código de producción** (`afe_audio_engine.cc`):

| Paso | Dónde (tarea) | Qué ocurre |
|---|---|---|
| Petición | main: `EnableVoiceProcessing` / `EnableWakeWordDetection` / `ResetDecoder` → `UpdateActiveState` → `ResetInputSession` | Con la cola de ingesta bajo su lock: `ingress_->Reset()` (vacía la cola MMR y **sube su generación**), `control_generation_++`, `reset_pending_ = true` y despierta a la ingesta y a `audio_afe` |
| Recepción por el motor | inmediata en esas variables | Desde aquí `IngressCurrent()` y `Fresh()` rechazan los bloques de generación anterior, y la ingesta espera mientras haya reset o controles pendientes |
| Aplicación | `audio_afe`: `ApplyPendingReset()` | `try_lock` de `input_buffer_mutex_` (si hay un feed en curso, reintenta en ≤ 10 ms), `input_buffer_.clear()`, `reset_buffer()` del AFE y créditos a 0 |
| Resultados en curso | `audio_afe`, tras cada fetch | Lee `generation = control_generation_` antes del fetch. Después descarta el resultado si `reset_pending_`, si cambió la generación o si el AFE está inactivo. Solo un resultado que **ya pasó esa comprobación** cuando llega la petición se entrega (está en vuelo y es anterior a la petición) |
| Datos en el vendor | ingesta, dentro del feed | Si la petición llega tras su comprobación de generación, el bloque entra en el AFE, pero el fetch siguiente ve `reset_pending_` y lo descarta, y `reset_buffer()` vacía el anillo |

**La métrica antigua** etiquetaba cada chunk con `reset_requests` (un contador del arnés) y lo
comparaba al manejar el resultado. Además, la fake de `AudioService` incrementa ese contador
**antes** de llamar al motor. Por eso contaba como «antiguo» un resultado que ya había pasado la
comprobación posterior al fetch cuando llegó la petición, o que se obtuvo entre el incremento y
`ResetInputSession`. Es exactamente el caso en vuelo permitido.

**Métrica precisa nueva: `stale_after_reset`.**
- Cada chunk lleva la generación de ingesta del bloque del que se alimentó: el argumento
  `generation` del `FeedSynchronous` real, inyectado solo en el arnés.
- Se cuenta un fallo si se entrega un chunk cuya generación es menor que la que tenía la ingesta
  cuando se ejecutó un `reset_buffer()`. Es decir, datos que un reset ya aplicado debía haber
  eliminado.
- Las pruebas de integridad de 2K.3, 2K.4 y 2K.5 usan ahora esta métrica; la antigua se sigue
  informando.

**Intercalados deterministas.** Unas compuertas en la fake retienen la tarea en un punto exacto;
la petición de reset se hace con la tarea retenida y luego se abre la compuerta. Son 3 rondas por
escenario, con el reset hecho por Listening o por el cierre (Idle):

| Punto de la petición | Chunk afectado entregado | `stale_after_reset` | `old_epoch` (métrica antigua) | Lectura |
|---|---|---|---|---|
| Dentro de `HandleVoiceResult` | 3 de 3 | 0 | **3** | entrega en vuelo legítima; la métrica antigua la cuenta: **es el fallo aislado** |
| En `fetch`, tras leer el chunk | 0 de 3 | 0 | 0 | la comprobación posterior al fetch lo descarta |
| En el feed del vendor, tras la comprobación de la ingesta | 0 de 3 | 0 | 0 | descartado por `reset_pending_` / `reset_buffer()` |

El resultado es el mismo en 2K.4 y en 2K.5. **No hay pérdida real de integridad de sesión.**
`order_errors` y Fetch Credits siguen intactos.

### B. Saturación del modelo visual: semántica definida y corregida

**Problema de la primera candidata.** Con dos lotes de alerta en cola, una escritura posterior se
fundía en el segundo lote y le quitaba la barrera. Un subtítulo podía así reemplazar el chat de la
alerta más reciente antes de que se dibujara.

**Corrección.** Si los dos lotes son alertas y llega más contenido:
- el lote de la alerta más antigua se **pliega** bajo la más reciente: cada campo que escribe la
  nueva gana;
- el contenido nuevo pasa al segundo lote.

Así, la alerta más reciente siempre se ve al menos un frame y una alerta antigua nunca se dibuja
después de una más nueva. La memoria sigue acotada a 2 lotes.

Otros cambios en el modelo:
- el orden estado/notificación pasa a ser global entre lotes;
- la copia de los glifos se hace fuera del mutex, y el payload anterior se libera tras soltarlo.

**Qué debe verse:**
- el estado final es siempre igual que si se aplicara cada escritura en orden;
- la alerta más reciente se ve al menos un frame.

**Qué puede sustituirse:**
- cualquier subtítulo, emoción, estado, notificación o visual de estado superado antes del frame;
- una alerta superada por otra más nueva antes de dibujarse.

**`vcoal`** cuenta cada valor pendiente (estado, notificación, emoción o texto de chat no vacío)
reemplazado por otro distinto antes de dibujarse, más cada lote de alerta plegado bajo una alerta
más nueva.

**Contenido de una sesión terminada:** los callbacks `stt`, `sentence_start`, `llm` y `custom`
se descartan si su sesión terminó (`vstale`). Las alertas no dependen de la sesión, porque son
errores. Las alertas del servidor se ejecutan en el momento de recibirse, sin cola.

**Pruebas del modelo de producción solo, con frames deterministas**
(`fixtures/screen_model_main.cc`):

| Caso | Dibujado | Final | `vcoal` |
|---|---|---|---|
| 1. Dos alertas antes del siguiente frame | alerta 1 y luego alerta 2 | alerta 2 | 0 |
| 2. Dos alertas y un subtítulo | alerta 2 y luego el subtítulo (la 1 se pliega) | subtítulo | 1 |
| 3. Alerta, cierre, alerta | alerta 1 y luego alerta 2 | alerta 2 | 0 |
| 4. 1 000 × (alerta + subtítulo + emoción) sin frames | **2 frames** (acotado): alerta 1000 y luego el último subtítulo | último | 2 498 |
| 5. Alerta y `DismissAlert` antes de dibujar | alerta (un frame) y luego reposo | reposo | 0 |
| 6. Alerta pendiente, cierre y nueva sesión (Connecting + subtítulo) | alerta y luego la nueva sesión | nueva sesión | 0 |
| Notificación frente a estado | equivalente al orden real (`SetStatus` oculta la notificación) | ídem | — |
| 2 000 secuencias aleatorias de 40 operaciones (alertas, subtítulos, emociones, Dismiss, cierre, nueva sesión, frames) | **0 fallos**: final igual al secuencial, ninguna alerta antigua tras una nueva, la última alerta siempre dibujada | — | — |

**Con la aplicación completa** (código de producción: `Alert`, cierre, subtítulos; con LVGL
retenido y render continuo):
- dos alertas y un subtítulo: se dibuja la nueva y 0 violaciones de orden;
- alerta, cierre y alerta: se dibujan ambas en orden y el final es la segunda;
- se mantienen «alerta descartada al instante» (la alerta se ve), «alerta durante visuales
  pendientes» y «mensaje de sesión terminada» (descartado).

### C. Riesgos de concurrencia, vida útil y memoria

- **Mutex del modelo:**
  - no se retiene durante llamadas a la pantalla ni a LVGL: `ApplyTo` saca el lote bajo el mutex
    y dibuja fuera; un test de contrato comprueba que los escritores no contienen llamadas a
    `display`, `Lock` ni `lv_`;
  - dentro solo hay asignaciones y movimientos de cadenas acotados, y la liberación de un payload
    de glifos superado;
  - no hay esperas ni llamadas bloqueantes; la copia de glifos y la destrucción del lote dibujado
    ocurren fuera.
- **Orden de locks:** pantalla → modelo, en un solo sentido.
- **Vida útil:**
  - el temporizador LVGL se crea una vez con el lock tomado y se borra en `~LvglDisplay`;
  - `SetUiTaskHook` es reentrante: sustituye el gancho y reutiliza el temporizador;
  - el gancho captura `Application` (singleton que nunca se destruye) y llama a
    `Board::GetInstance().GetDisplay()` en cada aplicación;
  - los callbacks de refresco (`lvrefr`) están ligados al `lv_display_t` y desaparecen con él;
  - el firmware no reinicializa ni sustituye la pantalla en tiempo de ejecución. Un cambio de
    tema (MCP) no toca el temporizador ni el modelo.
- **Memoria:** `.bss` +384 B y `.dram0.data` +64 B. En el heap hay como máximo dos lotes, con
  cinco cadenas y un payload de glifos cada uno.
- **Pila de `taskLVGL` (7 168 B):** análisis estático con `-fstack-usage` sobre los mismos
  comandos de compilación (`stack-usage.txt`):
  - temporizador 32 B, `ApplyPendingVisuals` 32 B, `ScreenUpdates::ApplyTo` **368 B** (el lote en
    pila), `LcdDisplay::SetEmotion` 80 B, `SetChatMessage` 64 B, `AddTextGlyphs` 48 B;
  - la cadena nueva añade unos 0,6 KB por encima de las funciones LVGL que ya se usaban. Se
    ejecuta como un temporizador más, no dentro del render, así que su pico no se suma al del
    render;
  - **el high-water mark real queda pendiente de hardware**: no se puede medir sin
    instrumentación.

### D. Entrega

Hubo cambios de firmware (el plegado de alertas y la copia de glifos fuera del mutex), así que se
generó un artefacto nuevo y se repitió todo:

| Build | SHA-256 | Comparación |
|---|---|---|
| **S3 2K.5** (candidata nueva) | **`4558d97c…64de`** (2 626 992 B) | Recompilación: solo metadatos. Frente a `b4aaaa43…`: solo cambian funciones del modelo (`AddTextGlyphs`, plegado) |
| S3 con la opción OFF | `62d5c280…` | Frente a 2K.4 instalada: solo 5 constantes de línea y metadatos. Diff de símbolos vacío; sdkconfig idéntico |
| C3 / P4 | `8f40fb9d…` / `c7ecb06c…` | Iguales a las regresiones anteriores; frente a 2K.4, solo constantes de línea y diff de símbolos vacío |

- Suite host completa: **329 OK y 5 omitidos**. `test_lvgl_2k5` (17 tests) incluye los
  intercalados deterministas y la semántica del modelo.
- `finalize.py`: `verified`, índice con 19 entradas.
- Bootloader, particiones, assets y dependencias son idénticos a 2K.4.

**Demostrado offline:**
- no hay pérdida de integridad de sesión: el fallo aislado era la métrica, reproducido
  deterministamente;
- la semántica de saturación cumple los requisitos y la memoria está acotada;
- con la opción apagada el binario equivale a 2K.4.

**Pendiente de hardware:**
- drops MMR en transiciones reales;
- high-water mark de `taskLVGL` y CPU de LVGL;
- `lvrefr` y el episodio de los 633 s;
- comportamiento visual percibido.

**Estado:** la candidata **`4558d97c2e3a3bea5808804c514b896ad0b436d3a2c1b5bb3b7412dabf9764de`**
está preparada para una instalación controlada cuando se autorice, con el plan de la sección 8. El
dispositivo sigue con 2K.4.
