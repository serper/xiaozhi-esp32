# Fase 2H — Auditoría offline de memoria, caché, compilación y SPI LCD

## Resultado y alcance

**La aplicación ya configura/anuncia QIO y la caché de datos ya utiliza líneas de 64 B.** No son optimizaciones pendientes. B y G-O comparten esos parámetros, CPU a 240 MHz, PSRAM Octal80 MHz y los mismos buffers de audio/LCD. La única opción activa adicional de G-O es su sonda de afinidad, todavía sin instalar.

El cuello de botella estático más claro del display es **1 MHz sobre una sola línea MOSI**: una franja RGB565 de 240×20 ocupa como mínimo76,8 ms y un fotograma240×240,921,6 ms. Además, esta versión de LVGL espera activamente el fin de DMA cuando necesita reutilizar su único buffer, bajo el mutex de UI. Existe un camino de interferencia por CPU/mutex/herencia de prioridad, pero **no una demostración física de que el LCD sea la causa de los microcortes o de la regresión2F**.

Primera comparación recomendada: firmware funcional identificado, **A normal1 MHz frente a B sin refrescos SPI, conservando renderizado y tareas**. No requiere someter Dupont/panel a otra frecuencia y permite acotar la contribución del camino de salida LCD. El primer escalón eléctrico posterior sería20 MHz, condicionado a identificación/timing del módulo y medición de señal.40 MHz es un ensayo posterior;80 MHz se reserva para una PCB previamente validada a una frecuencia menor.

Trabajo exclusivamente de lectura/análisis: informes [G-O](esp32s3-n16r8-dual-mic-phase2go.md), [2G](esp32s3-n16r8-dual-mic-phase2g.md), [B física](esp32s3-n16r8-dual-mic-phase2e-b-validacion.md) y [2F física](esp32s3-n16r8-dual-mic-phase2f-validacion.md), artefactos archivados, fuentes y documentación local ESP-IDF6.0.3. **Sin acceder al ESP32-S3/UART, compilar, ejecutar tests de firmware/host, modificar configuraciones/código funcional, instalar/restaurar, push o merge.** Los scripts privados sólo extraen información de archivos/ELF y realizan cálculos/verificaciones de hashes. G-O y Waveshare se conservan intactos; el último estado físico conocido sigue siendo2F instalada y no aceptada.

## 1. Configuración efectiva e identificación

Los sdkconfig B/G-O y sus comandos generados se contrastaron directamente. Se comprobaron sus índices de artefactos y las1868 entradas del manifiesto G-O, incluido el hash de su informe. Evidencia: `tmp/phase2h-evidence/archive-audit.json`.

| Propiedad | B y G-O compilados | Observación física archivada / límite |
| --- | --- | --- |
| Flash, capacidad | 16 MiB | esptool previo:16 MB, fabricante hexadecimal68, dispositivo4018; driver identifica `boya` |
| Tipo físico de flash | Quad; autodetección de modo activa | Evidencia previa: `Flash type set in eFuse: quad (4 data lines)`; no deducido de N16R8 |
| Modo de lectura de aplicación | `ESPTOOLPY_FLASHMODE_QIO=y`, STR/SDR | B y 2F imprimen `spi_flash: flash io: qio` |
| Cabecera de imagen | `ESPTOOLPY_FLASHMODE="dio"`; modo de cabecera DIO | ROM imprime `mode:DIO, clock div:1`. **Esto no significa que la aplicación siga leyendo en DIO** |
| Frecuencia de flash | 80 MHz, `FLASHFREQ_80M=y` | Configuración/header/driver; no se midió SCK eléctricamente |
| PSRAM, capacidad/tipo | Octal, autodetección; inicialización habilitada | Log: AP vendor0x0d, generación3,64 Mbit=8 MiB; esptool indica integrada AP_3v3 |
| Interfaz/tasa PSRAM | `SPIRAM_MODE_OCT=y`,80 MHz; Octal usa DTR/DDR en este SDK | Log `octal_psram`,8 MB y `Speed:80MHz`; no es una medición de caudal |
| Parámetros PSRAM anunciados | Controlados por driver | Log: tensión nominal3V, latencia fija10 ciclos, burst32 B; no es lectura con multímetro ni tamaño de línea de caché |
| CPU | `ESP_DEFAULT_CPU_FREQ_MHZ=240`; PM/DVFS desactivado | B/2F: `cpu freq:240000000 Hz`; no hay medición eléctrica nueva |
| I-cache | 32 KiB,8 vías, línea32 B | Configuración de arranque, no contadores de aciertos/misses medidos |
| D-cache | 32 KiB,8 vías, línea64 B; `ESP32S3_DATA_CACHE_LINE_64B=y` | Igual en B/G-O; no proponer «activar64B» como variante distinta |
| XIP desde PSRAM | `SPIRAM_XIP_FROM_PSRAM`, FETCH_INSTRUCTIONS y RODATA desactivados | Código mapeado desde flash y datos externos de heap compiten por MSPI/caché |
| Heap PSRAM | `SPIRAM_USE_MALLOC=y`; umbral interno1024 B | Preferencia de malloc, no garantía de ubicación de cada vector |
| Reserva interna | `SPIRAM_MALLOC_RESERVE_INTERNAL=102400` | Log reserva100 KiB para DMA/internal; no significa100 KiB permanentemente libres |
| Stacks externos | Permitidos; AFE los solicita explícitamente | No todos los stacks son externos: ver inventario |
| Wi-Fi/LwIP | Sin preferencia explícita de asignación a PSRAM; Wi-Fi fijado a Core 0, tcpip sin afinidad | No se conocen las direcciones de cada paquete de esta instalación |
| Caché durante escritura flash | Auto-suspend de flash desactivado; funciones flash en IRAM | Escrituras NVS pueden afectar accesibilidad/cache; ninguna está causalmente identificada con un corte |
| ISR periféricos | `SPI_MASTER_ISR_IN_IRAM=y`; `I2S_ISR_IRAM_SAFE=n` | Colocar la ISR SPI en IRAM no basta para mantener habilitada su interrupción durante una escritura flash: el bus no solicita `ESP_INTR_FLAG_IRAM` |

