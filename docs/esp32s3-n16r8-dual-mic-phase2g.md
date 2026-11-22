# Fase 2G — Afinidad Opus y efecto observador, investigación offline

## Resultado y alcance

**No hay una causa exclusiva demostrada de la regresión 2F.** Hay dos hallazgos que permiten diseñar ensayos más selectivos:

1. El auto-pinning de este FreeRTOS Xtensa afecta a excepciones de coprocesador. El binario realmente enlazado contiene instrucciones FPU en `esp_ae_rate_cvt_open` y en su generación de coeficientes. La apertura del remuestreador 24→16 kHz ocurre dentro de `opus_codec` en la misma ventana donde se observa su fijación al Core 0. Es un candidato concreto adicional al encoder, **no una atribución dinámica de la instrucción causante**.
2. El perfilador realiza trabajo frecuente en las tareas medidas y en hooks globales, incluso con los circulares congelados. Sus métricas de hook no incluyen todo ese coste. Publicación, inventario, locks y escrituras PSRAM deben separarse experimentalmente.

El episodio MMR muestra espera de control detrás de feed/fetch; no muestra un reset vendor que consuma 86 ms de CPU. Se propone investigarlo independientemente de Opus.

Trabajo del 19-11-2026 en `dev/esp32s3-n16r8-dual-inmp441-aec`, HEAD `42a58bcd1e84eec024c3f7ccfc18bc532f13dcc2`. Se leyó íntegramente el informe de validación 2F y se verificaron los manifiestos offline y físicos, sus informes y archivos indexados. Se preservaron los cambios locales anteriores. **No se abrió el dispositivo, ni UART; no se flasheó, cambió firmware funcional, prioridades, afinidades, buffers o acústica; tampoco hubo push, merge o cambios en Waveshare.** Según el último ensayo, 2F permanece instalada y no está aceptada funcionalmente. No se volvió a comprobar el dispositivo.

Fuentes principales: [validación 2F](esp32s3-n16r8-dual-mic-phase2f-validacion.md), [preparación 2F](esp32s3-n16r8-dual-mic-phase2f.md), fuentes locales y ELF final archivado. No se sustituyeron sus mediciones por una simulación. Evidencias nuevas privadas e ignoradas: `tmp/phase2g-evidence/`.

## Qué está medido y qué permanece abierto

| Categoría | Evidencia / límite |
| --- | --- |
| Observación humana 2F | Voz totalmente entrecortada; interfaz directa y cierre correcto. Se paró tras voz breve. No se ensayaron música ni interrupción TTS. |
| Medición física archivada | `opus_codec` primero sin afinidad, después afinidad 0; paquetes pendientes mientras PCM se entrega tarde; 1 drop y 2 expired MMR en el cierre. |
| Inferencia estática | El SDK puede fijar la tarea al ejecutar una operación de coprocesador; resampler y coeficientes contienen FPU; el perfilador añade locks y trabajo sobre ambas CPU. |
| No demostrado | Instrucción que fijó Opus, afinidad en B/2C/2D, un underrun DMA inequívoco, causa exclusiva del entrecortado, división completa Ready/Blocked durante fetch. |

## Afinidad efectiva: mecanismo y rutas candidatas

### SDK realmente utilizado

Se revisó ESP-IDF **6.0.3**, commit `90f3513994c7109a23f6a60599e340ba9a5e2673`, sin cambiar de SDK. Configuración archivada: dos núcleos, `CONFIG_FREERTOS_SMP` desactivado (implementación IDF FreeRTOS, no el kernel Amazon SMP alternativo). No se presupone que las conclusiones de sus getters sean iguales en otro port.

En `components/xtensa/xtensa_vectors.S`, `_xt_coproc_exc` obtiene el índice del coprocesador a partir de EXCCAUSE y llama a `XT_RTOS_CP_EXC_HOOK`. En `components/freertos/FreeRTOS-Kernel/portable/xtensa/portasm.S`, `_frxt_coproc_exc_hook` escribe el núcleo actual en `TCB.xCoreID` si el scheduler está activo y no está atendiendo una ISR. **No restringe ese cambio al CP0/FPU.**

