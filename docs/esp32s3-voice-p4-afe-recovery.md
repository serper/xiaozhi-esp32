# SPuC Voice — P4: recuperación experimental de la AFE

**Estado.** Candidata experimental, validada solo offline. No instalada ni probada en hardware.
La candidata vigente es la revisada en §9 (`f23ca9c`, `fc3d2096…`); `a159c941…` queda retirada.

**Rama y base.**
- Rama `dev/spuc-p4-afe-recovery`, creada desde `2fbc26c`. Es la base de la imagen `expressions-2`
  instalada (`f3fd9871…`): el firmware es idéntico a `b963a3c`.
- Commits de código: `b097ea7` y la revisión previa a la instalación `f23ca9c` (§9).

**Alcance.**
- Solo el camino de recuperación de la ingesta de la AFE (`afe_ingress` ↔ `audio_afe`).
- Sin cambios en renderer, SPI, protocolos, red ni Opus.

## 1. Problema

P4 es la cascada que se alimenta a sí misma:

1. un bloque MMR caduca (más de 120 ms);
2. el siguiente se detecta como hueco de secuencia;
3. el hueco provoca un reset de la AFE;
4. la ingesta espera con `vTaskDelay(1)` (hasta 10 ms con `HZ=100`);
5. el bloque siguiente caduca y vuelve a empezar.

Con la política original la cascada es absorbente: solo termina cuando `ResetInputSession` vacía la
cola. Mientras dura, la AFE pasa hasta más de 10 s sin recibir audio.

## 2. Arquitectura de la recuperación

Cuatro opciones Kconfig independientes, todas desactivadas por defecto. Con las cuatro desactivadas,
el código de la política original es el mismo; se comprueba con un diff de funciones del ELF (§5).

| Opción | Qué cambia |
|---|---|
| `SPUC_AFE_RECOVERY_EPISODE` (E) | Un hueco abre un episodio. Pide un reset con época (`audio/afe_reset_epoch.h`) y pone `previous = {}`. No se admite ningún bloque hasta que `audio_afe` confirme un reset que cubra esa época. Los bloques descartados mientras el episodio está abierto no abren otro. |
| `SPUC_AFE_RECOVERY_NOTIFY` (W) | La espera de la ingesta usa el bit `kIngressWake` del grupo de eventos de la AFE, con un tick de timeout como respaldo. Lo activan `ApplyPendingReset`, `ApplyAfeControls` y `ResetInputSession`. El bit solo despierta a la tarea; la condición se vuelve a comprobar siempre. |
| `SPUC_AFE_RECOVERY_PURGE_MS` (P) | Al abrir un episodio se descartan de la cola los bloques más antiguos que el umbral (`Queue::Purge`, contador `purged`, no `expired`). |
| `SPUC_AFE_RECOVERY_TIMEOUT_MS` (T) | Cada espera dura como máximo el límite. Al vencer, el bloque retenido se descarta, nunca se alimenta, y el episodio sigue sin admitir nada hasta la confirmación. Contador `recovery_timeouts`. |

**Variante `spuc-s3-n16r8-dualmic-st7789-expressions-2-p4`.**
- Es `expressions-2` más E, W, P = 60 ms y T = 100 ms.
- La imagen candidata se compiló con las opciones de release y las mismas líneas extra que
  `expressions-2`, así que mantiene el mismo `BOARD_NAME` que la imagen instalada.

**Diagnóstico.**
- Desde `f23ca9c`, una línea `D2K2: p4` cada 5 s, emitida por el reportero 2K.2 (prioridad 0,
  pila en PSRAM), con contadores acumulados en atómicos sin lock (`audio/afe_recovery_diag.h`):
  - episodios;
  - resets confirmados/pedidos (`rst=ok/req`);
  - bloques purgados;
  - timeouts;
  - recuperaciones, y su tiempo máximo y medio hasta el primer bloque admitido;
  - margen de pila (`hwm`, bytes nunca usados) de `Tmr Svc`, `afe_ingress`, `audio_afe`,
    `audio_input`, `main` y `D2K2`, tomado de la instantánea de tareas que el reportero ya hace.