La diferencia DIO/QIO está explicada por el SDK: el arranque utiliza la cabecera compatible; `bootloader_flash_config_esp32s3.c`/`flash_qio_mode.c` pueden habilitar QIO y `esp_flash_spi_init.c` configura el driver de aplicación con QIO. La autodetección diferencia hardware Quad/Octal; no convierte por sí sola todas las fases en un mismo modo. Los logs de aplicación resuelven la duda en B/2F. Identifican el modo anunciado por el driver; no se obtuvo captura eléctrica SPI0 ni dump nuevo de registros de lectura/cache. **G-O no tiene log físico propio**: su modo de aplicación es configuración compilada y expectativa, no observación nueva.

### Compatibilidad de alternativas

La guía local SDK `docs/en/api-guides/flash_psram_config.rst` identifica esta combinación como **F4R8**, por los datos físicos conservados: flash Quad y PSRAM Octal. SPI0/1 comparten bus MSPI y reloj interno; ambas memorias se acceden por caché.

- QIO80 SDR es la configuración actual y arrancó. Volver a DIO sería un experimento de control/robustez, no una mejora de ancho de banda. **OPI no es una alternativa válida para la flash Quad identificada**: un ajuste de software no añade líneas o cambia el chip.
- Octal PSRAM usa DDR; seleccionar Quad/SDR no es intercambiable con el mismo hardware. El SDK admite combinaciones80/40 MHz de los grupos compatibles F4R8; un ensayo40 MHz podría estudiar margen eléctrico, pero reduce la tasa máxima y no es una optimización garantizada.
- No se propone120 MHz, cambiar tensión, ECC, fusibles o modo de memoria. Requieren especificaciones exactas/tuning y tienen más variables. N16R8 no garantiza por sí solo un fabricante/modelo de flash, un margen térmico ni un reloj alternativo admisible.

Tasas **teóricas sólo de fase de datos**: flash QIO80 SDR hasta40 MB/s; PSRAM Octal80 DDR hasta160 MB/s. No son tasas medidas, no incluyen comandos/latencias y **no deben sumarse como ancho de banda independiente simultáneo** en el bus compartido. SPI2 del LCD es otro periférico/bus: subir su reloj no cambia los80 MHz de MSPI.

## 2. Caché, localidad y contención

La configuración actual ya es32 KiB I-cache/32 KiB D-cache,8 vías, líneas32/64 B. La PSRAM ordinaria del heap y los stacks externos se acceden mediante caché. Flash y PSRAM pueden competir por recursos MSPI; fuentes, imágenes y pesos/tablas también consumen localidad. Tener varios MiB libres no implica que el working set quepa en32 KiB.

Hallazgos relevantes:

- La cola MMR, los stacks `afe_ingress`/`audio_afe`, el acumulador de entrada y estados vendor pueden tocar PSRAM. El modo `AFE_MEMORY_ALLOC_MORE_PSRAM` confirma una política; no permite enumerar todas las asignaciones internas del vendor.
- **Productor RX y consumidor de la cola MMR están declarados en Core 0.** No se debe atribuir automáticamente cada acceso a esa cola a falsa compartición entre núcleos. Hay otros lectores/controles y el trabajo AFE feed/fetch sí puede cruzar núcleos; hay que medir el propietario/CPU real de cada región.
- Opus y remuestreo tienen código/tablas enlazados desde flash; las funciones vendor no se trasladan a PSRAM por el hecho de usar PSRAM para PCM. La apertura del remuestreador sigue siendo el candidato FPU estudiado por G-O, independiente de esta auditoría.
- El pool LVGL reserva3,5 MiB en PSRAM y su caché de imágenes tiene un presupuesto de2 MiB **dentro de sus asignaciones**, no2 MiB adicionales preasignados a sumar ciegamente. La reserva no implica tráfico continuo; decodificar/renderizar/reutilizar imágenes sí puede desplazar datos calientes.
- La caché de audio wake-word mantiene64 kB externos. Su escritura circular puede competir por localidad con AFE; no se demuestra que su caudal sature la PSRAM.
- En2F, registros PSRAM y locks del observador añadieron tráfico y perturbación. La auditoría2G infiere7,72 MB de payload escrito en todo el ensayo: no demuestra saturación de un bus de160 MB/s. Importan frecuencia de acceso, writebacks, latencia y contención, no sólo bytes totales.
- No hay contadores físicos de misses/cache stalls o utilización MSPI en estas capturas. No se puede cuantificar cuánto de `afe_feed` corresponde a fallos de caché frente a DSP, mutex, ISR o desplanificación.

### Opciones aislables y consecuencias

| Experimento de caché | Cambio respecto al actual | Implicación que debe controlarse |
| --- | --- | --- |
| E1 | Línea D-cache64→32 B, manteniendo32 KiB/8 vías | Menos sobrelectura posible, más rellenos/transacciones en recorridos secuenciales; puede empeorar AFE. Reevaluar alineación y sincronización de cualquier DMA externo |
| E2 | D-cache32→64 KiB, manteniendo línea64 B/8 vías | El Kconfig devuelve32 KiB al heap cuando se usa32 en vez de64: ampliarla cuesta aproximadamente32 KiB de SRAM disponible. Riesgo relevante frente al mínimo histórico interno de~33 KiB; no es memoria «gratis» |
| E3, menor prioridad | I-cache32→16 KiB, línea32 B constante | Libera16 KiB según SDK, pero puede aumentar misses de código; no se espera una mejora universal |

No combinar E1/E2 ni mover buffers al probarlos. Tampoco habilitar XIP/rodata PSRAM simultáneamente: consume memoria adicional y cambia varias rutas de acceso.

**DMA/alineación:** los buffers I²S actuales son internos, alineados explícitamente a4 B por el driver; el buffer LCD se pide con alineación4 B y capacidad DMA. No es necesario imponer64 B a todos los buffers SRAM por el tamaño de D-cache externa. Los MMR ordinarios son CPU-only y no requieren operaciones cache-memsync por cada copia. Para un futuro DMA directo a PSRAM hay que comprobar soporte real del driver, dirección/longitud, línea de caché, exclusividad CPU/DMA y sincronización; descriptores continúan internos. `SOC_PSRAM_DMA_CAPABLE=1` no significa que la ruta LCD actual utilice PSRAM DMA ni que cualquier combinación de flags de asignación sea admisible.

