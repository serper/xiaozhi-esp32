# Fase 2K.4 — corrección del retraso visual diferido (offline)

Estado: candidata preparada y validada en host y compilación. No se ha accedido al dispositivo,
que sigue con 2K.3 (`f2ffe2be…`). No se ha hecho commit, push ni merge.

**Candidata:** `spuc-s3-n16r8-dualmic-st7789-2k4-lvgl-ui`, en
`tmp/phase2k4-evidence/artifacts/build/xiaozhi.bin`.
- Tamaño: 2 624 640 B.
- SHA-256: **`26db91f9e6748398e828ae3ad4238d9c0668b9d879452a8b6a4264ff4bcd5cd5`**.

## 1. Causa del retraso de 24,3 s

El bucle de `esp_lvgl_port` funciona así:

1. Toma el lock con `lvgl_port_lock(0)`, que espera sin límite.
2. Ejecuta `lv_timer_handler()`: timers, render y flush.
3. Libera el lock.
4. Hace `vTaskDelay(1)` y espera al siguiente timer, como mínimo un tick.

Con contenido que se redibuja sin pausa (subtítulos, emoji animado), el lock solo queda libre
≈ 1–2 ticks entre frames de cientos de ms. En el campo, `taskLVGL` llegó a ocupar el 74 % de un
núcleo y las esperas de escritura del main fueron de 50–200 ms.

En 2K.3, un visual aplazado solo se reintenta una vez por segundo y con un intento puro (1 ms son
0 ticks). Ese intento solo acierta si cae justo en el hueco entre frames: con frames de 200 ms, en
torno a un 5 % de las veces. Por eso hay recuperaciones de varios segundos y una cola de decenas.
El host lo reproduce:
- con 30 s de contención, el `vrec` máximo es de 8,5 s;
- **37 de 42 estados no llegan a dibujarse nunca**, porque los supera uno más reciente mientras
  todos los intentos fallan.

### Segundo defecto de 2K.3 encontrado al revisar el orden

Un visual aplazado que se dibuja tarde puede **sobrescribir contenido más reciente**. El host lo
reproduce con el código de producción:
- una emoción del servidor llegada tras un Listening aplazado termina en `neutral`;
- una alerta llegada tras un Idle aplazado termina en `standby` con el chat borrado.

El código original (OFF) y 2K.4 conservan la emoción y la alerta.

## 2. Evaluación del reintento con timeout de ~1 tick (rechazado)

Variante de evaluación `k3t`: el código de 2K.3 con `TryApplyStateVisuals(10)` en el tick. Con 30 s
de contención:

| | 2K.3 | k3t (1 tick) | 2K.4 |
|---|---|---|---|
| `vrec` máx. | 8,53 s | 8,53 s | **0,20 s** |
| Estados dibujados / superados | 5 / 37 | 8 / 34 | **42 / 0** |
| Espera total del main (30 s) | 390 ms | 628 ms (+61 %) | 388 ms |

La espera de un tick solo acierta si el frame en curso termina en esos 10 ms. No resuelve el
problema y aumenta el tiempo que el main pasa esperando a LVGL, que es justo el tiempo de
acoplamiento con el audio. Un timeout mayor reintroduce las esperas que 2K.3 eliminó. Por eso se
descartó y se implementó la alternativa no bloqueante.

## 3. Diseño de 2K.4 (`CONFIG_SPUC_MAIN_LVGL_UI_APPLY`, default `n`)

**Petición (main).** `HandleStateChangedEvent` ejecuta el mismo trabajo de audio que 2K.3, en el
mismo orden. Después `RequestStateVisuals()` hace lo siguiente:
- guarda en un atómico `seq << 8 | idle_permitido | estado`. Es la última petición y no hay cola.
  `idle_permitido` es la comprobación de `last_error_message_`, tomada en el momento en que el
  original dibujaba;
- intenta dibujar con el mismo timeout de 10 ms que 2K.3.

**Aplicación.** `ApplyPendingVisuals()` se ejecuta siempre con el lock de pantalla tomado:
- dibuja primero el borrado del mensaje de sistema que dejó pendiente el cierre;
- después dibuja los visuales del último `seq`, como máximo una vez cada uno;
- registra `vrec`.

Es segura en la tarea LVGL: solo usa atómicos y llamadas a la pantalla. No toca audio, no espera
ningún lock y no lee estado no atómico.

**Quién la ejecuta:**
- **la tarea LVGL**, mediante un `lv_timer` de 50 ms que registra `LvglDisplay::SetUiTaskHook`. Se
  ejecuta dentro de `lv_timer_handler()`, entre frames y con el lock ya tomado, así que nadie espera
  el lock y el retraso queda acotado a un frame más 50 ms;
- **el tick de 1 Hz**, con un único intento sin espera: primero los visuales pendientes y luego la
  barra de estado, en ese orden. Si el lock está ocupado se salta (`tskip`), sin acumular;