- `afe_ingress` no escribe en el log. No se registra PCM.

## 3. Invariantes y contrato real de ESP-SR

- **I1.** Ningún bloque de 1024 tramas para el fabricante une audio anterior y posterior a una
  pérdida. `ApplyPendingReset` vacía `input_buffer_` antes de confirmar.
- **I2.** Entre dos feeds discontinuos siempre hay un `reset_buffer()`.
- **I3.** Ningún fetch devuelve datos escritos antes del último reset, y cada fetch con crédito
  encuentra datos.
- **Contrato de ESP-SR.** Según el desensamblado de ESP-SR 2.4.7, `reset_buffer` solo llama a
  `sr_rb_reset`. Las garantías reales son el vaciado del buffer de entrada y del ring de salida y la
  puesta a cero de los créditos. AEC, SE, VAD y WakeNet no se reinician, ni en la política original
  ni en la candidata (§7).

## 4. Análisis de carreras

| Caso | Tratamiento |
|---|---|
| Petición frente a confirmación | La época se pide antes de `reset_pending_ = true`. `audio_afe` lee `Requested()` después del `exchange(false)`. Una petición que coincide con el servicio vuelve a activar `reset_pending_` y se sirve en la pasada siguiente. Test de modelo con 3 hilos × 20 000 peticiones: una confirmación implica un reset empezado después de la petición. |
| Ventana entre `exchange` y `MarkServed` | Bucle de confirmación propio de E, con la misma primitiva de espera y el mismo límite. |
| Avisos antiguos, duplicados, tardíos o perdidos | El bit solo despierta. La confirmación es la época, y `MarkServed` es monótono con aritmética de vuelta de contador. Un aviso perdido cuesta como mucho un tick; se prueba por inyección. |
| Cambio de generación durante un reset | `IngressCurrent` sale de la espera y el bloque queda `rejected`. El reset de sesión confirma épocas anteriores. Probado. |
| Cambio de sesión concurrente con un reset | Instantes coincidentes, con servicio a 0, 1 y 10 ms. Probado. |
| `try_lock` fallido (`rbusy`) | `reset_pending_` sigue activo y se reintenta a los 10 ms. La ingesta no retiene el mutex mientras espera. |
| `audio_afe` detenido o ausente | Con T la ingesta sigue viva y no alimenta nada hasta la confirmación. Al parar, `ingress_stop_` sale en ≤ 1 tick (probado). El destructor borra `audio_afe` después de que la ingesta termine. |
| Desactivación de la AFE (`kAfeActive = 0`) | `audio_afe` espera la reactivación. Con T la ingesta vacía la cola sin alimentar. No simulado: `UpdateActiveState` no forma parte del arnés. |
| Contadores | Se actualizan bajo `ingress_lock_`, sin llamadas bloqueantes dentro; lo comprueban un test de contrato y uno de ejecución. |

## 5. Validación offline

**Suite de host.**
- 451 tests, OK (5 skipped, los mismos que en la base).
- 18 tests nuevos en `scripts/tests/test_afe_recovery.py` (uno añadido en §9).
- Diez tests existentes que fijan listas de variantes se amplían para incluir la variante P4; su
  semántica no cambia.

**Simulador de regresión** (`scripts/tests/fixtures/afe_recovery_driver.cc`).
- Compila los métodos de producción `Feed`, `FeedSynchronous`, `IngressTask`, `ApplyPendingReset`,
  `ResetInputSession`, `IngressCurrent`, `GetInputDiagnostics` y `WakeProcessing`, una vez por
  política: original, E, W, E+W, EPWT40 y EPWT60.
- Funciona en tiempo virtual determinista, con tick de 10 ms, captura cada 10 ms, cola de 12 bloques
  y umbral de 120 ms.
