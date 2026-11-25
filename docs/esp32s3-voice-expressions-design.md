# SPuC Voice — motor de expresiones: auditoría, modelo y diseño de integración

Estado: **etapa 1 (modelo offline)**. Rama `dev/spuc-expressions`, creada desde el tag
`esp32s3-voice-v1.1.0`. No hay cambios en LVGL, en el firmware ni en el hardware: el modelo todavía
no está en `main/CMakeLists.txt`. Este documento recoge la auditoría de `emote_display`, la API y la
máquina de estados del `ExpressionModel`, sus tests y el diseño de integración con `ScreenUpdates`
y LVGL, que se revisa antes de escribir el `EyesRenderer`.

## 1. Auditoría de `main/display/emote_display.*`

Leído: `emote_display.h` (54 líneas) y `emote_display.cc` (332 líneas), su entrada en
`main/CMakeLists.txt` y `main/idf_component.yml`, y las 11 placas que lo construyen (`grep emote::EmoteDisplay main/boards`). No se leyó el
código de los componentes `esp_emote_expression`/`esp_emote_gfx`; lo que se dice de ellos sale de
cómo los usa `emote_display.cc`.

Qué es:

- `emote::EmoteDisplay` hereda de `Display`, **no** de `LvglDisplay`. No usa LVGL: usa el motor
  `esp_emote_gfx` con las animaciones prefabricadas de un paquete de assets
  (`emote_mount_assets`, `emote_set_anim_emoji`).
- Tarea de render propia: prioridad 5, pila de 6 KB, afinidad al núcleo 0, 30 FPS, doble buffer de
  `ancho × 16` píxeles, sin DMA (`InitializeEmote`).
- Camino de volcado propio: llama a `esp_lcd_panel_draw_bitmap()` y registra su propio
  `on_color_trans_done` en el `panel_io`.
- `Lock()` y `Unlock()` no hacen nada. `SetUiTaskHook` no está sobrescrito.
- Las traducciones de estado son comparaciones de texto con las cadenas localizadas
  (`strcmp(status, Lang::Strings::LISTENING)`, `STANDBY`, `SPEAKING`, `ERROR`). No hay estado
  «pensando».
- `ShowNotification` ignora la duración, `UpdateStatusBar` y `SetPowerSaveMode` no hacen nada y
  `SetPreviewImage` no está soportado.
- Se compila en todas las placas (`main/CMakeLists.txt`, lista común de fuentes), así que no cuesta
  flash adicional en la SPuC. Los paquetes de assets son distintos: con `USE_EMOTE_MESSAGE_STYLE` el
  Kconfig elige `FLASH_EXPRESSION_ASSETS` en lugar de `FLASH_DEFAULT_ASSETS`.

Qué se puede reutilizar y qué no:

| Elemento | ¿Reutilizable? | Motivo |
|---|---|---|
| Motor `esp_emote_gfx` y su tarea de render | No | Sustituye al camino LVGL, y con él el contrato de `ScreenUpdates` (el hilo de dibujo, el lock y el gancho de 50 ms). Su `on_color_trans_done` choca con el de `esp_lvgl_port`: el `panel_io` admite un solo juego de callbacks. Su tarea de prioridad 5 en el núcleo 0 no se ha comparado con las tareas de audio; sería un riesgo nuevo |
| `Lock()` vacío | No | Rompería `DisplayLockGuard` y la invariante «el dibujo ocurre con el lock tomado»; con el gancho sin sobrescribir, `ScreenUpdates` solo se dibujaría desde el intento de la tarea principal |
| Paquete de assets de animaciones | No | La SPuC lleva `FLASH_DEFAULT_ASSETS` (modelo `wn9_alexa`, fuente y emoji). Cambiar el paquete afecta a esa partición, y no se ha comprobado si el paquete de expresiones conserva el modelo de wake word |
| Correspondencia por `strcmp` con textos localizados | No | Frágil: depende del idioma y de que dos estados no compartan texto |
| Idea de eventos discretos (IDLE, LISTEN, SPEAK, SYS) | Sí, como concepto | Es lo que modela `Visual`, pero con entrada explícita en vez de texto |
| Contadores de vida del volcado (`GetFlushCount`, `GetMicrosecondsSinceLastFlush`) | Sí, el patrón | Sirven para la instrumentación de la etapa de medidas |
| Lección del callback de volcado: toda salida debe notificar «terminado» | Sí | Aplica a cualquier código de volcado; nosotros no escribimos uno, seguimos en `esp_lvgl_port` |
| Doble buffer de 16 líneas (7,7 KB) y 30 FPS como referencia | Solo como referencia | Dato de comparación para el presupuesto, no un requisito |

