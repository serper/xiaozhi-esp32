# SPuC Voice — Puerta de uplink en sombra (alternativa D, solo observación)

**Estado.** Prototipo validado offline. No instalado. Rama `dev/spuc-shadow-gate`, creada desde
`bae533b` (fuente de `rel1`).

**Objetivo.** Medir en el dispositivo qué decidiría una puerta «persistencia del VAD local + búfer
previo» durante Speaking, sin cambiar nada de lo que se envía. Es el paso previo a decidir si
merece la pena una puerta real (P5/P6). No forma parte de la validación de release de P4, que
sigue pendiente del ensayo de 120 s con `rel1`.

## 1. Qué no cambia

- La entrada del AFE, AEC, NLP, SE/BSS, VAD, WakeNet y EPWT60.
- El PCM que llega a Opus, la codificación, las colas, los paquetes, las secuencias y la cadencia.
- Listening e Idle: nunca se decide nada en ellos; solo se observa cómo se recuperaría un retardo
  simulado.
- La configuración: el flag está desactivado por defecto y ninguna variante de `config.json` lo
  activa. `CONFIG_STDATOMIC_S32C1I_SPIRAM_WORKAROUND` no se toca.

## 2. Entradas (todas de solo lectura)

| Entrada | Dónde | Tarea |
|---|---|---|
| Estado del VAD local y número de muestras de cada fetch | `HandleVoiceResult`, **después** de entregar las tramas al codificador | `audio_afe` |
| Límites de las tramas de 60 ms | se derivan del mismo contador y la misma base que `output_buffer_`; la base se reinicia junto a su `clear()` | `audio_afe` |
| Reset del AFE servido (cambio de sesión o episodio P4) | `ApplyPendingReset`, tras `reset_buffer` | `audio_afe` |
| Speaking sí/no | listener de cambios de estado | `main` |
| Último bloque de referencia ≥ −40 dBFS de pico | `StageBlock`, bloque que se entrega al AFE | `audio_input` |

La referencia solo se registra (edad en ms en cada racha y apertura; tiempo de Speaking con
referencia en los 300 ms previos). **Ninguna política la usa** y no se le atribuye capacidad de
discriminación.

## 3. Cuatro magnitudes distintas

Se registran por separado y no deben confundirse.

**3.1 Persistencia del detector (apertura detectada).** Una racha de VAD local debe durar la
persistencia de la política para abrir. Las tres se simulan en paralelo y ninguna se considera
definitiva:

| | Persistencia | Huecos de VAD unidos | Cierre |
|---|---|---|---|
| p0 | 300 ms | 0 | 600 ms de VAD apagado, o fin de Speaking |
| p1 | 500 ms | 0 | igual |
| p2 | 500 ms | ≤ 96 ms | igual |

Resolución: un fetch (512 muestras, 32 ms); la persistencia se alcanza en el primer fetch que la
supera (320 / 512 / 512 ms). Evento `open`, campo `a`.

**3.2 Cobertura estimada del comienzo (conservación efectiva).** Que la puerta se abra no implica
que el comienzo se conserve. La simulación considera conservado el comienzo solo si todas las
tramas desde «inicio de la racha − 128 ms» siguen disponibles para enviarse en orden o ya se
enviaron:
- los 128 ms de adelanto son el valor por defecto de `vad_delay_ms` de ESP-SR, una suposición y no
  una medida;
- una trama descartada antes, una silenciada detrás de otra ya entregada (enviarla cambiaría el
  orden) o una más antigua que la línea hacen la apertura no cubierta;
- campos `f` (valor 2 = cubierta) y `l` (tramas perdidas) del evento `open`.

**Conservar las tramas con VAD activo no demuestra que se conserve toda la voz humana**: el VAD
local puede no detectar voz (doble habla, voz suave, distancia) y el adelanto es una suposición.

**3.3 Latencia simulada.** Al abrir, el transmisor simulado rebobina sobre las tramas silenciadas
contiguas y el uplink pasaría a ir retrasado. Retardo = tramas en cola × 60 ms, como máximo
12 tramas (720 ms). Campo `c` del evento `open`; máximo acumulado `max_delay`.

