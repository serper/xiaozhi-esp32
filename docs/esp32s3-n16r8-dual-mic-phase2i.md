# Fase 2I — aislamiento offline del refresco ST7789

## Resultado y alcance

Preparada la variante `spuc-s3-n16r8-dualmic-st7789-2i-lcd-off`, basada en la configuración funcional B, con SKU anunciado **`spuc-s3-n16r8-dualmic-st7789`**. Suprime el envío de píxeles de LVGL después de armar la supresión; conserva el renderizado y la inicialización real del panel. Compilaciones S3/C3/P4 correctas. Suite host: **223 pruebas, cinco omisiones**; las ocho pruebas específicas nuevas pasan sin omisiones.

No se ha accedido al dispositivo ni abierto UART. No se ha instalado, restaurado ni validado acústicamente este firmware. La última instalación conocida sigue siendo 2F, no aceptada funcionalmente. G-O y sus artefactos permanecen intactos. No se demuestra aquí ninguna causa del microcorte.

Referencias leídas: [auditoría 2H](esp32s3-n16r8-dual-mic-phase2h.md), [validación B](esp32s3-n16r8-dual-mic-phase2e-b-validacion.md), [validación 2F](esp32s3-n16r8-dual-mic-phase2f-validacion.md) y [preparación G-O](esp32s3-n16r8-dual-mic-phase2go.md).

## Identidad del artefacto

| Dato | Valor |
| --- | --- |
| Aplicación | `tmp/phase2i-evidence/diagnostic-artifacts/build/xiaozhi.bin` |
| SHA-256 | `cbfc98c7a294a86e8757fed193fe598f7497eb312125222cf86dd85fea5af5d7` |
| Tamaño | 2.607.504 bytes; 864 bytes más que B |
| ESP-IDF | 6.0.3, commit `90f3513994c7109a23f6a60599e340ba9a5e2673` |
| Target | ESP32-S3, flash 16 MB; cabecera DIO/80 MHz |
| Mapa compilado | `ota_0`, offset `0x20000`, tamaño `0x3f0000`; aplicación cabe |
| Manifiesto privado | `tmp/phase2i-evidence/manifest.json` |

El mapa es el compilado, **no una nueva lectura física**. La tabla binaria, assets y `dependencies.lock` coinciden byte a byte con los archivados de B. No usar los comandos de flasheo completo que IDF imprime al terminar una compilación: una instalación futura deberá autorizarse por separado y limitarse a la aplicación validada.

## Implementación y propiedad del buffer

La modificación pertenece exclusivamente a esta placa. `lcd_refresh_suppression.h` define `spuc::RefreshSuppressedLcdDisplay`, derivada de `SpiLcdDisplay`, sin nuevos campos. Sólo se instancia con `CONFIG_SPUC_LCD_SUPPRESS_REFRESH=y`; desactivada, se conserva la construcción original de `SpiLcdDisplay`.

El constructor base ejecuta la inicialización habitual. Después, la subclase:

1. Comprueba que existe el display LVGL.
2. Adquiere el mutex habitual mediante `DisplayLockGuard` y comprueba su adquisición.
3. Drena las transferencias anteriores con `esp_lcd_panel_io_tx_param(panel_io_, -1, nullptr, 0)`.
4. Sustituye una sola vez el callback de flush bajo el mismo mutex.
5. Libera el mutex y publica una sola marca `SpucLCD: LVGL SPI refresh suppressed; startup transfers drained; render retained`.

Se verificó el contrato en el SDK utilizado: `esp_lcd_panel_io_spi.c` recupera las transacciones pendientes antes de enviar parámetros; comando -1 y longitud cero no transmiten comando ni datos. En `spi_master.c`, el callback de finalización se ejecuta antes de publicar el resultado recuperado por el drenaje. Por ello las finalizaciones reales anteriores han concluido antes de instalar el callback nuevo. Ante fallo de lock o drenaje se aplica `ESP_ERROR_CHECK`; no se continúa con una supresión parcialmente armada.