## 3. Flags efectivos de compilación

Se analizaron los vectores de argumentos de ambos `compile_commands.json`, respetando **la última opción `-O…`**, no sólo el sdkconfig. Sin ejecutar el compilador.

| Unidad/componente | B / G-O efectivos | Qué cambiaría un `-O2` futuro |
| --- | --- | --- |
| `audio_service.cc`, códec dual y aplicación `main` | `-Os` | Colas, wrappers, control y llamadas; no el cuerpo de Opus precompilado |
| `afe_audio_engine.cc` e instanciaciones de ingreso MMR | `-Os` | Copias/gestión/control de nuestra interfaz; no todo el cómputo ESP-SR |
| `esp_driver_i2s`: `i2s_common.c`, `i2s_std.c` | `-Os` | Código C del driver; no el reloj ni la cadencia física |
| `esp_driver_spi`: `spi_master.c` y comunes | `-Os` | Preparación/colas de transacciones; no el tiempo mínimo de bits en el cable |
| `esp_lcd`: IO SPI y panel ST7789 | `-Os` | Comandos/wrappers; no el ancho de banda SPI |
| `esp_lvgl_port`, LVGL incluido `lv_refr.c` | `-Os` | Render/port según componente elegido; no elimina una espera activa que termina por DMA |
| `espressif__dl_fft` | **16 entradas con `-Os -O2`: gana `-O2`**, incluidas3 fuentes ASM | Ya está aO2 en sus fuentes C; cambiar el default del proyecto no mejora automáticamente estas entradas. En ensamblador fijo no se aplican las mismas transformaciones C |
| Opus: `libesp_audio_codec.a` | Precompilada, sin comando de compilación del cuerpo vendor | Flags del proyecto no reconstruyen la biblioteca |
| Remuestreo: `libesp_audio_effects.a` | Precompilada | Idem |
| ESP-SR: `libesp_audio_processor.a`, `libesp_audio_front_end.a`, WakeNet/DL/VAD enlazados | Precompiladas; algunos wrappers/dependencias sí son fuente | No atribuir flags de un wrapper o de dl_fft a todos los objetos vendor |

Distribución archivada: B: 2006 comandos con último`-Os`,16 con`-O2`,1 sin esa opción; G-O: 2008/16/1. Son entradas de build, no necesariamente funciones que se ejecutaron ni conteo de bibliotecas precompiladas. Evidencias: `compiler-flags.json`, `optimization-exceptions.json`.

Se mantienen secciones de función/datos, aserciones y flags propios de target; en las unidades calientes revisadas no aparece LTO o `-ffast-math` añadido. El tamaño/ubicación de código influye en I-cache. **`-O2` puede reducir CPU y a la vez aumentar texto y misses; no es mejora garantizada.** `-O3`/LTO globales tienen más alcance y no son el primer ensayo; `-Ofast`/fast-math no se proponen para este diagnóstico acústico.

Un cambio de optimización de todo `__idf_main` también afectaría UI, red y aplicación. Para estudiar sólo AudioService hay que controlar el archivo concreto y verificar el comando final, o aislar cuidadosamente un componente; no llamarlo experimento Opus si la biblioteca Opus no cambió. Las funciones precompiladas necesitan otro artefacto del proveedor/recompilación propia para cambiar sus flags, algo fuera de esta fase.

## 4. Inventario de buffers y memoria

Fuentes, símbolos y DWARF del ELF G-O permiten comprobar tamaños ABI sin recompilar. B comparte la geometría; la información de ubicación runtime no presente en logs se deja expresamente pendiente. **Las filas anidadas no deben sumarse dos veces.** `MALLOC_CAP_SPIRAM`/`INTERNAL` son explícitos; «malloc preferente» no equivale a dirección medida, pues el allocator puede hacer fallback.

### Captura, referencia y DMA

El códec estático ocupa**15328 B** en SRAM, dirección G-O`0x3fca7058`. Incluye FIFO, historia y arrays siguientes; no es un objeto creado dinámicamente en PSRAM.

| Buffer / función | Tamaño / alineación explícita | Ubicación / asignación / caps | DMA directo |
| --- | --- | --- | --- |
| RX I²S del driver | 4×1280 B:160 frames×2 canales×32 bit; alineación4 B | Runtime, `INTERNAL\|DMA\|8BIT`, driver | Sí, captura |
| TX I²S del driver | 4×640 B:160×2×16 bit; alineación4 B | Runtime, mismos caps | Sí, reproducción. Slot físico32 bit no duplica el tamaño de datos DMA de16 bit |
| Descriptores I²S y sus arrays | 4 nodos por canal; descriptor alineado4 B, metadata adicional | Runtime interno; no están en PSRAM | Descriptores |
| `capture_ring_` | **5192 B** totales;4 bloques,5120 B de PCM32; alineación natural | Parte estática del códec SRAM; contiene timestamp/secuencia junto al PCM | No, copia desde ISR |
| `raw_rx_` |1280 B, natural de int32 | SRAM estática, sin caps de heap | No |
| `pending_mics_` |640 B PCM16 estéreo | SRAM estática | No |
| `staged_mmr_` |960 B=160×3×2; M0,M1,R intercalados | SRAM estática | No |
| `reference_` |320 B=160 muestras mono | SRAM estática | No |
| `tx_pcm_` / `silence_` |640 B cada uno; dos slots PCM16 | SRAM estática; fuente para write/preload, **no** buffers DMA del driver | No |
| `history_` de referencia AEC |**5256 B**,5120 B PCM+timestamps/índices;16 bloques=160 ms | SRAM estática; se escribe desde el DMA realmente completado | No; ISR extrae un canal de DMA |

