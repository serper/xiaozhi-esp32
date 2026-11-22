# G-O — Preparación offline de la sonda mínima de afinidad Opus

## Resultado

Preparada la variante **`spuc-s3-n16r8-dualmic-st7789-go-affinity`**, con configuración B y una única dimensión experimental añadida: la sonda de fronteras de Opus. Se conserva el SKU anunciado **`spuc-s3-n16r8-dualmic-st7789`** de B/2C. No es el perfilador 2F con sus logs apagados: su opción, hooks, publicador, inventario y registros quedan fuera del código ejecutable.

Artefacto final:

```text
tmp/phase2go-evidence/diagnostic-artifacts/build/xiaozhi.bin
2610848 bytes
SHA-256 49b473602c725c03b76893ac8def90fb474ed5b5b80cb8763346527cdd7505a1
```

La partición **compilada** ota_0 está en `0x20000`, tamaño `0x3f0000`: margen de 1517920 B. No se consultó la tabla instalada ni el puerto. **No se accedió al dispositivo, flasheó o restauró ninguna versión.** La última información física sigue siendo 2F instalada y no aceptada; no se afirma un estado nuevo del hardware.

Se leyó íntegramente [el informe 2G](esp32s3-n16r8-dual-mic-phase2g.md), se conservó el estado local anterior y se trabajó en `dev/esp32s3-n16r8-dual-inmp441-aec`, HEAD `42a58bcd1e84eec024c3f7ccfc18bc532f13dcc2`. No se cambiaron prioridades, afinidades, buffers de audio, acústica, protocolos, GPIO o LCD. Sin push, merge ni modificaciones del Waveshare.

## Baseline e independencia de 2F

Referencia B archivada: `tmp/phase2e-evidence/b-artifacts/`, aplicación SHA `c35d316f7a6524016355d297ce97c03d7d64e743c0469e756d3078fc4fe2bfe7`. Se compararon su configuración y snapshot de código con la variante efectiva, no sólo el nombre del perfil.

**Delta de valores activos del sdkconfig respecto a B: únicamente `CONFIG_SPUC_OPUS_AFFINITY_PROBE=y`.** Permanecen:

| Configuración | G-O |
| --- | --- |
| `SPUC_TX_TRACE` | y, trazas B originales |
| `SPUC_AFE_FETCH_GATE` | n |
| `SPUC_SCHED_DIAGNOSTICS` / `SPUC_LATENCY_DIAGNOSTICS` | n / n |
| `FREERTOS_VTASKLIST_INCLUDE_COREID` / `FREERTOS_SMP` | n / n |
| Captura asíncrona, AEC, MMR, SE, VAD, WakeNet Alexa | Conservados de B |
| LCD normal | Modo 3, 1 MHz, sin patrones, igual a B |

Se verificaron símbolos de trazas B presentes y ausencia de `scheduling_trace::`/`spuc_sched_*` en el ELF. El comando de compilación del kernel no incluye `scheduling_kernel_hooks.h`; no se reutiliza un kernel con hooks sólo silenciados. El objeto de la sonda sólo importa reloj, getter de afinidad y funciones de logging para su publicador: no importa helpers `__atomic_*`/`__sync_*`, malloc/new, creación de tareas o inventario del scheduler.

Con las opciones B y la sonda apagada, el preprocesado de las unidades revisadas conserva los mismos tokens ejecutables que B: AudioService, AFE, transición de aplicación, códec dual y trazas B. Se excluyeron includes para comparar cuerpos con la misma lista de símbolos de configuración. En `mmr_ingress.h` se normalizó explícitamente el getter inline `Generation()`, añadido antes de G-O para 2F y no usado con este perfil; ésa es la única diferencia adicional del header. Su almacenamiento/capacidad y su comportamiento no cambian. Los campos extra y escrituras del perfilador están bajo su opción desactivada. No se eliminó trabajo previo de otras variantes para fabricar esta equivalencia.

Particiones, assets y `dependencies.lock` coinciden con B. La comparación de tokens es evidencia de aislamiento estático, no una prueba de neutralidad temporal del observador.

## Fronteras y contexto registrados

Un productor: **`opus_codec`**. Se excluyen deliberadamente las aperturas iniciales desde `AudioService::Initialize()` en la tarea principal: el objetivo es localizar el cambio de afinidad del trabajador, no mezclar tareas en el mismo registro.