- I1–I3 se comprueban en cada ejecución.

**Casos cubiertos.**
- Retrasos de proceso de 40, 60, 100 y 150 ms.
- Ráfagas de 5 s.
- Recuperación tras 10 s de sobrecarga.
- Bloques perdidos.
- Reset servido 300 ms tarde y `audio_afe` ausente 10 s.
- Avisos duplicados, tardíos y perdidos.
- Generación cambiada durante un reset.
- Sesión concurrente con un reset.
- Feed y fetch durante transiciones de sesión y controles AEC.
- Cola saturada.
- Parada durante la espera.
- Vuelta de contador de secuencia y de época, con reloj en 2⁴⁰ µs.
- Carga de campo con ráfagas.

**Comparación** (`tmp/p4/policy_matrix.py`, fuera de Git; `policy-matrix.json` `dc300152…`). Carga de
campo: 30 s hablando con carga AR(1) y 10 s escuchando, 600 s × 5 semillas.

| Escenario | Métrica | Original | E | W | E+W | EPWT40 | EPWT60 |
|---|---|---|---|---|---|---|---|
| Campo, 58 ms | audio a la AFE | 76,6 % | 99,7 % | 99,7 % | 99,7 % | 99,5 % | 99,6 % |
| Campo, 58 ms | ventanas en cascada | 30,4 | 0 | 0 | 0 | 0 | 0 |
| Campo, 58 ms | mayor tiempo sin feed | 26,0 s | 122 ms | 129 ms | 129 ms | 116 ms | 113 ms |
| Campo, 62 ms | audio a la AFE | 39,0 % | 98,5 % | 98,8 % | 98,9 % | 98,1 % | 98,5 % |
| Campo, 62 ms | bloques ≥ 60 ms | 0,23 | 0,36 | 0,36 | 0,36 | 0,29 | 0,29 |
| Campo, 62 ms | resets | 36 418 | 449 | 446 | 428 | 142 | 141 |
| 100 ms constantes | audio a la AFE / bloques ≥ 60 ms | 0,4 % / 0,43 | 58 % / 0,85 | 63 % / 0,87 | 63 % / 0,87 | 56 % / 0,43 | 61 % / 0,43 |
| Ráfaga 150 ms | audio a la AFE | 33 % | 90 % | 90 % | 90 % | 89 % | 90 % |
| Aviso perdido | audio a la AFE / ventanas en cascada | 77 % / 2 | 93 % / 0 | 77 % / 2 | 93 % / 0 | 92 % / 0 | 93 % / 0 |

**Conclusiones.**
- E es el componente que elimina la cascada.
- W solo, con avisos tardíos o perdidos, vuelve al sondeo de la política original y puede recaer.
- P reduce resets y antigüedad.
- T no actúa con carga normal y deja la ingesta viva si `audio_afe` no responde.
- El umbral de 60 ms domina al de 40: entrega más audio con la misma frescura y purga menos.

## 6. Integración e impacto

Compilado con ESP-IDF v6.0.3 (`release/v6.0` @ `90f35139`), en el mismo worktree y con las mismas
opciones de release:

| Imagen | bin | ELF |
|---|---|---|
| Base (P4 desactivado), `f23ca9c` | `896d6925…` (2 646 352 B) | `ff5cc37e…` |
| Candidata P4, `f23ca9c` | `fc3d2096…` (2 647 616 B) | `4f873fda…` |
| Candidata retirada, `b097ea7` | `a159c941…` (2 647 568 B) | `20823c2d…` |

**Base frente a la instalada (`exp2c`, ELF `9935907c…`).**
- 10 785 funciones comparadas.
- Solo difiere `EncodeWakeWordData`, y solo en los números de línea de dos `assert` (`__LINE__`).

**Candidata frente a base.**
- De los objetos de `main` difieren 21; los demás cambian solo en información de depuración y de
  tipos, porque cambia `AudioIngressDiagnostics`.