Los arrays internos no tienen un requisito declarado de64 B: no son targets DMA. La historia y el ring deben permanecer accesibles rápidamente en ISR; desplazarlos a PSRAM sería un cambio de riesgo mayor y sin beneficio demostrado.

### MMR, AFE, Opus y colas

| Buffer / función | Tamaño / vida | Ubicación/caps y alineación conocida | DMA |
| --- | --- | --- | --- |
| `capture_data` de AudioInputTask |480 PCM16=960 B, reutilizado | `std::vector`; malloc prefiere interno por≤1024 B; sin cap explícito, fallback posible | No |
| Cola MMR `audio_ingress::Queue` |**11880 B** en B/G-O;12 bloques; cada Block984 B con960 B PCM+metadata/generación | Runtime **SPIRAM** explícita; sin alineación64 B declarada.2F con metadata adicional usaba11904 B | No |
| `afe_ingress`: bloque local retenido |984 B, incluido en su stack | Stack4096 B **SPIRAM**; el bloque queda fuera de la cola durante Feed/control | No |
| `data` de IngressTask |480 valores=960 B reutilizados | Vector malloc preferente interno, no ubicación físicamente registrada | No |
| `input_buffer_` agregado de feed |Reserva3552 valores=7104 B; feed3072 valores=6144 B,1024 frames MMR | Vector malloc prefiere PSRAM por>1024 B; capacidad/dirección runtime no registradas | No |
| Buffers/estados ESP-SR |Feed1024×3, fetch512×1 a16 kHz; tamaños privados de estado no públicos aquí | `AFE_MEMORY_ALLOC_MORE_PSRAM`; mezcla interna/externa según vendor, no se asigna a cada objeto una dirección inventada | No DMA de nuestro I²S; trabajo vendor opaco |
| `audio_afe`: stack/TCB |4096 B stack; TCB separado | StackSPIRAM, TCBINTERNAL explícitos | No |
| `output_buffer_` AFE y PCM para encode |Reserva960 muestras=1920 B; se acumulan fetches512 y puede crecer antes de emitir/compactar | Vector malloc normalmente preferirá PSRAM; reserva no limita capacidad máxima | No |
| PCM decoder TTS |Nominal1440 muestras/2880 B para24 kHz×60 ms;1920 B a16 kHz×60 ms | Vector en Opus, malloc preferente PSRAM; callback real fija decoded_size | No |
| Temporal del remuestreo |Nominal salida960 muestras/1920 B; reserva real según `get_max_out_sample_num` | Otro vector preferente PSRAM; estado/FIR vendor tamaño/caps no observados | No |
| PCM playback |Hasta2 tareas en cola+trabajo en vuelo; vectores se mueven, no se copian al enqueue/pop | Payload conserva su asignación anterior; nodos FixedQueue son almacenamiento fijo del servicio | No |
| PCM encode |Hasta2 tareas en cola+encode en vuelo, nominal1920 B por frame | Vector movido desde AFE; conserva asignación | No |
| Payload Opus RX/TX |Variable; `encoder_outbuf_size_` lo entrega SDK y no se imprime en evidencia | Vectores malloc; paquetes pequeños prefieren interno, grandes externo; sin dirección/alineación DMA medidas | No |
| Slots de colas decode/send/testing |Decode tiene166 slots físicos compartibles con testing, pero límite normal lógico20; send40 slots; testing166 | Punteros/objetos FixedQueue embebidos, no166 bloques PCM preasignados | No |
| Cache wake-word |**64000 B** PCM; observado en boot B/2F | Runtime `SPIRAM\|8BIT`, circular; alineación de heap sin64 B explícitos | No |
| Task wake-word encoder |Stack24576 B cuando se crea; TCB interno | StackSPIRAM explícito, reutilizable según ciclo de vida; no es el trabajador `opus_codec` | No |
| Stacks AudioInput/AudioOutput/Opus |6144 /4096 /24576 B solicitados | `xTaskCreate…` estándar: heap FreeRTOS interno; permitir stack externo no convierte estas llamadas en WithCaps | No |
| Trazas B |Modelo3656 B, snapshot456 B, lock8 B, además de pequeños controles | Estáticos SRAM; no nuevos por2H | No |
| Sonda G-O |Modelo3112 B; entrega/control, +3136 B SRAM total frente a B | Estática interna explícita; ausente en B; no está físicamente validada | No |

No se cuenta el estado completo de Opus/ESP-SR como si lo conociera el linker: sus asignaciones runtime/vendor no se ven como buffers estáticos de ese tamaño. Tampoco se atribuye a G-O el heap/HWM medido en2F.

### UI, imágenes y SPI

| Buffer / reserva | Tamaño y alineación | Ubicación/asignación | DMA |
| --- | --- | --- | --- |
| Buffer LVGL de dibujo |**240×20×2=9600 B**, único; `CONFIG_LV_DRAW_BUF_ALIGN=4`, stride align1 | Runtime `heap_caps_aligned_alloc(4,…,MALLOC_CAP_DMA)`; SRAM interna en este heap/S3; `buff_spiram=0` | **Sí**, fuente directa de SPI |
| Buffer de transporte LVGL |`trans_size=0`, no segundo buffer por esta opción | No se crea un staging de transporte separado | No |
| Pools TLSF de LVGL |Base1 MiB+expansión2560 KiB=**3,5 MiB**; expansión en chunks1/1/0,5 MiB | Runtime `SPIRAM\|8BIT` mediante `lvgl_psram_pool.h`; estructuras/objetos/imágenes en pool | No |
| Caché de imágenes |Presupuesto2 MiB, uso real dependiente de imágenes | Allocaciones LVGL; **no sumar otros2 MiB como reserva independiente garantizada** | No |
| Assets/fuentes/modelos mapeados |Variable; según índice/partición | Flash mapeada; acceso a través de caché; imágenes decodificadas pueden ir al pool PSRAM | No directamente en la ruta actual de pixel DMA |
| Línea blanca de inicialización |240×2=480 B, vector temporal, no patrón RGB | malloc preferente interno; vida del constructor | Fuente copiada/directa según driver, sólo antes de audio normal |
| Descriptores/transacciones SPI2 |Bus admite115200 B;29 nodos por cadena con máximo4092 B/nodo; poolTX/RX interno, cola IO2 | Runtime `DMA\|INTERNAL`, alineación del descriptor definida por SDK | Descriptores; no115200 B de pixel buffer preasignados |
| Bounce SPI eventual |Sólo si la dirección/capacidades/alineación obligan | Driver puede asignar temporalDMA interno y copiar | **No se espera para el buffer LVGL actual**; sí podría aparecer con fuentes PSRAM/fuera de alineación |