Cada callback nuevo conserva la conversión RGB565 in situ del camino activo de B (`lv_draw_sw_rgb565_swap`) y llama **exactamente una vez** a `lv_display_flush_ready`. No envía píxeles, no espera DMA, no asigna memoria ni escribe logs. El buffer vuelve a estar disponible después de acabar esa conversión. No hay cambio dinámico de modo ni nueva tarea. El callback DMA original queda registrado, pero no quedan transferencias anteriores pendientes ni se encolan nuevas transferencias de refresco que puedan provocar una segunda finalización.

Siguen activos RESET, SLPOUT, DISPON, orientación, inversión, comandos de configuración y el borrado inicial del constructor base. También puede completarse un primer refresco LVGL real antes de adquirir el mutex y armar la supresión: no se promete cero tráfico desde el encendido. **La ausencia de transferencias de píxeles se aplica después de la marca de armado.** El código actual no contiene una ruta posterior de dibujo directo que eluda este callback en esta configuración.

La imagen física quedará blanca o congelada en el último contenido anterior al armado; es el resultado esperado del experimento. La UI lógica sigue cambiando. No se desactiva la retroiluminación ni se sustituye la pantalla por una implementación vacía.

## Aislamiento respecto a B

| Dimensión | Configuración efectiva 2I |
| --- | --- |
| SKU | Normal, idéntico al de B |
| Captura | Asíncrona; 16 kHz, M0/M1/R, referencia y AEC/SE/VAD/WakeNet conservados |
| Trazas B TX/RX | Activadas |
| FetchGate / perfilador 2F / sonda G-O | Desactivados |
| Patrones LCD / diagnóstico de filas / diagnóstico de latencias | Desactivados |
| ST7789 | SPI2, modo 3, 1 MHz, 240×240 RGB565, CS deshabilitado, offsets 0,0 |
| GPIO | MOSI 8, CLK 9, DC 12, RESET 13, BLK 10 |
| LVGL | Misma tarea, timers, invalidaciones, mutex, geometría y buffer único parcial de 240×20×2 = 9.600 bytes |
| Prioridades, afinidades, colas, tamaños, tasas, acústica, caché y flags de optimización | Sin cambios respecto a B |

`config-vs-b.json` compara **todos los símbolos efectivos con valor** de ambos sdkconfig: la única diferencia es `CONFIG_SPUC_LCD_SUPPRESS_REFRESH=y`, ausente en B. Las opciones explícitamente desactivadas no añaden diferencias efectivas. El ELF incluye la subclase y las trazas B; no incluye símbolos del perfilador 2F ni de la sonda G-O y exporta una sola factoría de placa.

Se compararon los tokens preprocesados con la configuración B y las opciones nuevas desactivadas en doce archivos de AudioService, AFE, cola MMR, aplicación, códec, trazas y placa. Coinciden; en `mmr_ingress.h` se excluye explícitamente un getter `Generation()` añadido anteriormente y sin uso en esa configuración. Esto comprueba los caminos seleccionados, no una identidad textual completa del repositorio ni una reproducción binaria de B. El snapshot B es parcial y no contiene los archivos comunes del display: éstos se contrastan con el estado inicial de esta fase, sin cambios.

No se modificaron audio, protocolos, código común de display, vendor ni la sonda G-O. Los cinco archivos existentes cambiados durante 2I son `main/Kconfig.projbuild`, el `README.md`, `config.json` y `spuc_s3_board.cc` de esta placa, y la lista de variantes esperadas de `scripts/tests/test_spuc_dualmic.py`. Se añaden la cabecera de supresión y los tests/fixtures indicados abajo. Los cambios anteriores del worktree se conservan.

## Pruebas y compilaciones ejecutadas

`scripts/tests/test_spuc_lcd_refresh.py` compila el **renderizador LVGL real del repositorio** con UBSan y la cabecera de producción. La clase base, SPI y DMA se simulan en host; no se simula aquí la temporización eléctrica ni el SDK completo. El fixture usa un único buffer y verifica su estabilidad mientras una transferencia real simulada conserva su propiedad.