- **`VisualOrderGuard`**, en las 8 escrituras de contenido del main: subtítulos `sentence_start` y
  `stt`, emoción `llm`, mensaje `custom`, `Alert`, `DismissAlert`, la notificación de versión y los
  subtítulos de las notificaciones.
  - Si hay visuales pendientes, los dibuja antes, bajo el mismo lock que la escritura que sigue. El
    original esperaba ese lock igualmente.
  - Si no hay nada pendiente, no hace nada.
  - Así se mantiene el orden original y un visual tardío nunca sobrescribe contenido más reciente.

**Sin cambios respecto a 2K.3:** cierre (`FinishAudioChannelClosed`), pista de arranque (espera a
que no haya visuales pendientes), contadores D2K2 (`vdef`, `tskip`, `vrec`) y su disposición.
Tampoco cambian prioridades, afinidades, SPI/DMA, `flush_wait_cb`, AFE, Fetch Credits, Opus, UDP ni
los buffers.

**Ficheros tocados** (todo dentro de `#if CONFIG_SPUC_MAIN_LVGL_UI_APPLY`, salvo la macro
`SPUC_VISUAL_ORDER()`, que con la opción apagada se expande a `((void)0)`):
- `main/Kconfig.projbuild`;
- `main/application.h` y `main/application.cc`;
- `main/display/display.h` (gancho virtual, sin efecto por defecto);
- `main/display/lvgl_display/lvgl_display.h` y `main/display/lvgl_display/lvgl_display.cc` (el
  timer);
- el `config.json` y el README de la placa.

## 4. Pruebas en host con código de producción

`scripts/tests/test_lvgl_2k4.py` compila cuatro configuraciones extraídas de los fuentes reales:
OFF, 2K.3, k3t y 2K.4. Usa `fixtures/app_lvgl_2k4_main.cc`:
- la tarea LVGL sigue el bucle de `esp_lvgl_port`;
- la contención continua son frames de 200 ms;
- el modelo `pi` acopla la espera del main con `ProcessingTask`, igual que en 2K.3;
- el motor `AfeAudioEngine` es el real (Fetch Credits) y el coste de feed es de 55 ms.

Resultados con el modelo `pi` (log: `tmp/phase2k4-evidence/host-lvgl-2k4.log`, tabla:
`host-table.txt`):

| Escenario | Espera máx. del main (OFF / 2K.3 / 2K.4) | Drops MMR (OFF / 2K.3 / 2K.4) | Recuperación visual máx. (2K.3 → 2K.4) | Resultado visual en 2K.4 |
|---|---|---|---|---|
| LVGL libre | 0 / 0 / 0 | 0 / 0 / 0 | – | correcto |
| LVGL ocupado 80 ms | 80 / 10 / 10 ms | 0 / 0 / 0 | 0,36 s → **0,08 s** | correcto |
| LVGL ocupado 310 ms (Idle durante un flush) | 310 / 10 / 10 ms | 18 / 0 / 0 | 0,35 s → **0,31 s** (fin del render) | correcto |
| LVGL ocupado 1200 ms | 1200 / 10 / 10 ms | 107 / 0 / 0 | 1,36 s → **1,20 s** (fin del render) | correcto |
| Contención continua 5 s | 198 / 10 / 10 ms | 0 / 0 / 0 | 4,66 s → **0,18 s** | 6 de 6 dibujados (2K.3: 2 de 6) |
| Contención continua 30 s | 198 / 10 / 10 ms | 8 / 0 / 0 | 8,53 s → **0,20 s** | 42 de 42 dibujados (2K.3: 5 de 42) |
| Conversación con subtítulos frecuentes | 198 / 187 / 186 ms* | 0 / 1 / 1* | 4,66 s → **0,19 s** | correcto |
| Emoción durante una actualización diferida | 147 / 163 / 162 ms* | 0 / 0 / 0 | 3,06 s → **0,11 s** | **happy** (2K.3: neutral, sobrescrita) |
| Alerta durante una actualización diferida | 148 / 163 / 163 ms* | 0 / 0 / 0 | 3,06 s → **0,11 s** | **error/sad/mensaje** (2K.3: standby, sobrescrita) |
| 5 cierres consecutivos | 150 / 10 / 10 ms | 6 / 0 / 0 | 0,28 s → **0,15 s** | 22 de 22 dibujados (2K.3: 16, 6 superados) |

En los escenarios con contención (5 s, 30 s y subtítulos), el tick salta la barra (`tskip`) entre
5 y 30 veces, una sola vez por tick y sin acumular actualizaciones.

\* Esperas de las escrituras bloqueantes de subtítulos, emociones y alertas, que existen igual en
OFF y 2K.3 y siguen fuera de alcance. En el modelo, la escritura del subtítulo que sigue al reset de
sesión puede producir 1 drop. Ocurre igual en 2K.3; en campo, 2K.3 tuvo 0 drops en 6 cierres y
varias conversaciones.