El SDK registra PSRAM sin `MALLOC_CAP_DMA` en sus caps de heap ordinarios de esta ruta, mientras que el buffer LVGL se pide conDMA y noSPIRAM. El driver tiene un camino separado de PSRAM directo sujeto a flags/restricciones que este IO no activa. No conviene cambiar a un framebuffer PSRAM suponiendo automáticamente cero copias.

### Copias por el camino de audio

Para un bloque de10 ms con micrófonos:

```text
RX DMA → CaptureRing → raw_rx
       → conversión PCM32/PCM16 pending_mics
       → intercalado con referencia en staged_mmr
       → capture_data → Queue MMR → Block en stack de ingress
       → vector data → input_buffer → feed vendor
```

Son **7 copias de muestras más2 transformaciones/escrituras** antes de entrar en el vendor, contando explícitamente cada flecha anterior salvo la última al vendor opaco. La extracción de referencia tiene además sus propias lecturas/copias desde `history_`. `input_buffer_.erase` puede compactar el residuo después de un feed. `std::move(capture_data)` enlaza aquí con un parámetro rvalue: **no elimina la copia a Queue ni vacía necesariamente ese vector reutilizado**.

AFE fetch escribe su salida privada y ésta se copia a `output_buffer_`; al completar frame, una rama mueve el vector y otra crea un vector de960 muestras y compacta el residuo. No se inventan las copias internas ESP-SR.

En reproducción, el decoder escribe PCM y el remuestreador, si24→16, escribe otro vector. El move del resultado y los enqueue/pop PCM **no copian el payload**. El códec aplica volumen/duplica mono en `tx_pcm_` y `i2s_channel_write` copia a los buffers DMA; son seis trozos nominales de10 ms por bloque60 ms. El callback DMA extrae el PCM realmente transmitido a la historia AEC. Los paquetes de red pueden tener copias previas fuera de este recuento.

Candidatos a estudiar: stack de ingress externo (también aloja el Block), ubicación de Queue/input_buffer y el paso adicional Block→vector data que exige la interfaz actual. Una interfaz síncrona estrecha basada en vista podría evitar esa última copia **sólo tras validar ownership, generaciones y continuidad**. No eliminar la copia ISR→ring que asegura propiedad antes de reciclar DMA, ni sustituir componentes enteros o calibrar AEC para este objetivo.

## 5. Camino real de refresco ST7789

### Geometría, modo y actualización

SPI2, modo3,1 MHz solicitado; MOSI8/SCLK9/DC12/RESET13/BLK10, CS y MISO no conectados. RGB565,16 bit/píxel,240×240, sin offset/rotación y con inversión, como B/G-O. No se ejecutan patrones RGB diagnósticos. La frecuencia anunciada coincide con configuración; **SCK no se ha medido**.

`SpiLcdDisplay` usa renderizado **PARTIAL**, `full_refresh=0`, `direct_mode=0`, un solo buffer de20 filas, swap de bytes activado en CPU y sin rotación software. Actualiza las regiones invalidadas por LVGL, no obliga a enviar115200 B en cada tick. Una invalidación total se divide en al menos12 franjas completas. No hay double buffer que permita dibujar una franja mientras la otra se transmite.

`LV_DEF_REFR_PERIOD=33 ms` programa el timer de refresco (~30,3 Hz teóricos); el tick del port es5 ms, su máximo sueño500 ms y FreeRTOS tiene tick10 ms. **Ni tick5 ms ni período33 ms son FPS efectivos.** Textos, estados, notificaciones, invalidaciones/animación y decodificación de imágenes determinan trabajo; el reloj de UI en idle cambia al cambiar minuto. No hay contadores de áreas/bytes/refrescos en los logs existentes: no se conocen los bytes habituales ni el FPS físico de B/2F.

Hay un borrado blanco normal previo a LVGL de240 escrituras de una fila. Su payload ya necesita~0,922 s a1 MHz más comandos/overhead. Es anterior al servicio de audio normal; no es una espera artificial de3 s ni explica por sí solo cortes durante conversación.

### DMA, espera y locks

```text
main/otros clientes → mutex recursivo LVGL → modificar objetos/invalidate
                             ↓
taskLVGL Core 1/prio1, bajo el mismo mutex: lv_timer_handler
 → render desde objetos/assets/pool → franja interna9600 B
 → swap RGB565 en sitio
 → panel_draw_bitmap: CASET/RASET/RAMWR, comandos polling y esperas de colas
 → color por cola SPI/DMA (IO depth2)
 → ISR SPI: on_color_trans_done → lv_disp_flush_ready
 → LVGL puede reutilizar la franja
```

El envío de color es asíncrono respecto a la finalización física: devolver de `panel_draw_bitmap` no prueba que terminó DMA. Comandos y reciclado de transacciones sí pueden esperar. El callback de final de color se llama sólo al terminar el último trozo; no hay reutilización anticipada del buffer por el flujo normal.

**Hallazgo estático:** `lv_refr.c:wait_for_flushing` usa `while(disp->flushing);` si no existe `flush_wait_cb`. El port SPI revisado no registra ese callback de espera. Se confirmó también en los ELF B/G-O: la rama sin callback contiene carga de `flushing` y salto condicional hacia atrás, sin una espera del scheduler en ese bucle; los extractos se limitaron al tamaño real del símbolo para no decodificar padding como instrucciones. En modo de buffer único, LVGL llama a esta espera antes de dibujar sobre el buffer que todavía se está transfiriendo. El callback ISR sólo marca listo; no convierte ese bucle en una espera bloqueante de FreeRTOS.