Conclusión: no se usa `emote_display` ni se modifica. No toca la arquitectura de audio, y la
integración elegida (sección 5) deja intactas las invariantes de `ScreenUpdates`.

## 2. API del `ExpressionModel`

Ficheros: `main/display/expression/expression_model.{h,cc}`. C++ puro (`<cstdint>`, `<cstring>` y
`device_state.h`); sin LVGL, sin ESP-IDF, sin heap, sin `float`, sin bloqueos. El código del
modelo ocupa unos 6 KB en x86 con `-Os` (no medido en Xtensa), y la instancia 252 B.

```cpp
namespace expr {
enum class Visual { kIdle, kConnecting, kListening, kThinking, kSpeaking,
                    kNotification, kSystem, kError };
enum class Mood   { kNeutral, kHappy, kSad, kAngry, kSurprised, kConfused, kSleepy, kLoving };
enum class Layer  { kEyes, kScene };
enum class Role   { kUser, kAssistant, kSystem };

struct EyeParams {  // píxeles de una pantalla de 240 x 240; lids 0..255; tilt en 1/64
  int16_t eye_w, eye_h, radius, spacing, center_y, pupil_dx, pupil_dy, pupil_r;
  uint8_t lid_top, lid_bottom; int8_t tilt; Palette palette;
};
struct StepResult { bool eyes_changed; bool layer_changed; };

class ExpressionModel {
 public:
  explicit ExpressionModel(const Config& = Config(), uint32_t seed = 1);
  // Eventos (idempotentes, baratos, sin asignar). `now` es un reloj en ms que puede dar la vuelta.
  void OnDeviceState(DeviceState, uint32_t now);
  void OnEmotion(const char* name, uint32_t now);
  void OnTranscript(Role, bool nonempty, uint32_t now);
  void OnVoiceActivity(bool speaking, uint32_t now);    // opcional
  void OnNotification(uint32_t duration_ms, uint32_t now);
  void CancelThinking(uint32_t now);
  void ClearError(uint32_t now);
  bool OnSceneRequest(uint8_t scene_id, uint32_t ttl_ms, uint32_t now);  // interfaz para HA
  void OnSceneCancel(uint32_t now);
  // Ajustes de quien mide el coste de dibujar.
  void SetFrameInterval(uint16_t ms);  void SetContinuousMotion(bool on);
  // Avance
  StepResult Step(uint32_t now);
  uint32_t NextWakeDelay(uint32_t now) const;  // 0, frame_ms, tiempo hasta el próximo cambio o kNever
  const EyeParams& params() const;  Visual visual() const;  Layer layer() const;
  uint8_t scene_id() const;  Mood mood(uint32_t now) const;  bool thinking() const;
  const Stats& stats() const;
};
}
```

Configuración por defecto: 20 FPS (`frame_ms = 50`), permanencia mínima 150 ms, transición 180 ms
(100 ms hacia error), timeout de «pensando» 15 s, límite de la cara de error 30 s, vida de un humor
8 s, destello de notificación 1,2 s, parpadeo cada 2,5–6 s, movimiento de ojos cada 4–9 s.

## 3. Máquina de estados y prioridades definitivas

Prioridad (el número menor gana), con el estado de dispositivo o evento que la origina:

| Prio | Visual | Origen |
|---|---|---|
| 0 | `kError` | emoción de alerta (`warning`, `cancel`, `cloud_off`, `error`, `circle_xmark`) o estado `FatalError` |
| 1 | `kNotification` | estado `Notifying`, o el destello de `ShowNotification` |
| 2 | `kSystem` | `Starting`, `WifiConfiguring`, `Activating`, `Upgrading`, `AudioTesting` |
| 3 | `kSpeaking` | `Speaking` |
| 4 | `kThinking` | `Listening` con «pensando» inferido |
| 5 | `kListening` | `Listening` |
| 6 | `kConnecting` | `Connecting` |
| 7 | `kIdle` | `Idle`, `Unknown` |

Reglas de transición:

- Subir de prioridad se muestra en el mismo paso. Bajar espera a que la permanencia mínima de
  150 ms haya pasado, para que la cara no parpadee entre estados.
- **Error.** Una emoción de alerta lo activa. Pasar a `Idle` no lo borra, porque la aplicación
  hace `SetDeviceState(Idle)` junto con la alerta. Lo borran: una emoción no de error (la
  aplicación envía `neutral` al descartar la alerta), entrar en `Connecting`, `Listening` o
  `Speaking`, `ClearError()` y el límite de 30 s. `FatalError` es permanente.