La descripción del S3 en `components/xtensa/esp32s3/include/xtensa/config/tie.h` declara dos coprocesadores, máscara `0x09`: CP0 `FPU` y CP3 `cop_ai`. Esto obliga a examinar también bibliotecas optimizadas; no convierte cada instrucción DSP o multiplicación entera en una excepción CP3. Una llamada a un helper software `__muldf3`, por sí sola, tampoco prueba uso de FPU hardware.

No se encontraron cambios explícitos de afinidad de `opus_codec` en la ruta de aplicación revisada. El mecanismo anterior es compatible con las muestras físicas; no se capturó EXCCAUSE/EPC del primer uso en ese ensayo.

### Ventana física y remuestreo

El último inventario anterior conserva afinidad libre alrededor de 99,49 s; la muestra en **104390594 µs** ya informa afinidad 0. En esa ventana hay inicio de conversación/encode y configuración de reproducción:

- Log a ~100,388 s: servidor a **24000 Hz**, salida del dispositivo a **16000 Hz**.
- Log a ~102,588 s: `Resampling audio from 24000 to 16000`.
- `AudioService::Initialize()` abre inicialmente decoder y encoder de 16 kHz desde su tarea llamante. Esa inicialización no fija por sí misma a otra tarea creada posteriormente.
- `AudioService::OpusCodecTask()` ejecuta `SetDecodeSampleRate`, decode, remuestreo de salida y encode en el mismo trabajador.
- Al cambiar a 24 kHz, `SetDecodeSampleRate` cierra/abre decoder y llama a `esp_ae_rate_cvt_open` **desde ese trabajador**. El remuestreo posterior llama a `esp_ae_rate_cvt_process` allí también.

La reproducción del sonido local anterior no coincidió con una fijación observada de Opus. Eso hace relevante distinguir su ruta de 16 kHz de la respuesta remota de 24 kHz, pero no exonera todas las ramas del decoder ni demuestra que todo el sonido local se ejecutara sin FPU.

### Inspección de las bibliotecas y del ELF final

Dependencias fijadas: `esp_audio_codec` **2.5.0**, `esp_audio_effects` **1.3.0~1**, ESP-SR **2.4.7**. Se examinaron sus archivos locales y el ELF correspondiente a la aplicación 2F final, sin recompilar ni sustituir las bibliotecas.

| Ruta enlazada | Resultado estático |
| --- | --- |
| `esp_opus_enc_process` → `opus_encode` / SILK / CELT | Hay código de punto fijo y rutinas DSP enteras. La exploración conservadora no encontró una instrucción FPU alcanzable resuelta, pero conserva llamadas indirectas y saltos sin resolver. **No prueba ausencia de FPU/CP en todas las ramas.** |
| `esp_opus_dec_decode` y apertura de decoder | Misma cautela: no se identifica por esta inspección una instrucción ejecutada que causara el cambio. PLC, configuración y ramas de formato no quedan exonerados globalmente. |
| `esp_ae_rate_cvt_open`, dirección `0x420b721c` | Bloque coherente en `0x420b7549`: `float.s f0,a2,0`, `float.s f1,a3,0`, `ssi`, `rfr`, `wfr` y comparación flotante. **Uso de FPU en una ruta de apertura demostrado estáticamente.** |
| `fa_fir_lpf_cof_use_blackman`, `0x420b7b94` | Bloques con `lsi`, `float.s`, `sub.s`, `wfr`, `mul.s`; candidato de generación de coeficientes alcanzable desde apertura. |
| `esp_ae_rate_cvt_process` | La exploración no resuelve todos los destinos indirectos; no se declara libre de coprocesador. |
| Asignaciones, callbacks y código alrededor de las llamadas | También transcurren en Opus; un sondeo sólo del cuerpo encode/decode no cubre toda la tarea. |

La presencia de FPU en una rama enlazada **no demuestra que la configuración 24→16 recorriera precisamente esa rama en 2F**. Es el primer límite que debe resolver un sondeo de fronteras.

Se evitaron falsos positivos del desensamblado lineal: las bibliotecas contienen literales/datos en texto; interpretarlos como instrucciones produce supuestas FPU/`ee.*` espurias. Se conservaron los barridos iniciales como **no validados**, y se usaron bloques desde destinos de salto y una exploración conservadora del flujo para los hallazgos positivos. Los destinos no resueltos impiden usarla como prueba negativa.