Esto significa espera activa **cuando necesita reutilizar un buffer aún ocupado**, no76,8 ms de CPU obligatorios en cada llamada. La tarea es preemptible; si DMA ya terminó o la tarea estuvo desplanificada, no consumirá ese tiempo entero en el bucle. El mutex de LVGL permanece tomado mientras se ejecuta `lv_timer_handler`, incluida esa ruta.

### Tareas e interacción posible con audio

| Agente | Configuración / relación |
| --- | --- |
| `taskLVGL` | Prioridad base1, Core 1, stack7168 B interno; duerme/espera eventos entre iteraciones; render y esperas dentro del mutex recursivo |
| Main de aplicación | `Application::Run()` fija prioridad10, Core 0 configurado. Recibe `sentence_start` y agenda actualizaciones de texto que toman el mutex de UI |
| IRQ SPI2 | Inicialización desde main Core 0; sin afinidad ISR explícita, SDK asigna en el núcleo de creación: Core 0 inferido por esa ruta. No hay dump físico de asignación de IRQ |
| Tick LVGL/otros timers UI | esp_timer: prioridad22 en este SDK, Core 0, stack3584 B. Suministra tick5 ms y callbacks; no equivale a render en ISR |
| Timer de diagnóstico B/G-O | Daemon FreeRTOS: prioridad1, sin afinidad fijada, stack2048 B; separado de esp_timer y del render |
| AudioInput / ingress | Prioridades8/3 en Core 0; el display no debe asumir su mismo mutex |
| AudioOutput / Opus | Prioridades4/2, creados sin afinidad; Opus acabó enCore 0 en2F, no medido en B/G-O |
| `audio_afe` | Prioridad3; creación sin fijar, afinidad1 observada en2F. Es una medición2F, no garantía para G-O |

No se encontró un mutex común directo «LVGL→audio_queue» que demuestre un deadlock. Sí existe una **hipótesis concreta de herencia de prioridad**: si main/prio10 espera el mutex de UI tomado por LVGL/Core 1, el mutex recursivo FreeRTOS puede elevar temporalmente al dueño a10. La espera activa de LVGL podría entonces retrasar `audio_afe`/prio3 enCore 1 y repercutir en fetch, controles y backpressure. Bloquear UI también retrasa el avance del main, sin demostrar por ello un fallo de protocolo. Los timers de notificación/preview también pueden solicitar el mutex desde esp_timer de prioridad22 cuando están activos; podrían bloquear ese servicio y elevar al dueño aún más. No se da por observado ese caso en el episodio físico.

**No está demostrado físicamente en estos logs.** El perfilador2F no identificó por nombre todas las tareas creadas antes de activarse; no existe una serie inequívoca de prioridad efectiva/lock/flush que permita adjudicar ese episodio a LVGL. No se asigna a `taskLVGL` la CPU de una tarea `pre-profile` por conjetura.

SPI2 DMA y MSPI son periféricos distintos. El buffer pixel actual es SRAM: no consume directamente una lectura DMA de PSRAM por cada píxel. A1 MHz su tasa máxima de pixel data es sólo125 kB/s, que no demuestra saturación del bus de memoria. El acoplamiento más plausible a investigar es espera activa, mutex/planificación, ISR y render/cache, no equiparar reloj SPI lento con CPU bloqueada en todos los cores.

### Límites teóricos de transferencia

Una línea MOSI SDR,16 bit por píxel, sin compresión. `t=ancho×alto×2×8/f`. Valores mínimos de payload, excluyendo render, comandos, pausas, preempción y esperas:

| SPI | Una fila240×1 | Franja240×20 | Pantalla240×240 | Máximo FPS de pantalla completa, sólo cable |
| --- | ---: | ---: | ---: | ---: |
| 1 MHz |3,840 ms |76,800 ms |921,600 ms |1,085 |
| 20 MHz |0,192 ms |3,840 ms |46,080 ms |21,701 |
| 40 MHz |0,096 ms |1,920 ms |23,040 ms |43,403 |
| 80 MHz |0,048 ms |0,960 ms |11,520 ms |86,806 |

Una región32×32 son2048 B (~16,384 ms a1 MHz), sólo un ejemplo, **no el tamaño habitual demostrado**. Cada región ST7789 añade normalmente11 B de comandos/parámetros (CASET/RASET/RAMWR), más overhead del driver. Doce franjas añaden132 B; la geometría real de rectángulos puede variar. La cola profundidad2 no duplica el caudal ni convierte el único buffer en double buffering.

Que76,8 ms supere los40 ms del ring RX **no prueba pérdida RX**: captura y DMA son independientes, con tareas desacopladas. Hay que demostrar el bloqueo, desplanificación o aplazamiento ISR que impida el consumo. Del mismo modo, aumentar SPI puede reducir esperas pero permitir más renderizados reales por segundo y aumentar CPU/cache; no garantiza mejor audio.

### Dupont,20/40 MHz y PCB

20 MHz (período50 ns) es el primer escalón razonable a evaluar;40 MHz (25 ns) necesita margen mayor de señal, retorno de masa y cumplimiento del panel. MISO está ausente, por lo que no aplican directamente todos los límites de recepción full-duplex del controlador; siguen aplicando temporización MOSI/DC del módulo y calidad de interconexión.

No hay longitud/topología de Dupont, forma de flancos, ringing, niveles en el conector ni datasheet de la revisión exacta del controlador GMT130-V1.0. **No se certifican20/40 MHz por el nombre ST7789 ni80 MHz por la capacidad del host S3.** Medir SCK/MOSI/DC en el extremo del panel, setup/hold y corrupción/tearing bajo carga y rango de alimentación previsto; usar instrumentos con resolución/banda suficientes para esos flancos. Un analizador lógico acredita secuencia/bytes, no por sí solo margen analógico.

Conservar los mismos cables, pines y alimentación al comparar frecuencias. Si se acortan o cambian, validarlo como otra variable.80 MHz (12,5 ns) queda para después: primero validar la PCB nueva a frecuencia menor y después comparar40→80 sobre **esa misma PCB**, sin confundir cambio de PCB con cambio de reloj.