- **Notificación.** Es un destello de como máximo 1,2 s, no una toma de pantalla. Se ignora (y se
  cuenta) durante una conversación o un error, porque el texto ya se muestra por otro lado.
  `Notifying` sí es una cara completa mientras dure el estado.
- **Pensando (inferido).** Solo en `Listening`: empieza al llegar el texto del usuario (`stt`
  no vacío). Una emoción `thinking` del servidor es un disparador adicional, nunca el único.
  Termina con: texto del asistente, estado `Speaking`, salir de `Listening`, voz del usuario de
  nuevo (`OnVoiceActivity(true)`), `CancelThinking()` o el timeout de 15 s (exacto, contado). Entrar
  de nuevo en `Listening` nunca empieza en `Thinking`.
- **Humor.** Las emociones del servidor (`happy`, `sad`, `angry`, `surprised`, `confused`,
  `sleepy`, `loving`, con sinónimos) modifican la cara solo en `Listening`, `Thinking` y `Speaking`,
  y caducan a los 8 s. Los nombres desconocidos se cuentan y se ignoran. Los de actividad de sistema
  (`cloud_download`, `download`, `link`…) no cambian la cara ni borran un error.
- **Capa.** Una escena (`OnSceneRequest`, interfaz para futuras pantallas de Home Assistant)
  sustituye a los ojos solo mientras la cara estaría en reposo y no hay error. Una conversación o
  un error la ocultan al instante; la escena vuelve si aún no ha caducado su TTL (máximo 10 min).
  Se rechaza (y se cuenta) fuera del reposo.

Animación, todo en enteros y determinista con semilla:

- Transiciones por interpolación suavizada de todos los parámetros; la paleta cambia a mitad.
- Parpadeo de 160 ms (cierre 70, pausa 20, apertura 70), no en error, notificación ni sistema.
- Movimiento de ojos de 80 ms en reposo y escucha, alternando entre desplazarse y volver al centro.
- Movimiento continuo opcional: pulso al hablar (±5 px en 700 ms), deriva de la pupila al pensar
  y mirada en vaivén en sistema. `SetContinuousMotion(false)` y `SetFrameInterval()` son las
  palancas del regulador de coste.
- En reposo sin parpadeo ni movimiento programados, `NextWakeDelay` devuelve `kNever`: no se
  necesita ningún paso.

## 4. Tests y resultados

`scripts/tests/test_expression_model.py` compila el modelo con `c++ -std=c++20 -Wall -Wextra
-Werror` y `-fsanitize=address,undefined`, y lo ejecuta con
`scripts/tests/fixtures/expression_model_driver.cc`. Seis tests de Python, de los que dos compilan:

- Contratos del código fuente: sin `float`/`double` ni funciones matemáticas, sin heap ni
  contenedores, solo `cstdint`, `cstring` y `device_state.h`, sin dependencia de LVGL, ESP-IDF,
  audio, aplicación o protocolo, y aún fuera de `main/CMakeLists.txt`.
- Compilación con `-fno-exceptions -fno-rtti -Os`, como el firmware.
- El ejecutable de pruebas (12 grupos): correspondencia de los 12 estados de dispositivo;
  prioridades y regla de error, notificación y fatal; «pensando» (camino principal por transcripción,
  ignorado fuera de `Listening`, timeout exacto, cuatro cancelaciones, emoción del servidor como
  extra); permanencia mínima; humor y expiración; coste de la cara en reposo; semántica de
  `NextWakeDelay`; transiciones suaves y exactas; escenas; determinismo; y un fuzz de 6 semillas ×
  60 000 eventos aleatorios con el reloj dando la vuelta (invariantes de geometría en cada paso).

Resultados medidos en host:

- **Reposo, 60 s:** 98 pasos en total (a 20 FPS fijos serían 1200), 74 fotogramas cambiados, 15
  parpadeos, hueco máximo sin actividad de 4584 ms.
- **Coste:** `sizeof(ExpressionModel)` 252 B, `sizeof(EyeParams)` 20 B, **0 asignaciones**
  durante 20 000 pasos con eventos intercalados.
- **Sensibilidad:** se inyectaron seis mutaciones (timeout con `>` en vez de `>=`, sin permanencia
  mínima, «pensando» fuera de `Listening`, `Idle` que borra el error, amplitud del pulso ×40, notificación
  sin supresión en conversación). Las seis hacen fallar la suite. La del pulso sobrevivió al principio
  y obligó a añadir la comprobación de amplitud.