Para el análisis GNU se generó un ELF privado **`analysis-only-no-flash.elf`**, retirando metadatos `.xt.prop`; se contrastaron los bytes de todas las secciones ejecutables con el ELF original. **Es una herramienta de análisis, no un artefacto instalable ni de recuperación.** El original y su hash permanecen intactos. Los extractos finales `rate-open-fpu.txt`, `fir-fpu.txt` y `cfg-paths.json` permiten revisar los positivos sin aceptar los barridos iniciales.

### Cambio mínimo propuesto para observar, sin fijar

El SDK ya ofrece `xTaskGetCoreID(nullptr)`. En esta configuración devuelve `TCB.xCoreID`; `xPortGetCoreID()` devuelve el núcleo donde se ejecuta la lectura. **Son magnitudes distintas.** Se puede conservar el sentinel `2147483647` sin activar el inventario global `vTaskGetInfo` ni cambiar afinidades. Los tres getters de una muestra no son una lectura atómica del planificador: una migración entre lecturas sigue siendo posible.

Propuesta: medir antes/después de las primeras llamadas reales a apertura/configuración de decoder, decode, apertura del remuestreador, proceso del remuestreador y encode. Registrar operación, tasas, contexto, afinidad, núcleo y reloj monotónico; misma llamada real, parámetros y retorno. No ejecutar un encode ficticio ni una operación float para «preparar» la tarea, no mover la inicialización a otro núcleo y no deshacer el auto-pinning.

La especificación offline `boundary_probe.h` reserva **80 pares de 32 B**: ocho por operación en dos contextos, arranque/local y conversación. El registro completo ocupa **2584 B** en el objeto S3. El presupuesto por operación/contexto impide que el sonido local consuma toda la observación de la primera conversación. Conservar contexto no equivale a identificar inequívocamente el origen de red del paquete: debe etiquetarse según lo realmente conocido.

Un escritor (Opus), memoria interna estática en una futura integración, sin asignaciones, logs, locks globales ni CPU hooks. Se comprueba habilitación/cuota **antes** de leer relojes/getters. Congela al observar libre→core o al agotar su capacidad. El consumidor sólo puede leer tras una entrega explícita de propiedad inmutable mediante notificación; los métodos del prototipo no constituyen por sí solos sincronización entre tareas. La publicación sería única y diferida hasta idle/reproducción drenada, reutilizando un contexto de baja prioridad existente. No añadir una tarea que cambie la planificación del experimento.

La comprobación SDK compiló únicamente un adaptador privado y un uso de `Queue::Fresh`, sin enlazar firmware. Sus instrucciones propias no incluyen FPU/`ee.*`; llaman a los getters previstos. Frames estáticos del compilador: snapshot **48 B**, wrapper **80 B**, comprobación Fresh **32 B**; no son high-water marks ni coste temporal medido. El coste de dos snapshots por llamada seleccionada debe medirse físicamente. No se demuestra neutralidad sólo por ser pequeño.

Si la afinidad ya está fijada antes de una frontera, no se atribuirá el cambio a la llamada siguiente. Se debe acotar la región anterior (incluidos cierre/configuración/asignaciones/callbacks) en otro experimento. Un cambio libre→0 alrededor de `RateOpen` respaldaría esa región, no necesariamente una única instrucción. Capturar PC/EXCCAUSE en el hook de excepción queda como alternativa posterior, mucho más invasiva: requiere preservar ABI/contexto y una revisión separada del port; **no se propone como primer cambio ni se ha modificado el SDK**.

## Coste del observador 2F

### Rutas críticas y locks

Revisión de `scheduling_trace.h`, `scheduling_model.h`, `scheduling_kernel_hooks.h`, `scheduling_report.cc` y puntos de llamada:

- Cada hook global de switch/Ready toma `scheduler_lock`, compartido entre núcleos, busca tareas en hasta **32 slots**, lee reloj y actualiza contadores. No hace UART ni asignaciones. Incluso la condición `hooks_enabled` se comprueba dentro del lock.
- `Cpu()` toma ese lock y consulta el reloj; `Record()` toma `scheduler_lock` y después `event_lock`, construye un evento de **48 B** y visita los dos recorders. `Context()` añade otros dos locks por bloque MMR.
- Un span completo ordinario supone por inspección aproximadamente **10 lecturas de reloj y 7 entradas a locks del perfilador**, sin contar el trabajo del cuerpo, hooks que lo interrumpen ni `Trigger`. No es una calibración en microsegundos.
- Se instrumentan rutas muy frecuentes aunque no haya espera: 17311 InputRead, 17279 InputLock, **17238 ControlWait**, 17237 MmrHeld y 11253 Fetch en los agregados. `ControlWait` crea el span incluso con flags limpios.
- Hay llamadas al registro mientras la aplicación mantiene `audio_queue_mutex_` o `input_buffer_mutex_`. No se identificó un ciclo inverso probado de adquisición, pero sí extensión de regiones protegidas y competencia por spinlocks con interrupciones deshabilitadas. **Un spinlock no aplica herencia de prioridad como un mutex FreeRTOS.**
- Los spans usan un modelo de tiempo ejecutándose calculado por hooks. Incluye ISR/observador y errores de borde; no es CPU útil pura del vendor.

### PSRAM y congelación

Los recorders se asignan explícitamente con `MALLOC_CAP_SPIRAM`. Los dos contadores independientes permiten comprobar la aritmética del último snapshot:

```text
r0: 160135 overwritten + 384 retenidos + 83595 omitted = 244114 llamadas
r1:      0 overwritten + 366 retenidos + 243748 omitted = 244114 llamadas
```

No son 244114 eventos UART: es actividad de `Record` inferida de sus contadores. Antes de congelar, se almacenan al menos **160885 eventos**, equivalentes a **7722480 B de payload** escrito a PSRAM, sin contabilizar metadata, caché o bookkeeping. Es volumen lógico de escrituras, **no ancho de banda físico ni tiempo de espera medidos**.

Después de congelar se evita copiar el evento completo, pero se siguen leyendo flags e incrementando `omitted` en los objetos PSRAM; el adaptador ya pagó relojes, contexto y locks. No basta con limitar la tasa de impresión a 20 registros/s para limitar el coste de producción. La captura/contador final ronda 1,3 mil llamadas/s sobre ~186 s; los bordes del snapshot no son una ventana exacta de benchmark.

### Publicación e inventario

El publicador de prioridad 1 drena hasta cuatro registros cada 200 ms, y aproximadamente cada 5 s toma inventario de todas las tareas mediante `uxTaskGetSystemState`. Ese camino protege/suspende el kernel y recorre stacks para HWM; los stacks externos pueden añadir acceso PSRAM. Copia y limpia las 27 estadísticas bajo `event_lock` (864 B cada operación), y formatea/publica las líneas fuera de ese lock.

**Ampliación respecto al informe 2F:** revisando todas las ventanas, `inventory_us` alcanza **7399 µs** alrededor de 38,006 s. Los 4775 µs del informe previo se referían sólo a las primeras muestras revisadas. La medida es pared de la llamada de inventario, no una prueba de que ambas CPU o un lock concreto estuvieran bloqueados exactamente ese tiempo.

Reanálisis ponderado de ventanas completamente contenidas en cada intervalo (porcentaje de un núcleo):

| Intervalo aproximado | Ventanas | CPU `sched_report` |
| --- | ---: | ---: |
| 14–53 s, drenaje TX local | 6 | 11,27 % |
| 53–99 s, idle posterior | 8 | 7,14 % |
| 100–125 s, conversación | 4 | 8,03 % |
| 125–170 s, drenaje MMR | 7 | 11,67 % |
| 170–186 s, idle final | 3 | 7,17 % |

La correlación con drenaje respalda coste de publicación, pero son fases con cargas distintas, no una ablación controlada. Parte del trabajo de medida se carga a audio y no a `sched_report`. Su prioridad baja no evita interferencias por caché, spinlocks, kernel y UART; tampoco prueba que sea la causa exclusiva.

`hook_sum=598854 µs`, 433587 llamadas, cuerpo máximo 3 µs: excluye entrada, espera por lock y salida. **No es el coste total de hooks ni del perfilador.** `record_max=52001 µs` empieza antes de sus locks y puede incluir desplanificación; no demuestra una sección crítica de 52 ms. No se dispone de calibración sin observador ni de las afinidades efectivas de la referencia B.