## 6. Hechos, inferencias e hipótesis

| Afirmación | Clasificación |
| --- | --- |
| Flash QIO, PSRAM8 MiB Octal80 y CPU240 anunciadas en arranque | Hecho de logs B/2F; no lectura eléctrica nueva ni medición G-O |
| D-cache32 KiB/línea64, compilación mayoritariaOs, franjaDMA9600 B interna | Configuración/código/artefactos comprobados |
| Una pantalla completa requiere≥921,6 ms de bits a1 MHz | Cota matemática; no cronómetro físico de flush |
| LVGL puede esperar activamente bajo mutex; main10 puede heredar prioridad al dueño | Camino estático concreto; **no cronología física demostrada** |
|2F produjo PCM tarde con paquetes pendientes, y MMR perdió por espera de control | Hechos físicos documentados previamente; reset efectivo23 µs y ControlWait86,6 ms no son lo mismo |
| Que los buffers/stacks externos causen por sí solos70 ms de feed o los cortes | Hipótesis pendiente; faltan direcciones/misses/tiempo efectivo por subregión |
| Que SPI2 esté saturando el ancho de banda PSRAM | No demostrado y no describe su actual buffer pixel interno |
| Que O2 o40 MHz eliminen el microcorte | No demostrado |

Como referencia cuantitativa **de 2F, no de G-O**, el feed del episodio conservado duró80,140 ms de pared y48,615 ms ejecutándose; el reset efectivo23 µs, frente a ControlWait86,586 ms. Decode alcanzó116,114 ms de pared y un máximo ejecutándose de8,403 ms, que no necesariamente pertenece a la misma llamada; una escritura I²S individual alcanzó10,208 ms. Hay servicio PCM tardío con paquetes pendientes, pero no prueba de underrun ni una división completa de CPU/Blocked/cache. Las medidas incluyen perturbación del observador 2F.

B, segunda captura, publicó140183 B internos libres al final y mínimo33468 B;2F publicó131275 B internos y3570380 B PSRAM libres al final, con mínimo interno33468 B. Son estados/cargas distintos y **ninguno es una medida de heap libre G-O**. Sirven para dimensionar el riesgo de quitar32 KiB al heap, no para garantizar una resta exacta en una variante futura.

B y 2F comparten LCD/memoria base y aun así su calidad fue distinta. Esto impide atribuir la regresión exclusivamente a una configuración LCD que no cambió. Puede existir una interacción de carga/observador/planificación con un límite latente del display. Las comparaciones físicas previas tampoco tuvieron idéntica duración y carga.

## 7. Matriz priorizada de experimentos posteriores

**Nada de esta matriz se construyó o instaló en2H.** Todos parten de un baseline funcional identificado, preferentemente B archivada, no de 2F degradada ni de G-O pendiente. Restituir B, preparar cualquier variante y cada instalación requieren autorización independiente. No ejecutar rollback o instalaciones sucesivas automáticamente.

Controles comunes: mismo SKU, AEC/MMR/WakeNet, GPIO, fuente de audio, volumen, red, buffers, prioridades, afinidades declaradas y guion; mismas trazas B y procedimiento UART de descriptor único. No activar el perfilador global2F. Registrar tasas de streams, carga/bytes de UI y límites reales de voz/música; repetir ventanas comparables con orden controlado, sin sumar contadores de boots distintos.

| Prioridad / ID | Única variable principal y referencia | Métricas específicas | Riesgos y aceptación / regresión |
| --- | --- | --- | --- |
|0 / **A** | Baseline B funcional, LCD normal1 MHz | RX drop/gap, MMR drop/expired/flushed/rejected/gaps/edad, StreamTrace, audio humano/grabación, SPI externo | Confirmar que recupera conversación, música, interrupción/cierre y pantalla. Si B no funciona en el hardware actual, no sacar conclusiones de las demás variantes |
|1 / **B** | ContraA: suprimir sólo transferencias SPI de **refresco**, conservar tarea LVGL, render, invalidaciones, timer y resto de firmware | Mismas métricas; bytes SPI=0 tras armar; CPU/render/lock si hay sonda mínima común | La ruta suprimida debe marcar flush listo **exactamente una vez** sin esperar una ISR inexistente ni reutilizar buffer antes de lo debido. No «desactivar pantalla» eliminando tareas/pools. Pérdida visual esperada, resto funcional. La comparación elimina conjuntamente transferencia/espera/IRQ: no separa sus costes por sí sola |
|2 / **C** | ContraA: sólo1→20 MHz, modo3 y demás ajustes intactos | SCK medido, bytes/tiempo DMA, render y lock separados, audio/counters | Validación eléctrica Dupont/panel y patrón/imagen correctos, sin nuevos errores. Menor tiempo de cable sin empeorar RX/PCM/sonido. Igualar guion de invalidaciones o normalizar por bytes: el FPS efectivo puede aumentar |
|3 / **D** | ContraA: sólo1→40 MHz; seguridad eléctrica previamente evaluada a20 | IdemC, más margen de setup/hold y estabilidad prolongada | No darlo por admisible por funcionar20. Sin corrupción, fallos DMA o regresión de audio. No cambiar cableado/caché a la vez |
|4 / **G1** | ContraA: sólo stack `afe_ingress`4096 B dePSRAM→INTERNAL, mismo tamaño/TCB/prio/core | Tiempo de feed/control, CPU/pared, edad/drop, SRAM mínima/HWM, buffers retenidos | Cuesta4 KiB internos; conserva geometría/orden/timestamps. Sin OOM ni regresión de captura/cancelación. No mover la cola simultáneamente |
|5 / **G2** | ContraA: sólo Queue11880 B aINTERNAL, misma capacidad12 | IdemG1, más ocupación/latencia y coste de copias | Coste SRAM~11,9 kB. No ocultar pérdidas aumentando capacidad/edad. Validar saturación, expiración y recuperación |
|6 / **E1** | ContraA: sólo D-cache line64→32 B | Misses/stalls si hay observador seguro; CPU, latencias, SRAM y audio | Alineación/sync de rutas externas revisadas, stress AFE/UI/Wi-Fi. Debe mejorar una medida reproducible sin cambiar audio ni generar corrupción; ningún beneficio presumido |
|7 / **F1** | ContraA: sólo componente `esp_driver_spi` aO2 | CPU de preparación frente a cable, texto/IRAM, colas y audio | Verificar el último flag por unidad y libs idénticas. No esperar que O2 reduzca921 ms de bits |
|8 / **F2/F3** | Ensayos separados contraA: LVGL **o** archivoAudioService aO2 | Render/encode/decode/espera de despacho, tamaño de código/cache | Nunca ambos a la vez. AudioService no cambia Opus.a. Suite host y builds S3/C3/P4; mismos parámetros acústicos y sin fast-math |
|9 / **G3** | ContraA: sólo acumulador `input_buffer_` en SRAM interna, misma reserva y contrato | CPU de inserción/feed, memoria, continuidad/generaciones | No añadir copia ni cambiar tamaño de feed, retención o contenedor global de otras placas. Demostrar margen SRAM y ownership |
|10 / **E2** | ContraA: sólo D-cache32→64 KiB | Cache/memoria mínima/latencias y arranque | Pérdida de~32 KiB de heap requiere presupuesto previo; no combinar con los G. Riesgo mayor de memoria que E1 |