- Funciones con cambios de lógica, todas esperadas: las de `AfeAudioEngine`, `AudioService::Initialize`
  (por el tamaño del objeto) y `DualMicI2sAudioCodec::LogDiagnostics`.
- `MqttProtocol::OpenAudioChannel`, `Ota::GetActivationPayload` y las funciones de los blobs de wifi
  (`pp*`, `lmac*`, `phy*`) solo difieren en direcciones o relajación del enlazador; los blobs se
  enlazan desde los mismos `.a`.
- Renderer, SPI, LVGL, Opus, I²S y protocolos sin cambios de código.

**Recursos** (candidata `f23ca9c` frente a su base).

| Recurso | Cambio |
|---|---|
| Flash | +1264 B (`.flash.text` +1140, `.flash.rodata` +128) |
| IRAM, DRAM data | 0 |
| DRAM bss | +32 B (`audio_ingress::g_recovery`) |
| Heap | +8 B en `AfeAudioEngine` |
| Pila de `afe_ingress` (4096 B, PSRAM) | marco +16 B (1104 B) |
| Pila de `Tmr Svc` (`LogDiagnostics`) | sin cambios: `LogDiagnostics` y `AudioIngressDiagnostics` idénticos a la base |
| Pila de `D2K2` (4096 B, PSRAM) | marco de `Report` sin cambios (160 B); `PutRecovery` añade un nivel pequeño |
| CPU sin episodio | unas pocas cargas atómicas y una comparación por bloque |
| CPU con episodio | un reset por episodio en lugar de uno por tick |

## 7. Riesgos pendientes

- **AEC/SE.** Su estado no se reinicia ni hoy ni con P4, así que tras cada hueco cabe un
  transitorio de eco residual. P4 reduce los resets de cientos por episodio a uno. Hay que
  comprobarlo en hardware con AEC del dispositivo.
- **VAD.** `ApplyPendingReset` pone `is_speaking_ = false` sin avisar del fin de voz. Puede repetirse
  un aviso de inicio; en esta placa solo afecta al LED. El VAD del fabricante no se reinicia.
- **WakeNet.** El purgado pierde hasta ~60 ms más por episodio, y una palabra de activación partida
  puede no detectarse. La política original pierde segundos.
- **T con controles lentos.** Si `ApplyAfeControls` tardase más de 100 ms, se descartaría un bloque
  y se abriría un episodio con un reset que la política original no haría. `ctl` medido en campo:
  unos 15 µs.
- **Pila de `Tmr Svc`.** P4 ya no la usa (§9). Su margen en la base no está medido; en una captura
  2K.6 era de 16 B. Riesgo previo, independiente de P4; `D2K2: p4` lo medirá en el ensayo.

**Diferencias entre simulador y hardware.**
- Coste del feed sintético.
- Sin interrupciones ni desalojos.
- `audio_afe` modelado como un paso del driver; el orden se comprueba por contrato.
- Sin coste de `reset_buffer`.
- Ring del fabricante sin límite.
- `UpdateActiveState` no simulado.

## 8. Propuesta de ensayo físico (no autorizado todavía)

**Instalación.**
- Una sola escritura de `fc3d2096…` con verificación por lectura, igual que en instalaciones
  anteriores.
- Captura UART de 30 min.

**Sesiones.**
- Al menos tres conversaciones con respuestas largas (≥ 30 s de reproducción continua, búsquedas
  web).
- Escucha, interrupción por voz, palabra de activación y una reconexión.

**Comparar con las capturas de `expressions-2` (`f3fd9871`).**
- Ventanas en cascada.
- Primeras caducidades independientes por minuto de reproducción.
- Bloques/s que llegan a la AFE.
- Mayor intervalo sin feed.
- Antigüedad ≥ 60 ms.
- Línea `D2K2: p4` (`rst=ok/req` iguales, `tmo`, `rec_max_us`, márgenes de pila).
- Opus, I²S, red, SRAM y CPU.