**3.4 Recuperación simulada del retraso.** Con la puerta cerrada y tramas en cola, se descarta la
trama de la **cabeza** de la cola solo si su VAD estaba apagado (nunca una con VAD activo); así baja
el retardo. Se sigue observando en Listening sin intervenir. Evento `lag0` (ms desde la apertura,
`f` valor 4 = ya en Listening); contadores `dropped`, `delay_cleared`, `delay_clear_max_ms`.

**Modelo de la línea de retardo (simulado, no se retiene audio).**
- Una salida por ranura de 60 ms siempre; con la puerta cerrada y sin cola, la trama actual se
  sustituiría por silencio pero se conserva en la línea (las últimas 13 tramas).
- Las tramas reales salen en orden creciente, nunca dos veces; solo se rebobina sobre tramas
  silenciadas.
- Historial de 32 tramas: VAD por trama y estado por política (pendiente, silenciada, entregada,
  descartada).

## 4. Resultados sintéticos relevantes (no son mediciones físicas)

- **Reapertura con retraso pendiente.** Tras un cierre, si el VAD vuelve antes de que el retraso
  se haya recuperado, el adelanto de 128 ms anterior a la nueva racha ya se descartó desde la
  cabeza (eran tramas sin VAD). En la simulación (p0, racha de 1,2 s, huecos de 0 a 1600 ms en
  pasos de 32 ms): **12 de 12 reaperturas con retraso pendiente pierden el adelanto**; otras 2,
  ya con el retraso recuperado, también; **a partir de unos 448 ms después del cierre** todas las
  aperturas vuelven a estar cubiertas. Solo vale para esas condiciones simuladas.
- No se ha ampliado el algoritmo para corregir este caso.

## 5. Concurrencia

- Un productor (`audio_afe`) para el detector, la línea simulada, los contadores y el anillo de
  eventos; el reportero D2K2 (prioridad 0) es el único consumidor e impresor.
- `g_speaking` (1 byte, `main`) y `g_ref_last_ms` (4 bytes, `audio_input`): milisegundos de 32
  bits módulo 2³², `kRefNone = 0` = «no observada» (un instante real de 0 ms se guarda como 1),
  edad por resta modular, instante «futuro» = edad 0, edad limitada a 60 s. Válida mientras la
  marca tenga menos de 2³¹ ms (unos 24,8 días).
- **Solo `load`/`store`** sobre los atómicos compartidos: sin RMW, CAS, `exchange`, `fetch_*` ni
  atómicos de 64 bits (test de código).
- En el ESP32-S3, con `CONFIG_STDATOMIC_S32C1I_SPIRAM_WORKAROUND=y`, el compilador declara estos
  tipos «a veces lock-free» (`ATOMIC_*_LOCK_FREE == 1`): las RMW irían a `libatomic` con sección
  crítica. Por eso los `static_assert` del target comprueban `>= 1`, tamaño y alineación, **lo que
  no garantiza operaciones siempre lock-free**. La garantía de este código descansa en la regla
  «solo load/store» y en la inspección del ELF (§7). En el host se comprueba además
  `is_always_lock_free`.
- Anillo SPSC de 64 eventos: cabeza con release, cola con acquire; si se llena, descarta y cuenta
  (`drop=`).
- Sin locks, reservas ni log en los productores; el motor (2656 B) se reserva en PSRAM al arrancar
  el reportero y se publica una vez.

## 6. Salida (reportero 2K.2, cada 5 s)

- `D2K2: sg spk= spk_ms= ref_ms= vad_ms= runs= disc= starts= chunks= frames= drop= cost=n/sum_us/max_us
  p0=… p1=… p2=…`, acumulados. Por política:
  `opens/open_ms/uncovered/lost_frames/max_delay/closes_vad/closes_state/delay_cleared/delay_clear_max_ms/dropped`.
- `D2K2: sg-ev t= k= p= a= b= c= l= d= f= r=`, hasta 24 por informe:

| k | Campos |
|---|---|
| `spk_on` / `spk_off` | — / `a` ms en Speaking, `b` máscara de puertas abiertas al salir, `c` mayor retardo |
| `run` | `a` ms de VAD, `b` ‰ de fetches con referencia, `d` edad de la referencia al empezar |
| `open` | `a` persistencia (ms), `b` tramas desde el inicio − 128 ms, `c` retardo (tramas), `l` tramas perdidas, `d` edad de la referencia, `f` 1 = referencia, 2 = cubierta |
| `close` | `a` ms abierta, `b` retardo pendiente, `r` 1 = VAD apagado, 2 = fin de Speaking |
| `lag0` | `a` ms desde la apertura hasta retardo 0, `f` 4 = en Listening |
| `disc` | `a` ms de hueco entre fetches (0 = reset servido) |

`tts stop` y STT se comparan con las líneas que ya existen; no se registra texto.

## 7. Validación offline

**Tests** (`scripts/tests/test_shadow_gate.py`, `fixtures/shadow_gate_driver.cc`; sintéticos):

| Escenario | Resultado |
|---|---|
| Eco residual: 400 ráfagas de 32–256 ms en 212 s de Speaking | 0 aperturas |
| Voz cercana de 1,2 s | persistencia 320 / 512 / 512 ms; cubierta; retardo 7 / 10 / 10 tramas; cierre a 600 ms; recuperado |
| Orden corta de 400 ms | solo p0 |
| Voz suave / VAD intermitente 160 / 64 ms | solo p2; con huecos de 128 ms, ninguna |
| Cabeza con VAD activo y trama entrante sin VAD | la cabeza se entrega y el retardo no baja; descarte solo con la cabeza sin VAD |
| Reaperturas con retraso pendiente | §4 |
| Cambios Speaking/Listening | Listening sin decisiones; la salida cierra (`r=2`); retardo recuperado en Listening; ninguna racha cruza una salida |
| Reset P4 a mitad de racha, reset y vaciado del buffer con retardo pendiente, hueco de 250 ms | la racha se corta; la línea mantiene el orden; hueco detectado |
| Cobertura: 210 escenarios de fase y duración | 150 aperturas, todas cubiertas y entregadas en orden |
| Mezcla aleatoria con comprobador independiente tras cada fetch | 80 710 entregas, 5020 descartes, 591 rebobinados: una por ranura, en orden, ninguna duplicada, descartes solo sin VAD y con la puerta cerrada, rebobinados solo sobre silenciadas |
| Anillo con consumidor concurrente; edad de la referencia | orden y descartes contados; ninguna, límite, futuro, 0 → 1, vuelta de 2³² ms |

- UBSan sin errores; ThreadSanitizer sin avisos.
- Contratos: desactivado por defecto; sin variante; con el flag eliminado los 4 fuentes enganchados
  son idénticos byte a byte a `bae533b`; ningún hook entre la salida del AFE y el codificador;
  productores sin log, lock ni reserva; solo `load`/`store` en atómicos; el motor solo lo publica
  el reportero.
- `scripts/tests/test_bargein_diag.py`: una búsqueda de `#endif` encontraba el del hook nuevo; se
  acota a partir del `#if` correspondiente. Misma comprobación.
- Suite completa con IDF v6.0.3: **470 tests OK (5 skipped)**.

**Imágenes** (IDF v6.0.3, `build_variant.py`):

| Build | bin | ELF |
|---|---|---|
| `rel1` | `8227cfad…` (2 647 616 B) | `8f70bf3b…` |
| Flag desactivado | `f053e9fe…` (2 647 616 B) | `b53aac22…` |
| **Candidata en sombra** | `74e79ce615efe1592b8931636210951793a680c58f995857d70a92019a1c2820` (2 652 160 B) | `2a9315d40c89c1a5a0ef103b9ea2ac4ff4cc6fecc6fbaeb570a4e92257a28f24` |

**Flag desactivado frente a `rel1`.** sdkconfig efectivo idéntico; `.flash.rodata`, `.dram0.data`
e `.iram0.text` idénticos byte a byte; de 10 786 funciones difieren 5, todas solo en instrucciones
`movi` de números de línea de `assert`/`ESP_ERROR_CHECK` (19 bytes de `.flash.text`).

**Candidata frente a flag desactivado.** Solo difieren los 4 objetos enganchados y, en ellos, las
funciones esperadas (listener de estado, `HandleVoiceResult`, `ApplyPendingReset`, `StageBlock`,
`diag2k2::Report`, `StartReporter`) más las nuevas `shadowgate::*` y `sg::Report`.