| Caso | Resultado |
| --- | --- |
| Supresión: render real, cero envíos de píxeles, conversión y finalización por flush | Pasa |
| Refresco normal: envío y finalización DMA, propiedad hasta terminar | Pasa |
| Transferencia real pendiente: no armar ni reutilizar antes de drenarla | Pasa |
| Cien cambios/invalidationes UI, sin deadlock, mismo buffer | Pasa |
| Fallo de drenaje: no sustituir callback | Pasa |
| Fallo de mutex UI: no sustituir callback | Pasa |
| Perfil experimental limitado a la dimensión prevista | Pasa |
| Camino normal conservado y orden lock/drenaje/instalación | Pasa |

El wrapper de `lv_display_flush_ready` exige que LVGL esté realmente esperando un flush antes de cada finalización; detecta dobles finalizaciones. Otro wrapper impide instalar la supresión mientras quede DMA pendiente. Fuentes: `scripts/tests/fixtures/spuc_lcd_refresh_driver.cc` y `scripts/tests/fixtures/lcd_refresh_stubs/display/lcd_display.h`.

Suite completa: `python3 -m unittest discover -s scripts/tests -v`, **223 pruebas en 94,813 s, OK, skipped=5**. Omisiones: dos clases requieren cabeceras cJSON/mbedTLS, dos casos requieren numpy/Pillow/packaging y un caso requiere bibliotecas OpenSSL de desarrollo. Se utilizaron las herramientas host privadas ya disponibles, CMake/Ninja del entorno IDF y `ASAN_OPTIONS=detect_leaks=0` para las pruebas existentes que usan ASan; no se ha verificado LSan. La ejecución inicial dirigida omitió seis casos por faltar CMake/Ninja en PATH; se conserva ese log y la ejecución posterior válida: ocho de ocho, sin omisiones.

Compilación S3 mediante el helper controlado `tmp/phase2i-evidence/build_s3.py`, que usa las funciones canónicas de `scripts/build.py` y mantiene el SKU normal. No invocar directamente la variante con sufijo si se pretende reproducir el SKU de este artefacto. Entradas conservadas en `baseline-options-b.json`, `controlled-options.json` y snapshot de fuentes.

Regresiones incrementales completadas con `idf.py build` en copias privadas: C3 `XMINI_C3` y P4 `ESP32_P4_FUNCTION_EV_BOARD`. La opción de supresión no está activa en ninguna. Los caminos comunes no cambiaron; no fue necesario forzar una recompilación completa de objetos ya vigentes. Se conservan logs, hashes y configuración de las regresiones. No se compiló un nuevo binario S3 normal con la opción apagada: su compatibilidad se comprueba mediante los tests, el contraste de código y las regresiones anteriores.

## Coste y límites de interpretación

DWARF del ELF S3: `SpiLcdDisplay` y `RefreshSuppressedLcdDisplay` ocupan **192 bytes cada una**. No se añaden buffers, tareas, colas, contadores ni memoria dinámica por flush. Frente al ELF B sólo cambian secciones cargables flash: `.flash.text` +328 bytes y `.flash.rodata` +544 bytes; las secciones de RAM estática mantienen sus tamaños. La diferencia de tamaño del binario completo es +864 bytes por su empaquetado. Heap libre, CPU, stack HWM y calidad acústica no se han medido en hardware.

Se conserva la conversión RGB565, pero no se promete el mismo número de instrucciones que en el callback completo del puerto. Se eliminan envío, espera DMA e interrupciones asociadas; al desaparecer la espera de SPI, LVGL podría ejecutar más refrescos y cambiar su carga de CPU. Esta comparación aísla el camino de transporte del refresco, no separa por sí sola tiempo de bus, desplanificación, CPU y caché.

## Protocolo físico posterior — requiere autorización independiente

