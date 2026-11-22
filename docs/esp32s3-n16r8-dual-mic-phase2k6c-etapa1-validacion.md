# Fase 2K.6c etapa 1 — Validación física (sin hooks del kernel)

Placa SPuC ESP32-S3 N16R8 dual-mic. Firmware `spuc-s3-n16r8-dualmic-st7789-2k6c-diag`
(`3c9cac3c…`), instalado sobre 2K.5 con una sola escritura verificada. Evidencias en
`tmp/phase2k6c-physical/` (`session-record.json`, SHA-256 `d9950ef0…`). La placa queda con la
etapa 1.

## 1. Instalación

- **Preflight correcto:**
  - artefacto: tamaño, SHA-256 completo, las 22 entradas del índice y sdkconfig con
    `KERNEL_HOOKS` desactivado;
  - el ELF no contiene ningún símbolo `spuc_k6_*`;
  - placa: identidad USB, chip, MAC, flash y PSRAM correctos;
  - 2K.5 confirmada como instalada (`verify-flash` y relectura);
  - particiones y `otadata`/`ota_0` correctos;
  - las 21 evidencias del assert de 2K.6b, íntegras.
- **Después:** `verify-flash` correcto y la relectura da `3c9cac3c…`. Bootloader, tabla,
  NVS/otadata/phy_init y assets idénticos byte a byte a la lectura inmediatamente anterior.
- **Arranque:**
  - reset `POWERON` al abrir el puerto, como siempre;
  - ELF `6c6defd7…`;
  - `2K.6c ring=1024 … trigger=150 ms origin=close max_dumps=3 … kernel_hooks=0`.

## 2. Hechos observados

- **Captura:** 6 976 s (1 h 56 min) con un solo arranque y cierre ordenado. **No apareció el
  assert `prvSelectHighestPriorityTaskSMP`**, ni ningún otro assert, panic, WDT o reinicio.
- **Idle:**

  | Medida | Valor |
  |---|---|
  | SRAM interna libre | 124,2 KB |
  | SRAM mínima | 33 468 B (igual que 2K.5) |
  | PSRAM libre | 3,63 MB |
  | Pila libre mínima | `audio_afe` 1804 B, `afe_ingress` 1960 B, `taskLVGL` 2452 B, `main` 5816 B |
  | Audio | MMR `drop=0`; fetch sin timeouts ni errores |
  | Eventos almacenados | 22–194/s |
  | CPU del diagnóstico | 1 % |

  En toda la sesión los eventos almacenados no pasaron de 264/s, y no hubo logs continuos.
- **Conversación:**
  - 6 sesiones por "Alexa", las 6 terminadas con goodbye real del servidor;
  - 39 cierres Speaking → Listening (ninguno directo a Idle);
  - peticiones de reset por origen (other/close/open/speak/afe): 1/51/18/39/6.
- **Resets tardíos (≥ 150 ms):** solo las 6 aperturas por palabra de activación (344–356 ms,
  origen `afe`). El filtro las rechazó: `late` = 0/0/0/0/6, `trig=0`, **ningún volcado**,
  presupuesto 0/3. Las tres ventanas D2K2 que muestran `rlat` de 344–356 ms junto a un cierre
  corresponden a esa apertura previa: la marca de tiempo es anterior al cierre.
- **Cierres:**
  - el mayor reset atribuible a un cierre es de **138 ms**; 4 cierres ≥ 100 ms y ninguno ≥ 150 ms;
  - el resumen por cierre está en `closes.json`.
- **Cierre casi lento, 837,9 s** (Speaking → Listening tras "¿Quieres que programe…?"):
  - `rlat=138 ms`;
  - el bucle de `audio_afe` estuvo 185 ms sin avanzar;
  - la ingesta esperó 128 ms con la cola llena (12/12);
  - **1 descarte MMR** a 838,047 s, el único de 693 719 bloques en toda la sesión;
  - refresco LVGL de 313 ms que empieza a 838,057 s;
  - `lvto=7` y `vrec=150 ms`.
- **Observaciones del usuario:**
  - **Un pequeño corte:** coincide con pérdidas de paquetes del audio de bajada del servidor
    (493,4 s, 2 paquetes; 629,4 s, 3 paquetes), sin descartes en el dispositivo. Es una
    correlación, no está confirmado cuál de los dos oyó.
  - **Un cierre que acabó en "END":** a 708,6 s el servidor añadió `END` al texto de la
    respuesta sin enviar el goodbye. El dispositivo siguió en la sesión correctamente y el
    goodbye real llegó a 718,3 s.

## 3. Interpretación

- **El assert:** no se reprodujo en 6 976 s con el código del planificador idéntico al de 2K.5,
  pero con la misma distribución de memoria y las mismas sondas de tarea que 2K.6b. Esto es
  coherente con que la causa estuviera en los hooks del kernel o en la interacción con ellos.
  **No lo demuestra:** fue un único evento en 2K.6b, el tiempo de conversación activa aquí fue de
  unos 25–30 min y el assert puede ser raro.
- **El cierre lento:** **no reproducido** por encima del umbral. El episodio de 837,9 s muestra
  el mismo patrón que el de 2K.5 a 2023,5 s, aunque más pequeño:
  - un refresco LVGL largo;
  - `audio_afe` sin avanzar;
  - la ingesta esperando con la cola llena;
  - un descarte MMR.
- **Sin captura no hay marcadores de tramo**, así que no se sabe en qué parte del bucle estaba
  `audio_afe` durante esos 185 ms.

## 4. Limitaciones

- No hubo ningún volcado: los marcadores `active-wait`, `credit-wait`, `fetch` y `loop` no se
  han visto en una captura real. Su presencia solo se deduce del contador `stored`.
- En la etapa 1, el estado de planificación es Unknown por diseño.
- El umbral de 150 ms dejó fuera el único episodio con descarte (138 ms).
- La incidencia de 2023,5 s de 2K.5 sigue abierta.