**Inspección del ELF definitivo** (`tmp/build/elf_atomic_contract.py`): en los hooks y funciones
nuevas, la sombra no añade ninguna llamada `__atomic_*`/`__sync_*`, ninguna `s32c1i`, `rsil` ni
llamada de sección crítica. Las existentes son del código base y están igual con el flag
desactivado: `__atomic_exchange_1` en `HandleVoiceResult` y `ApplyPendingReset`,
`__atomic_compare_exchange_4` y una sección crítica en `ApplyPendingReset`, y dos secciones
críticas en `StageBlock`.

**Recursos.**

| Recurso | Cambio | Tipo |
|---|---|---|
| Flash | +4544 B de bin (`.flash.text` +4040, `.flash.rodata` +496) | medido |
| SRAM estática | +16 B (`.dram0.bss`) | medido |
| PSRAM | 2656 B (motor) | medido (`sizeof` en el ELF) |
| Pila `audio_afe` (1804 B libres en `rel1`) | `HandleVoiceResult` 64 → 80 B; cadena nueva tras el callback: `Chunk` 128 + `Decide` 112 + `Close` 80 + sumidero 32, unos 430 B en el peor caso | marcos medidos; suma estimada |
| Pila `audio_afe` en reset | `ApplyPendingReset` 80 → 96 B, más `Discontinuity` 64 + `EndRawRun` 64 | marcos medidos |
| Pila `audio_input` (4692 B libres) | `StageBlock` 48 → 48 B | medido |
| Pila D2K2 (2392 B libres) | `sg::Report` 96 B bajo `Report` (160 B) | medido |
| CPU | unos cientos de instrucciones por fetch de 32 ms; 160 comparaciones por bloque de 10 ms en `audio_input` | estimación; el equipo lo mide (`cost=`) |

Manifiesto: `tmp/build/candidate-sg-final-SHA256SUMS` (fuera de Git).

## 8. Límites

- **Doble habla.** Durante la reproducción, AEC + NLP muy agresivo pueden atenuar la voz del
  usuario y el VAD local puede no detectarla; los datos de r2/r3 sobre persistencia proceden de
  voz en Listening, sin reproducción.
- **Servidor.** No hay evidencia de cómo reaccionaría el servidor ante una puerta real (silencio,
  retardo o tramas descartadas); la sombra no lo puede observar.
- Resolución de 32 ms; el flanco del VAD se atribuye a la trama donde termina el fetch.
- La edad de la referencia compara tiempos de captura con tiempos de fetch: sirve para
  correlacionar, no para alinear.
- Un cambio de estado se atribuye a la salida del AFE, con su latencia de decenas de ms; el hueco
  de un reset no cuenta como VAD apagado; un reset de sesión al entrar en Speaking aparece como
  `disc a=0`.
- La pila real de `audio_afe` solo se mide en el equipo.

## 9. Protocolo físico futuro (no autorizado)

**Instalación.** Igual que `rel1`: una sola escritura de `74e79ce6…` en `0x20000` con
`verify-flash` y lectura de vuelta, regiones protegidas idénticas, recuperación a `rel1`
(`8227cfad…`). No mezclar con el ensayo de 120 s de la release, que se hace con `rel1`.

**Sesiones (captura redactada, hora anotada de cada paso).**
1. 5 min en Idle: identidad, línea `shadow gate: … PSRAM`, `cost`, pilas.
2. Tres TTS largos (≥ 2 min) en silencio total: aperturas por minuto de Speaking = falsas.
3. Diez interrupciones voluntarias anotadas: voz normal, suave, a 2–3 m, órdenes cortas («para»,
   «sí», «otra»), y con ruido ambiente.
4. Incidencias espontáneas que aparezcan (tipo L6 / 23:02).

**Análisis offline.** Por política, sin elegir ninguna: aperturas falsas por minuto;
interrupciones anotadas abiertas antes del `tts stop` del servidor; cobertura; latencia simulada;
recuperación; relación (solo descriptiva) con la edad de la referencia.

**Paradas.** `Tmr Svc`, `audio_afe` o D2K2 < 512 B libres, panic/WDT, cascada P4, `drop` del
anillo sostenido, regresión audible.