Fases adicionales de baja prioridad: I-cache16 KiB como control de memoria; otras optimizaciones de driverI²S/esp_lvgl_port por separado si las medidas las justifican. No se propone mover64 kB de wake cache aSRAM como primera intervención por el coste frente al mínimo histórico.80 MHz queda fuera de la matriz actual de Dupont.

### Cómo separar las magnitudes

- **Cable:** contador de bytes/regiones y tiempo SCK activo externo o inicio/finalDMA. No llamar CPU a `bytes×8/f`.
- **CPU:** deltas de tiempo de tarea con runtime stats ya habilitadas, idealmente consultas dirigidas y poco frecuentes sin HWM scan. No repetir hooks globales o inventarios frecuentes2F. Si se añade observación, debe ser mínima, calibrada e idéntica en ambos miembros de cada comparación.
- **Bloqueo/espera:** timestamps de solicitud/adquisición/liberación de mutex, enqueue y callbackDMA, y disponibilidad Ready/Blocked cuando pueda obtenerse sin perturbación importante. Una llamada de pared mezcla espera y desplanificación; el bucle de flush puede ser Running y preemptible, no Blocked.
- **Caché:** contadores hardware sólo si se valida su soporte/coste; si no existen, etiquetar la explicación como hipótesis y usar ablaciones de ubicación/caché. No convertir una diferencia CPU en un número de misses inventado.
- **Acústica:** grabación/observación humana con marcas de frase e interrupción, correlacionada con generaciones y datos PCM/I²S. DMA cero busy no prueba underrun; puede ser silencio legítimo. Un intervalo largo entre frases tampoco prueba un corte.

B ya tiene runtime stats compiladas, pero **no publica un perfil exhaustivo de CPU/locks/cache**. Sin la sonda adicional preparada/calibrada o instrumentos externos no se prometen métricas que esa imagen no tiene. Antes de interpretar A/B como causal, controlar eventos de UI: liberar el cuello SPI puede permitir más render real aunque el período configurado siga siendo33 ms.

Criterios comunes: sin watchdog/excepciones/reinicios, sin pérdidas RX sostenidas; MMR drop/expired/gaps en cero durante ventanas normales, con cualquier episodio de transición documentado y sin reclasificarlo como flush. Conservar flushed/rejected/warm-up separados, cuantificar edad máxima y margen SRAM, y comparar medianas/percentiles/máximos con duración y carga equivalentes. Cortes no eliminados hasta validación auditiva; sin fragmentos antiguos tras interrupción y cierre correcto sin END.

Las regresiones futuras deben incluir los contratos host de captura/generaciones/ownership/DMA, compilar los targets afectados y repetir captura, conversación, wake, música, interrupción y reconexión aplicables. No hacer esos ensayos ni producir variantes en esta fase.

## 8. Primera decisión y límites pendientes

**Menor riesgo eléctrico: comparaciónA/B a1 MHz con/sin refrescos**, después de disponer de un baseline funcional con autorización. No empieza con40/80 MHz ni con caché64 KiB/O2 global. Si B reduce problemas, la siguiente comparación C20 MHz mantendría funcionalidad visual y permitiría medir cuánto corresponde al tiempo de transferencia. Una espera LVGL bloqueante en vez del spin sería otra variable futura independiente, con diseño de callback/timeout/ownership; no se ha implementado ni sustituido el componente.

Falta medir: SCK y timing en el conector; especificación de la revisión exacta del panel/flash; direcciones/capacidades reales de buffers heap/vendor, tamaño de estados Opus/AFE y máximo de remuestreo; bytes/regiones/FPS reales; tiempoCPU frente a spin/mutex; caché/MSPI; prioridades efectivas durante cada flush; audio analógico y referencia AEC bajo interrupción. El historial físico no resuelve temperatura, alimentación o integridad de señal a frecuencias nuevas.

Evidencias nuevas: `tmp/phase2h-evidence/`, con configuración/flags, excepcionesO2, tamaños DWARF/símbolos, cálculos de cable e integridad. Referencias primarias locales: `main/display/lcd_display.cc`, `main/display/lvgl_psram_pool.h`, `main/audio/engines/afe_audio_engine.cc`, códec/`audio_stream.h` de esta placa; `esp_lvgl_port` v9 port y `lv_refr.c`; SDK6.0.3 `Kconfig.cache`, `flash_psram_config.rst`, `external-ram.rst`, `heap_caps.c`, `heap_idf.c`, driversI²S/SPI/esp_lcd y arranqueQIO. Los hashes y commit SDK fijan la interpretación a esas versiones.

La integridad final contrasta fuentes, configuraciones/artefactos G-O/B y archivos protegidos de Waveshare; `git diff --check` correcto. **No hay mediciones físicas nuevas, builds, tests de firmware/host ni cambios de rendimiento ejecutados en2H.**