En todos los escenarios y configuraciones:
- `audio_under_lvgl` 0 y `lock_violations` 0;
- generación y sesión íntegras: `old_epoch_processed` 0 y `order_errors` 0;
- sin warnings del AFE y Fetch Credits intacto (`c_invalidated` 0);
- ningún estado se queda sin dibujar;
- pantalla final correcta.

En 2K.4 tampoco hay estados duplicados; 2K.3 dibuja un estado repetido en los 30 s de contención.

Sin el acoplamiento `pi` no hay diferencias de audio entre configuraciones (prueba de honestidad).
Además, la tarea LVGL ejecuta el gancho en cada escenario de 2K.4 (`hook_runs` > 0).

**Suite completa:** 312 tests OK y 5 omitidos (`host-full.log`). Incluye `test_lvgl_2k4` (13 de 13),
`test_lvgl_2k3` (10 de 10, con la extracción del código de 2K.3 adaptada), Fetch Credits, D2K2 y
las pruebas de variantes.

## 5. Compilaciones y regresiones

| Build | SHA-256 | Comparación |
|---|---|---|
| **S3 2K.4** (candidata) | `26db91f9…cd5` | Recompilación: solo metadatos |
| S3 con la opción OFF | `fe72ce65…` | Frente a 2K.3 instalada (`f2ffe2be…`): solo 3 constantes de línea (`ESP_ERROR_CHECK`) y metadatos. Diff de símbolos vacío; sdkconfig idéntico |
| C3 | `a687a012…` | Frente a 2K.3 (`74d885f9…`): solo constantes de línea. Diff de símbolos vacío; sin opciones LVGL |
| P4 | `f44713ff…` | Frente a 2K.3 (`130f217e…`): ídem |

Candidata frente a 2K.3:
- sdkconfig: solo añade `CONFIG_SPUC_MAIN_LVGL_UI_APPLY=y`;
- bootloader, particiones, `ota_data`, assets, `flash_args` y `dependencies.lock` idénticos;
- `.flash.text` +828 B, `.iram0.text` +136 B (los atómicos de 64 bits de la libatomic) y `.bss`
  +16 B.

`tmp/phase2k4-evidence/finalize.py` archiva la candidata y comprueba la integridad de todas las fases
anteriores (G-O … 2K.3, `phase2k1/2k2/2k3-physical`), Waveshare y SPuCAssistant. Después escribe
`artifacts/sha256.json` (18 entradas). Resultado: `verified`.

## 6. Riesgos residuales (para la validación física)

- **Pila de `taskLVGL`** (7 168 B, prioridad 1, núcleo 1): ahora ejecuta `SetStatus`, `SetEmotion`
  (incluido crear o parar el GIF), `ClearChatMessages` y `SetChatMessage("system","")` desde un
  timer LVGL. Son las mismas funciones de pantalla que antes, pero llamadas desde otra tarea. Hay
  que comprobar en el dispositivo que no hay desbordamiento de pila ni warnings de LVGL.
- La pre-sección de `LcdDisplay::SetEmotion`, la que va antes de tomar el lock, puede ejecutarse a
  la vez en el main y en la tarea LVGL. Solo hace lecturas: la búsqueda en el mapa de emojis y las
  tablas de glifos.
- Los subtítulos, emociones y alertas del main siguen siendo escrituras bloqueantes, con esperas de
  hasta ~200 ms. Ese punto queda fuera de alcance.
- La barra de estado sigue saltándose bajo contención (`tskip`). El reloj puede ir hasta ~1 min
  tarde en Idle si todos los ticks de la sesión se saltaron (igual que en 2K.3).
- Los atómicos de 64 bits usan una sección crítica breve (libatomic).
- El temporizador de 50 ms despierta la tarea LVGL algo más a menudo. El impacto debería ser
  mínimo, porque LVGL ya refresca cada 33 ms; está por confirmar en campo.

## 7. Plan físico (requiere autorización)

1. Instalar la app `26db91f9…` en `0x20000` con el mismo procedimiento que 2K.3 (preflight, una sola
   escritura, regiones protegidas idénticas).
2. Repetir el guion: A en reposo, B al menos 5 cierres, C conversación con interrupciones y D
   música si el servidor la envía.
3. Criterios:
   - `vrec` ≤ ~0,5 s, frente al máximo de 24,3 s de 2K.3;
   - `main state` ≤ ~10 ms y 0 drops del MMR en los cierres;
   - la emoción y los subtítulos nunca vuelven a `neutral` o se borran a destiempo;
   - sin desbordamientos de pila ni warnings de LVGL;
   - CPU de `taskLVGL` comparable a la de 2K.3.
4. Rollback, si se autoriza: 2K.3 `f2ffe2be…` (`tmp/phase2k3-evidence/artifacts/`).