### Circular TX prematuro

El disparo TX a **13212613 µs**, `reason=3`, se produce por edad de paquete durante sonido local. La lógica usa edad >60 ms sin distinguir ese sonido de la conversación remota. No se rearma; por eso el circular no conserva el inicio TTS posterior. Que un paquete local se encole con antelación no demuestra un microcorte.

La instrumentación mínima debe usar presupuestos separados por operación y contexto, y armar la captura TTS según una transición/conocimiento real de sesión. No considerar cualquier `Receive` una recepción TTS de red. Para MMR, mantener un disparador separado por pérdida/espera, sin gastar su posthistoria con todos los eventos TX. El filtro debe ocurrir antes del trabajo de registro, no sólo en el publicador.

## MMR: lo que explica la cronología y lo que falta

La captura 2F conserva 384 registros del episodio y termina ~43 ms después del disparo por cuota de 96 eventos posteriores. Conserva el episodio limitado; no toda la recuperación futura.

| Tiempo monotónico µs | Hecho registrado |
| ---: | --- |
| 124937615 | Feed comienza, seq11180, generación11, mantiene `input_buffer_mutex_`. |
| 124952655 | Reset solicitado, generación12; se registra un flushed. |
| 124964210… | Intentos de `try_lock` de control fallan mientras feed mantiene mutex. |
| 124993586–125091266 | Fetch: ~97,679 ms pared / 0,816 ms ejecutándose. |
| 125017755 | Feed termina: 80,140 ms pared / 48,615 ms ejecutándose. |
| 125017888 | Ingress extrae seq11183/gen12; EOF124956909. Bloque fuera de cola, todavía no entregado a AFE. |
| 125017903–125104490 | ControlWait: 86,586 ms pared / 0,204 ms ejecutándose. |
| 125091328–125091351 | Reset vendor real: 23 µs; control posterior ~22 µs. |
| 125104389 | Saturación retira seq11184/gen12, EOF124966906: **drop real**. |
| 125104506 | El bloque retenido11183 ya no es fresco: ~147,6 ms; expiración real. |

**Mecanismo proximal respaldado:** ingress espera control con un bloque ya extraído; captura continúa y llena la cola. Hay un feed largo previo, fetch tarda en volver y después ingress tarda en reanudarse. El reset en sí es muy corto. No se atribuyen 86,6 ms a cálculo del reset ni todos los 97,7 ms a computación vendor. `ControlWait` usa `vTaskDelay(1)` mientras flags están pendientes: incluye espera voluntaria y retorno tardío a ejecución.

Totales finales del ensayo: MMR **1 drop / 2 expired / 10 rejected / 7 flushed / 0 gaps**, accepted16826, máximo12. No se fusionan categorías ni se reclasifican como intencionadas. El segundo expired es compatible con un Pop posterior antiguo, pero no tiene identificación de secuencia inequívoca. RX **2 drop / 1 gap**, aparecidos en conexión inicial y estables después, son otra capa distinta.

Para distinguir causas sin ampliar cola:

1. En un experimento MMR independiente, conservar solicitud de control, primera/última comprobación fallida de mutex y cantidad de fallos, adquisición real, inicio/fin vendor, generación solicitada/aplicada, feed/fetch begin/end, bloque retenido y profundidad máxima. Los contadores drop/expired/flushed/rejected deben tener campos separados y registrar la identidad del bloque realmente perdido.
2. Usar relojes monotónicos y buffers acotados por productor en SRAM interna, sin lock global del observador. Escrituras desde captura sólo para umbrales/pérdidas; no registrar tres eventos por cada 10 ms. Definir entrega congelada y publicación posterior. Sin asignaciones por bloque ni copia adicional de PCM.
3. Reservar historia anterior y posterior por rol y duración: la cuota actual de 96 eventos sólo retuvo 43 ms. Un presupuesto específico de controles/feed/fetch/cola evita que TX lo agote. Registrar omisiones del observador sin confundirlas con pérdidas MMR.
4. En otro ensayo, añadir sólo muestreo de estado de las tareas objetivo, por ejemplo cada 20 ms durante una ventana limitada de 500 ms tras un precursor. Un estado Blocked es una muestra, no prueba de cuál mutex/vendor espera; Ready sin CPU sugiere desplanificación. No hacer inventario global ni recorrido HWM en ese intervalo. Necesita trigger previo al drop para cubrir la causa, no sólo sus consecuencias.
5. Sólo si sigue siendo insuficiente, instrumentar de forma dirigida Ready/switch de esas tareas o wrappers de las primitivas de espera realmente llamadas por ESP-SR, identificadas en la versión enlazada. Filtrar por tarea y región fetch antes de registrar. No cambiar argumentos, timeout ni retorno; no modificar el vendor. Un wrapper de espera mide también tiempo hasta ser replanificado: hace falta el despertar/Ready para separar ambas partes. Esta opción está **por preparar**, no se afirma que exista ya una traza interna completa.