| op | Frontera | Tasas registradas |
| ---: | --- | --- |
| 0 | `SetDecodeSampleRate`, incluida configuración, mutex y posibles cierres/aperturas | Tasa solicitada → salida del dispositivo |
| 1 | `esp_opus_dec_open` al reconfigurar desde Opus | Tasa del decoder → misma tasa |
| 2 | `esp_ae_rate_cvt_open` de salida | Fuente → destino del remuestreador |
| 3 | `esp_ae_rate_cvt_process` de salida, sin resize/move posterior | Fuente → destino del remuestreador |
| 4 | `esp_opus_enc_process` | 16000 → 16000 nominales |
| 5 | `esp_opus_dec_decode` | Tasa del decoder → misma tasa PCM, antes del remuestreo |

Cada par de 32 B conserva reloj monotónico inicial, duración de pared, afinidad antes/después, núcleo de ejecución antes/después, operación, tasas y flags. Se usa `xTaskGetCoreID(nullptr)` para la afinidad efectiva y `xPortGetCoreID()` para el núcleo real. Libre se conserva como `2147483647`. Las lecturas no son un snapshot atómico del scheduler; no se confunde migración de núcleo con cambio de afinidad ni pared con CPU.

Cuotas: **8 pares por operación y por contexto**, seis operaciones, dos contextos: **96 pares máximos**. Se amplió de las cinco fronteras del prototipo a seis para conservar tanto la configuración completa como la apertura concreta del decoder y la apertura anidada del remuestreador. No se amplió ningún buffer de audio.

Los contextos son **pre_voice** y **voice_seen**, separados para que el sonido local de arranque no agote la cuota reservada tras actividad de voz. Son hechos observados por el trabajador, **no etiquetas de origen del paquete**: un bit pegajoso indica que vio activo `AS_EVENT_AUDIO_PROCESSOR_RUNNING`; se conservan además los bits processor/testing del snapshot de esa iteración del trabajador. Un sonido local posterior a esa activación pertenece al segundo contexto, y un paquete llegado antes de observarla puede quedar en el primero. No se modifica `AudioStreamPacket` ni el protocolo para inventar procedencia TTS/local. Esta limitación debe respetarse al interpretar una futura captura.

Flags:

| Máscara | Significado |
| --- | --- |
| 1 | El trabajador ya observó procesamiento de voz activo; selecciona la segunda cuota |
| 2 | Processor activo en el snapshot de contexto de esa iteración |
| 4 | Audio testing activo en ese snapshot |
| 8 | Afinidad distinta entre entrada y salida de esta llamada |
| 16 | Afinidad distinta al comenzar respecto a la última frontera terminada: cambio fuera/entre regiones medidas |

Congela ante cualquier cambio de afinidad registrado, al llenar los 96 pares o al alcanzar **128 intentos de frontera en contexto voice_seen**. El último límite evita esperar indefinidamente a operaciones que no ocurren o a cuotas de apertura nunca utilizadas. No cambia el flujo de audio: una frontera sin cuota o congelada ejecuta igualmente su llamada original, sin snapshots.

`reason=1` significa cambio de afinidad; `reason=2`, presupuesto. Un primer par que ya entra fijado no prueba que su cuerpo causara la fijación. Una región de configuración exterior puede incluir mutex, logging anterior existente y ramas que no quedan individualizadas; las regiones internas ayudan a acotarla. No se declara una instrucción FPU concreta a partir de un par que abarca varias llamadas.

## Memoria, concurrencia y publicación

`opus_affinity_model.h` implementa el modelo sin SDK, locks, heap o formato de texto. `opus_affinity_probe.*` suministra getters y entrega/publicación. El modelo y la palabra de entrega son estáticos y se sitúan explícitamente en SRAM interna mediante `DRAM_ATTR`; no se usan circulares PSRAM.

Las fronteras son anidadas: configuración puede contener aperturas. Se reserva el slot antes del cuerpo y se completa al salir mediante RAII, también en retornos de error. **Congelar no permite publicar hasta que todas las fronteras activas hayan terminado.** Esto evita que el publicador lea el par exterior mientras todavía se escribe.

La entrega usa release/acquire sobre una palabra atómica de 32 bits. La primera prueba S3 rechazó una aserción sobre atomicidad libre de locks del tipo de un byte; la entrega final se validó por código generado: loads/stores con orden de memoria sin llamadas a helpers de locks. No se necesitan RMW/CAS ni spinlocks del perfilador. Tras la entrega, el productor no modifica registros ni contadores del modelo. Las lecturas del consumidor son inmutables; el publicador es el único que modifica su cursor.

No hay tareas nuevas. Se utiliza el timer de diagnóstico de B, **FreeRTOS timer daemon, prioridad 1, stack configurado 2048 B, cadencia 5 s**. No el esp_timer de prioridad alta ni las tareas de audio.