- Suite completa de host del worktree: 389 tests, `OK (skipped=5)` (cJSON ×2, OpenSSL, numpy/Pillow ×2, por falta de entorno). Una primera pasada dio 3 errores de entorno, porque el worktree nuevo no tenía `managed_components/` (ignorado por Git); se copió desde otro worktree y se repitió.

## 5. Diseño de integración con `ScreenUpdates` y LVGL (pendiente de revisión)

Principio: no tocar `Application`, `ScreenUpdates`, el audio, el protocolo ni los botones. El
renderer se engancha por los mecanismos que la placa ya usa.

### 5.1 Dónde vive

- `spuc::ExpressionDisplay : public SpiLcdDisplay`, en el directorio de la placa
  (`expression_display.{h,cc}`), construido en `spuc_s3_board.cc` donde hoy se construye
  `SpiLcdDisplay` (hay precedente: `RefreshSuppressedLcdDisplay`).
- `EyesRenderer` (LVGL) en el mismo directorio. El modelo, sin dependencias, se queda en
  `main/display/expression/` y se añade a `main/CMakeLists.txt` solo con el Kconfig
  `SPUC_EXPRESSIONS`, que dependerá de `SPUC_MAIN_LVGL_UI_CONTENT`, con valor por defecto `n`.
- Variante nueva `…-expressions`, con las mismas opciones que `…-display-rot180-spi40` más ese
  Kconfig. Hay que añadirla a las listas de variantes de los tests 2K.3, 2K.4 y 2K.5, como se hizo
  con la variante del giro.

### 5.2 Flujo de eventos (todo en la tarea LVGL, con el lock tomado)

`ScreenUpdates::ApplyTo()` ya llama a los métodos virtuales del display desde el temporizador de
50 ms de la tarea LVGL (o desde el intento no bloqueante de la tarea principal, con el mismo lock).
`ExpressionDisplay` sobrescribe:

| Método | Qué hace |
|---|---|
| `SetEmotion(name)` | `model.OnEmotion(name)`; devuelve `true` si el nombre es conocido para el modelo, `false` si no; no carga PNG |
| `SetChatMessage(role, text)` | texto como hasta ahora (clase base) y `model.OnTranscript(role, text no vacío)` |
| `ShowNotification(text, ms)` | clase base y `model.OnNotification(ms)` |
| `SetStatus`, `ClearChatMessages`, `RemoveChatMessage`, `AddTextGlyphs`, … | clase base, sin cambios |
| `SetupUI()` | clase base, luego crea los objetos de los ojos una sola vez y oculta `emoji_box_` |

El estado de dispositivo se lee de `Application::GetInstance().GetDeviceState()` (un `std::atomic`,
el mismo acceso que ya hace `LvglDisplay::UpdateStatusBar`). Un `lv_timer` propio, creado una vez,
ejecuta: `OnDeviceState` → `Step` → aplicar → `lv_timer_set_period(NextWakeDelay)`. Se acota a
100 ms como máximo para vigilar el estado y se pausa con `kNever`. Cada evento que entra por los
métodos anteriores llama a `lv_timer_ready()` para dibujar de inmediato. Un temporizador de LVGL que
no cambia nada no invalida píxeles: el coste en reposo es una llamada de unos microsegundos.

Al ejecutarse siempre con el lock del display tomado, el modelo no necesita sus propios bloqueos.
Los escritores (tarea principal, protocolo) siguen sin tomar nunca el lock, así que se mantienen los
tests «writers never take the display lock» y «main never waits for LVGL».

### 5.3 Objetos LVGL

Se crean una sola vez en `SetupUI` y no se destruyen: un contenedor (hijo de la pantalla, detrás de
las barras superior, de estado e inferior) y, para cada ojo, un cuerpo con radio, una pupila circular
y dos párpados rectangulares del color del fondo. Son 9 objetos. Los estilos son estáticos. `tilt`
se traduce en párpado superior asimétrico entre ojos (más cerrado fuera que dentro), sin
transformaciones ni capas: no hay `lv_anim`, ni opacidad, ni `lv_canvas`.

`Apply(params)` guarda el último valor aplicado por propiedad y solo llama a LVGL si cambió, para
que cada paso invalide únicamente las zonas de los objetos que se mueven. La región de los ojos ocupa
a lo sumo unos 240 × 140 px, sin solaparse con la barra de subtítulos.

### 5.4 Medidas (etapa de instrumentación, `CONFIG_SPUC_EXPRESSIONS_DIAG`)

Por separado, con `esp_timer_get_time()` y los eventos de la pantalla de LVGL 9:

| Magnitud | Cómo se mide |
|---|---|
| Render por CPU | suma de `LV_EVENT_RENDER_START` → `LV_EVENT_RENDER_READY` por refresco |
| Retención del lock | duración de la callback del temporizador propio y del refresco; la tarea de `esp_lvgl_port` toma el lock alrededor de todo `lv_timer_handler` (no medible desde fuera con más precisión) |
| Volumen SPI | bytes de cada área volcada (`LV_EVENT_FLUSH_START`), por refresco y por segundo |
| Latencia de la llamada de volcado | `LV_EVENT_FLUSH_START` → `LV_EVENT_FLUSH_FINISH`. Ojo: `FLUSH_FINISH` se envía cuando la callback de volcado **vuelve**, no cuando acaba el DMA, así que esto mide el tiempo de encolar en el bus (bloquea si la cola de 2 transferencias está llena) |
| Espera real de DMA | El fin del DMA lo notifica `esp_lvgl_port` con `lv_display_flush_ready()` desde su callback del `panel_io`, y no se puede enganchar sin tocar el port. Se estima como `REFR_START→REFR_READY` menos el render por CPU, y se compara con el tiempo teórico en el cable (`bytes × 8 / 40 MHz`) |
| Refresco total | `LV_EVENT_REFR_START` → `LV_EVENT_REFR_READY` |

Se registran como histogramas pequeños (percentiles p50/p90/máximo) con un log cada 10 s, como el
patrón de `D2K2`. Si p90 de render + volcado supera 25 ms durante 20 fotogramas, el regulador baja a
10 FPS y desactiva el movimiento continuo; recupera tras 5 s buenos. Los contadores de audio de
2K.6f (`encdrop`/`dfull`, MMR, desbordes de I2S RX, operaciones lentas de Opus) se comparan en la
misma prueba.

### 5.5 Escenas (Home Assistant)

Solo la interfaz mínima: `OnSceneRequest(id, ttl)` y `OnSceneCancel()` en el modelo, que decide la
capa. El renderer solo muestra u oculta el contenedor de los ojos y entrega un objeto padre a una
futura clase `Scene`. Un puente externo (por ejemplo una herramienta MCP) escribiría la petición en
un buzón de un solo valor para que la tarea LVGL la consuma; eso se diseña en la etapa 6.

## 6. Riesgos restantes

1. **Coste de render desconocido a 40 MHz.** Todas las medidas anteriores son de 1 MHz y con
   subtítulos desplazándose. La etapa 0 mide antes de decidir el FPS.
2. **Contención en el núcleo 1.** LVGL (prioridad 1) comparte núcleo con `opus_codec` (prioridad 2).
   Un render largo no debería tocar el audio, pero un refresco de 312 ms ya coincidió con un retraso
   de `audio_afe` en 2K.5 sin causa probada. Hace falta medirlo con animación.
3. **Coalescencia de `ScreenUpdates`.** Cada registro guarda solo el último valor: si el texto del
   usuario y el del asistente llegan antes del siguiente dibujado, el modelo solo ve el segundo y
   salta de `Listening` a `Speaking` sin pasar por `Thinking`. Es una degradación visual, no un
   fallo. La frecuencia real se mide con el contador `vcoal`.
4. **Thinking depende de que llegue el `stt`.** Entre el fin de la voz y el `stt` (cientos de ms)
   se ve `Listening`. En modos realtime o con AEC el orden puede variar. No está validado en el
   dispositivo; el timeout y las cancelaciones lo acotan.
5. **El dibujo de subtítulos sigue activo.** Un subtítulo largo se desplaza y genera refrescos
   continuos, independientes de los ojos.
6. **Tests estructurales de 2K.3, 2K.4 y 2K.5.** Comprueban el código fuente por texto: hay que
   actualizar sus listas de variantes y verificar que no se rompe ninguna invariante.
7. **40 MHz validado solo con cables Dupont de 20 cm.** Más tráfico SPI (animación) no se ha probado
   sobre ese cableado.
8. **Sin validar en hardware:** nada de esto se ha probado con el dispositivo.

## 7. Plan por etapas

| Etapa | Contenido | Estado |
|---|---|---|
| 1 | `ExpressionModel` y tests de host | hecha (este documento) |
| 2 | Revisión de este diseño | pendiente de aprobación |
| 3 | `EyesRenderer`, `ExpressionDisplay`, Kconfig y variante, con prueba en host con LVGL real y un volcado simulado que cuenta píxeles sucios por fotograma | no iniciada |
| 4 | Compilación, tamaño y comparación de ELF (audio, kernel y red idénticos) | no iniciada |
| 5 | Medidas y prueba física con instrumentación, con tu autorización | no iniciada |
| 6 | Regulador de FPS e interfaz de escenas | no iniciada |