Estos datos separarían: dueño de mutex y duración de retención; espera vendor entre entrada/salida; y tramos Ready sin despacho. Hasta entonces, pared menos ejecutándose mezcla espera, preempción, logging e imprecisión del observador. Las tareas privadas ESP-SR no quedaron identificadas inequívocamente como tareas separadas; se conserva esa limitación.

## Matriz causal y experimentos incrementales propuestos

Referencias: B funciona con reservas; A aisló Gate y tuvo chasquidos/saturación; 2D y 2F tuvieron cortes extremos. **2F tiene Gate desactivado**: Gate no es condición necesaria para esa severidad. No demuestra que Gate sea inocuo para MMR ni que las trazas B sean neutrales. El cierre correcto en 2F y B no permite explicar retrospectivamente el END de 2D.

Encode y decode comparten tarea: una llamada o espera de encode puede posponer el siguiente decode aunque la cola decode tenga paquetes. En 2F hubo decode de hasta116 ms de pared con máximos ejecutándose menores de8,5 ms y edades hasta1,85 s. Eso respalda servicio tardío; no demuestra que cambiar prioridades/afinidad ni separar tareas sea ya la solución. El remuestreo ocurre fuera del span Decode, otra razón para no adjudicar toda la pared de producción PCM al decodificador.

Los experimentos siguientes son **diseños offline, no binarios preparados para instalar**. Cada comparación mantiene SKU B/2C, audio, LCD, colas, tasas negociadas, parámetros Opus, AEC, prioridades y afinidades declaradas. No acumular sondas de experimentos distintos.

| Experimento | Referencia | Única variable principal | Qué permite decidir |
| --- | --- | --- | --- |
| G-O, primera recomendación | B archivada | Sonda acotada de fronteras/afinidad; Gate off, trazas B intactas, sin perfilador 2F ni inventario coreID global | En qué región aparece la fijación; distinguir apertura/remuestreo de encode/decode y arranque local de conversación. |
| G-M | B archivada, independiente de G-O | Sonda MMR selectiva de transición/control/retención, sin sonda Opus ni hooks globales | Qué solicitud/propietario/retención precede a saturación con carga funcional. |
| G-M-S, sólo si G-M lo requiere | G-M | Muestreo temporal de estados de tareas objetivo, acotado al precursor | Respaldar espera frente a Ready tardío, sin afirmar reconstrucción exacta de todos los switches. |
| G-O-P, sólo si hace falta medir emisión | G-O | Momento de publicación: inmediata frente a diferida, mismos registros y capturas | Aislar coste de emitir esos pocos registros. No estima por sí solo el coste de todo el publicador 2F. |

Para atribuir piezas del perfilador completo haría falta una serie posterior de ablaciones separadas (inventario, producción de eventos, hooks o publicación), cambiando **una sola** por comparación. No se propone repetir 2F tal cual, ni activar juntas todas las sondas mínimas. Quitar a la vez hooks, PSRAM e inventario no permitiría concluir cuál causó el fallo. La prioridad ahora es obtener información útil sin volver al observador global que degradó el audio.

G-O parte del código/flags de B, no de 2F apagando algunos logs. Mantiene `CONFIG_SPUC_TX_TRACE=y`, Gate off y perfilador2F off; no requiere activar `CONFIG_FREERTOS_VTASKLIST_INCLUDE_COREID`. La memoria nueva es explícita y acotada, sin cambiar buffers de audio. Una futura entrega deberá demostrar diferencias de tokens/configuración y hashes, además de compilar S3 y regresiones aplicables.