1. Identificar el equipo, comprobar hashes, mapa real, aplicación instalada y recuperación. No asumir que B está instalada: el último firmware conocido es 2F. Autorizar por separado cada instalación necesaria para obtener B normal y después B-LCD-OFF; no realizar rollback automático.
2. Escribir exclusivamente la aplicación autorizada, preservar y contrastar NVS/OTA, verificar la escritura independientemente. Mantener bootloader, particiones y assets. No usar imagen combinada.
3. Capturar cada ensayo con `scripts/spuc_uart_capture.py`, un descriptor y un propietario durante toda la ventana; reset deliberado sólo si se autoriza, sin reaperturas automáticas. Registrar arranques y marcas de etapas con reloj monotónico.
4. En B, confirmar interfaz normal. En 2I, confirmar la marca de armado y aceptar pantalla congelada como condición experimental; las interacciones serán por voz. Si se autoriza analizador lógico, comprobar ausencia de píxeles tras esa marca, separando comandos de arranque. Un log por sí solo no mide el bus.
5. Mantener red, servidor, volumen, alimentación, tareas/UI lógica y duración comparables. Espera inicial ≥60 s; Alexa/hora/Adiós breve; explicación larga sólo si la voz breve es estable; anuncio de música y música 20–30 s; interrupción mientras aún suena TTS y nueva petición; Adiós; espera final ≥60 s. Marcar cada chasquido con frase y momento aproximado. No acumular otros ajustes.
6. Comparar métricas disponibles de B: recepción/decode/PCM/output/write, intervalos, colas, primeras muestras, DMA cero ocupado/idle, RX y MMR por generación. Separar drop/expired/flushed/rejected/gaps; no reclasificar pérdidas como intencionadas. Correlacionar silencio legítimo con reproducción activa: DMA cero no demuestra un underrun. B no ofrece el inventario completo de CPU, prioridades efectivas ni spans internos de reset/feed/control de 2F.
7. Comprobar interrupción, ausencia de fragmentos antiguos y cierre sin pronunciar END. Comparar ventanas equivalentes y conservar resultados negativos. Si cambia la cantidad de refrescos por eliminar su espera, anotarlo como confusor; no atribuir una mejora exclusivamente a ancho de banda SPI.

Criterios de aceptación técnica: arranque estable, geometría MMR y comportamiento de voz/interrupción preservados, cero transferencias de píxeles posteriores al armado y sin deadlocks ni dobles finalizaciones. La prueba acústica será comparativa, no una declaración anticipada de corrección. Detener las pruebas funcionales ante cortes extremos, watchdog, excepción, fallo de sesión, problemas de memoria o pérdidas sostenidas; guardar evidencia y esperar decisión, sin restauración automática.

## Integridad y recuperación

Los artefactos previos siguen disponibles e identificados:

| Firmware | SHA-256 de aplicación |
| --- | --- |
| B, `tmp/phase2e-evidence/b-artifacts/build/xiaozhi.bin` | `c35d316f7a6524016355d297ce97c03d7d64e743c0469e756d3078fc4fe2bfe7` |
| 2C, `tmp/phase2d-evidence/installed-2c/build/xiaozhi.bin` | `7ac9aed35d9f2577abf128647085bc454b198289337ba516d6fd9f7bc25c4925` |
| G-O, `tmp/phase2go-evidence/diagnostic-artifacts/build/xiaozhi.bin` | `49b473602c725c03b76893ac8def90fb474ed5b5b80cb8763346527cdd7505a1` |
| 2F, `tmp/phase2f-evidence/diagnostic-artifacts/build/xiaozhi.bin` | `360d632e9d6ea9beaae811c0029f6a5d953d3e984d4f5ff4df804237dafcd086` |

Se verifica el índice de 1.868 archivos del manifiesto G-O y el hash de su informe. Los cuatro archivos protegidos del Waveshare coinciden con sus hashes anteriores. Evidencias 2I locales bajo `tmp/phase2i-evidence/`, ignoradas por Git, con snapshot, logs, comparación de configuración/tokens, mapa/ELF/binario e índice SHA-256. La receta y entradas permiten reconstruir el experimento; no se ha demostrado identidad binaria entre reconstrucciones limpias con fechas distintas. No se hizo push ni merge.