**Criterios de aceptación.**
- 0 ventanas en cascada.
- `rst_ok == rst_req` en el último informe.
- `timeouts = 0`, o explicados por un estado inactivo de la AFE.
- Sin resets, pánicos, WDT ni canario de pila.
- Audio, palabra de activación e interrupción por voz sin cambios percibidos.

**Rollback inmediato**, reinstalando `f3fd9871…` con el mismo procedimiento, si ocurre cualquiera de:
- pánico, WDT o canario;
- regresión audible (cortes, ráfagas de eco, palabra de activación fallida);
- tormentas;
- `rst_ok < rst_req` sostenido;
- timeouts sin explicación.

## 9. Revisión previa a la instalación (`f23ca9c`)

**A1 — `UpdateActiveState`, cambios de sesión y épocas pendientes.** Sin problemas.
- `UpdateActiveState` llama siempre primero a `ResetInputSession`: cambia la generación de la cola,
  vacía la cola y marca un reset pendiente. El bloque retenido deja de ser actual y se rechaza; no se
  alimenta.
- Con la AFE inactiva, `audio_afe` espera `kAfeActive` y no confirma nada. `Feed()` no encola, y la
  ingesta, con T, descarta lo retenido y se duerme.
- Al reactivar, la época pendiente se confirma con el reset de la reactivación. Ese reset es
  posterior a la petición y a la desactivación, y vacía buffer de entrada, ring y créditos. Ningún
  bloque de la sesión nueva se alimenta antes.
- La carrera teórica entre `Reset()` de la cola y `reset_pending_ = true` en `ResetInputSession` es
  la misma de la política original. En el dispositivo no se da: `main` (prioridad 10, núcleo 0) no
  puede ser desalojado por `afe_ingress` (prioridad 3, núcleo 0).
- Nuevo test `test_afe_deactivation_cancels_a_pending_recovery`, con el `UpdateActiveState` de
  producción en el arnés. Invariantes nuevos en todas las políticas: ningún feed con la AFE inactiva,
  y ningún feed de la sesión reactivada antes de un reset servido tras la reactivación.

**A2 — `Tmr Svc`. Problema encontrado y corregido.**
- En `b097ea7` los contadores P4 iban en `AudioIngressDiagnostics`, que `LogDiagnostics` copia en la
  pila de `Tmr Svc` (2048 B). Su marco crecía 64 B.
- La única medida disponible del margen de esa pila (captura 2K.6, `d2k6_session_opens.log`) es
  `hwm=16` B. Esa build tenía ganchos de planificador que también usan esa pila, así que la cifra no
  es directamente aplicable, pero no permite asegurar margen.
- Corrección: contadores en atómicos aparte, impresos por el reportero 2K.2.
  `AudioIngressDiagnostics`, `GetInputDiagnostics` y `LogDiagnostics` vuelven a ser los de la base
  (diff de funciones del ELF).
- No hay operaciones bloqueantes nuevas: los avisos `xEventGroupSetBits` salen de tareas, nunca de
  ISR, y `afe_ingress` no escribe en el log.

**Comparación de la candidata revisada.**
- Base de `f23ca9c` frente a la instalada (`exp2c`): solo difiere `EncodeWakeWordData`, por los
  números de línea de dos `assert`.
- Candidata frente a base: difieren `AfeAudioEngine::{IngressTask, ApplyPendingReset,
  ProcessingTask, ResetInputSession, constructor/destructor}`, `AudioService::Initialize` (tamaño del
  objeto) y `diag2k2::Report`; el resto del diff son direcciones de enlazado.

**Consecuencia.** La candidata autorizada (`b097ea7`, `a159c941…`) se retira y no se instala. La
nueva (`f23ca9c`, `fc3d2096…`) necesita autorización explícita.