Protocolo futuro: misma petición breve y larga, sonido local identificado, anotar tasas reales de cada stream, comparar voz previa a música, interrupción TTS y cierre. Primero voz breve; ante cortes extremos, watchdog, fallo de sesión o pérdidas sostenidas, parar y conservar evidencias sin rollback automático. No comparar promedios de cargas/duraciones distintas como si fueran un ensayo controlado. No se conoce aún la afinidad efectiva de B: debe medirse, no asignársela retrospectivamente.

Cada instalación/restauración/captura requerirá autorización independiente. UART utilizaría el monitor de descriptor único ya preparado; sin reapertura durante la ventana, con apertura/reset/etapas/cierre registrados. No se ha probado ni resuelto ningún comportamiento eléctrico de DTR/RTS en esta fase.

## Preparación y comprobaciones offline ejecutadas

Sólo se añadió este informe y material privado de análisis/prototipo. No se integró el prototipo en `main`, Kconfig, CMake o variantes, ni se generó una nueva aplicación.

- Hashes de los **1903 archivos** del manifiesto 2F offline y **39** del físico, más sus informes: verificados. Se conservaron el ELF y las aplicaciones B/2C/2F; hashes en la tabla siguiente y en el manifiesto 2G.
- Desensamblado/símbolos/flujo conservador sobre ELF y bibliotecas locales; verificación de bytes de secciones ejecutables del derivado de análisis.
- Compilación **sólo a objeto** de `sdk_probe.cc` con el compilador y flags S3 archivados, SDK6.0.3, sin link/build de firmware. Se contrastaron los 1349 valores activos del sdkconfig archivado y las opciones desactivadas con el header generado existente (resolviendo aliases) antes de copiarlo al directorio privado para el objeto. No se editó la configuración generada.
- Suite privada de cinco casos: **1 ejecutado y correcto, 4 omitidos** por ausencia actual de compilador C++ nativo/headers estándar. El caso ejecutado verifica la aritmética independiente de los circulares con el JSON físico; los pendientes cubren retorno único, límites/cuotas por contexto, migración sin pin y envejecimiento del bloque retenido usando la cola real. No se presentan como pasados. Intentos iniciales de compilación fallaron por el entorno host; esp-clang instalado no ofrece backend x86_64 utilizable. El compile-only S3 no sustituye la ejecución host pendiente.
- No se repitieron suite completa ni builds S3/C3/P4 de firmware: no hubo cambios funcionales. Los resultados históricos 2F siguen siendo históricos, no pruebas ejecutadas ahora. Antes de integrar cualquier sonda harán falta las pruebas host pendientes, suite común, builds y verificación de coste físico.
- `git diff --check`, comparación de hashes `main/` y `scripts/` antes/después y archivos protegidos del worktree Waveshare: correctos al cerrar. Los cambios previos siguen presentes; no se atribuyen a 2G.

| Aplicación preservada | SHA-256 |
| --- | --- |
| B, `tmp/phase2e-evidence/b-artifacts/build/xiaozhi.bin` | `c35d316f7a6524016355d297ce97c03d7d64e743c0469e756d3078fc4fe2bfe7` |
| 2C, `tmp/phase2d-evidence/installed-2c/build/xiaozhi.bin` | `7ac9aed35d9f2577abf128647085bc454b198289337ba516d6fd9f7bc25c4925` |
| 2F final, `tmp/phase2f-evidence/diagnostic-artifacts/build/xiaozhi.bin` | `360d632e9d6ea9beaae811c0029f6a5d953d3e984d4f5ff4df804237dafcd086` |

`tmp/phase2g-evidence/manifest.json` identifica informe, entradas, salidas, costes inferidos, comprobaciones e integridad. `README.md` del directorio distingue resultados finales de barridos/compilaciones iniciales no concluyentes. **No hay aceptación física nueva ni corrección de audio declarada.** La siguiente preparación recomendada es G-O; G-M debe seguir como investigación separada, conservando la saturación como pérdida real pendiente.