Se espera a dos callbacks consecutivos con procesador de voz desactivado y reproducción drenada. Después se publica **una sola captura**, cabecera una vez y cada índice una vez, drenando como máximo cuatro pares por callback. Se pausa si vuelve la actividad y exige de nuevo dos comprobaciones seguras. Como máximo hay cinco líneas adicionales en el primer callback y cuatro en los siguientes; no hay ráfaga de 97 líneas ni publicación periódica de inventarios. En quietud continua el límite de 96 pares puede necesitar unos dos minutos para drenar. Una vez terminado no vuelve a tomar el mutex de reproducción por esta sonda.

La comprobación de quietud no es una reserva exclusiva frente a tráfico que llegue inmediatamente después. La publicación permanece fuera de las rutas críticas y acotada; **su efecto temporal requiere medición física**. La sonda comprueba habilitación/cuota antes de relojes/getters; tras congelar también evita nuevas lecturas de event bits por su contexto.

No se ejecutan floats artificiales, cebado del encoder, cambios de afinidad, manipulación del coprocesador ni modificaciones de bibliotecas. El objeto de la sonda no contiene instrucciones FPU/`ee.*`. Aun así, añadir código entero puede cambiar cuándo y en qué núcleo se alcanza el primer uso real de FPU: no se da por exonerado el efecto observador.

## Coste comprobado frente a B

| Recurso | B → G-O |
| --- | --- |
| Aplicación | 2606640 → 2610848 B (**+4208 B**) |
| `.dram0.data` | +3120 B |
| `.dram0.bss` | +16 B |
| SRAM estática adicional total de esas secciones | **3136 B** |
| `.flash.text` | +872 B |
| `.flash.rodata` | +224 B |
| Modelo / payload de pares | 3112 B / máximo3072 B |
| Nuevas tareas / buffers de audio | 0 / 0 |

Las diferencias de secciones y tamaño de imagen incluyen alineación; no se deben sumar de nuevo como recursos independientes. No hay asignaciones por evento. Hasta 192 snapshots para 96 pares; cada snapshot lee reloj, afinidad y núcleo, más escrituras enteras al registro. Las fronteras sin cuota no llaman a esos getters. Hay ramas/llamadas residuales de sonda y un contador de presupuesto antes de congelar: no se declara coste cero.

Frames estáticos compilados: `OpusCodecTask` **272 B**, `SetDecodeSampleRate` **96 B**, `LogDiagnostics` **288 B**, iguales a B; constructor Scope **48 B**, destructor **32 B**, `ReportIfSafe` **96 B**. Los nuevos callees y la anidación sí consumen stack adicional en la cadena de llamadas. No se han medido HWM, CPU o heap libre de G-O en hardware ni microsegundos de overhead.

## Archivos e integración

- Nuevos `main/audio/opus_affinity_model.h`, `opus_affinity_probe.h` y `.cc`: cuotas, fronteras, entrega inmutable y publicación.
- `main/audio/audio_service.cc`: fronteras sólo bajo la nueva opción; las llamadas reales conservan parámetros, retornos y orden.
- Códec de esta placa: invoca el publicador desde su timer existente cuando procede. Otras placas no lo llaman.
- `main/Kconfig.projbuild`: opción por defecto n, limitada a esta placa y a trazas B, incompatible con Gate/perfilador2F/latency profiler.
- `main/CMakeLists.txt`: compila el adaptador únicamente con la opción activa.
- `config.json` de esta placa: perfil independiente G-O basado en B.
- `scripts/tests/test_opus_affinity.py`: modelo, anidación, entre-fronteras, cuotas, adapter real y publicación acotada; actualización de selección de variantes en `test_spuc_dualmic.py`.

El código del perfilador 2F se conserva para sus variantes previas, **no está habilitado en G-O**. No se añade instrumentación MMR nueva: la investigación de controles MMR sigue separada.

## Pruebas y compilaciones realmente ejecutadas

- Prototipo archivado 2G: **5/5 casos ejecutados**, incluidos los cuatro pendientes. Se suministró un toolchain host privado sin cambiar sus pruebas archivadas: el runner sólo elimina el skip que buscaba headers exclusivamente en `/usr/include/c++`. Retorno/call-count, cuotas, migración sin pin y envejecimiento de bloque con la cola real, correctos.
- Nueva sonda: **6/6** casos con C++23 y UBSan, incluidos adapter real con SDK simulado, entrega anidada, ausencia de snapshots tras congelar, pausa y drenaje acotado y sin duplicados. El SDK simulado no reproduce FPU, FreeRTOS o tiempos ESP-SR.
- Suite host completa final: **215 casos, 5 omisiones, sin errores ni fallos**. Las omisiones son dependencias opcionales: dos clases cJSON/mbedTLS, dos pruebas de assets con numpy/Pillow/packaging y una OpenSSL. Se usó `ASAN_OPTIONS=detect_leaks=0` por falta de soporte de LeakSanitizer bajo el entorno restringido; no se presenta detección de fugas con LSan. UBSan y las comprobaciones de los tests siguen activos.
- ESP-IDF **6.0.3**, commit `90f3513994c7109a23f6a60599e340ba9a5e2673`: compilación S3 final y empaquetado verificados; C3 `xmini-c3` y P4 `esp32-p4-function-ev-board` construidos en snapshots aislados. Ninguna sonda ni perfilador aparece en sus símbolos, y sus configuraciones no activan G-O. No se usó el worktree del Waveshare para esas regresiones.
- Comparación con configuración B, tokens, assets, particiones, símbolos del kernel, SRAM interna, frames y hashes de recuperación: evidencias en el manifiesto.
- `git diff --check` e integridad de los archivos protegidos de Waveshare correctos. Se preservaron los cambios anteriores y los artefactos 2C, B y 2F.

Los primeros intentos de host fallaron por herramientas/headers ausentes y el primer S3 por la aserción atómica descrita. Los logs se conservan como intentos, no como validaciones finales. Se extrajeron paquetes host compatibles con GCC15 en el directorio privado, con wrappers para headers/backend/linker y alias python; no se instalaron paquetes del sistema ni se cambió la configuración global de Git.

## Artefactos y reproducción

Evidencias privadas e ignoradas: `tmp/phase2go-evidence/`. El manifiesto identifica el informe, todos los artefactos finales, fuentes y scripts, baseline B, recuperación 2C y 2F, SDK y toolchain.

Procedimiento repetible desde este worktree y sus dependencias fijadas:

```sh
source $IDF_PATH/export.sh
python tmp/phase2go-evidence/build_s3.py
```

El wrapper usa las funciones canónicas de `scripts/build.py` y las opciones B archivadas más G-O. Conserva expresamente **BOARD_NAME normal**, como el ensayo B controlado; seleccionar sin más el nombre con sufijo del catálogo puede anunciar ese sufijo al servidor. El nombre de artefacto G-O y el SKU se documentan por separado. No se cambió `scripts/build.py` para hacerlo.

`source-snapshot/`, `source-hashes.json`, `worktree.patch`, `baseline-options-b.json`, `controlled-options.json`, `sdkconfig`, lock de dependencias y comandos de compilación permiten reconstruir los inputs locales. El script modifica sólo el sdkconfig/build del worktree de pruebas por el procedimiento de ESP-IDF. La receta reproduce configuración y fuentes; **no se ha demostrado identidad byte a byte entre dos builds limpios**, que puede depender de timestamps/metadatos de compilación. El hash autorizado para una futura instalación deberá ser el del binario archivado concreto, nunca una reconstrucción supuestamente equivalente.

Los binarios intermedios de esta preparación no son entregables. El final identificado arriba se debe obtener exclusivamente de `diagnostic-artifacts/`, cuyo `sha256.json` y manifiesto permiten verificar su identidad. Los comandos sugeridos para flash que imprime `idf.py` son salida del build: **no se ejecutaron**.

## Protocolo físico pendiente y criterios de interpretación

Requiere autorización expresa nueva. Antes: identidad USB/MAC/S3, puerto libre, hash final, tabla real/ota_0, estado de aplicación y preservación/respaldo NVS/OTA; una sola escritura de aplicación y verificación independiente si se autoriza. No combinado, borrado global ni rollback automático.

Usar descriptor UART único durante la ventana. Comprobar arranque directo LCD, SKU normal, AFE/WakeNet, voz breve y cierre antes de explicación larga, música e interrupción TTS. Anotar los cortes y tasas reales, incluida diferencia entre sonido local16k y TTS24k. Dejar quietud suficiente para la publicación, conservando todos los índices declarados por su cabecera; si empieza otra reproducción, el drenaje puede quedar aplazado.

- `flags&8` en RateOpen y afinidad libre→0 acota el cambio a esa llamada; no prueba por sí solo la instrucción FPU exacta.
- `flags&16` con antes ya fijado señala una región no capturada entre fronteras; no adjudicarlo al cuerpo siguiente.
- Un core_before distinto de core_after con afinidades libres iguales sólo muestra migración.
- Congelación por presupuesto sin cambio no demuestra ausencia de auto-pinning posterior.
- No comparar con afinidades de B nunca medidas, ni inferir que el microcorte está corregido porque el objeto de sonda carece de FPU.

Parar ante cortes extremos, fallo de sesión, watchdog, excepción o pérdidas sostenidas y conservar logs. **No hay aceptación física de G-O ni causa única demostrada; 2F no se ha sustituido.**
