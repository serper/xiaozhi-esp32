# esp32s3-voice-v1.0.0 — XiaoZhi ESP32-S3 Voice v1.0

Primera versión estable del audio de la placa SPuC ESP32-S3 N16R8 DualMic: 2 × INMP441,
MAX98357A y ST7789. Firmware XiaoZhi 2.6.0, variante 2K.6f-opus-core1. Se publica **exactamente la
imagen instalada y validada físicamente**.

## Qué incluye

- Captura con dos INMP441 y AEC en el dispositivo:
  - referencia tomada de las muestras realmente transmitidas;
  - AFE con AEC, SE (BSS), VAD y WakeNet «Alexa».
- Cola de captura asíncrona y fetch del AFE guiado por créditos.
- Reproducción de voz y música por MAX98357A.
- UI LVGL no bloqueante para la tarea principal y el audio.
- `opus_codec` con afinidad explícita al núcleo 1, que elimina la reproducción entrecortada cuando
  la FPU la fijaba al núcleo 0.
- Portal Wi-Fi con pulsación larga de BOOT.
- Diagnóstico ligero D2K2 y `opusp` activo; sin hooks del kernel.

## Imágenes (SHA-256)

| Archivo | Dirección | SHA-256 |
|---|---|---|
| `xiaozhi.bin` (2 633 536 B) | `0x20000` | `48e274723de9932e9dd6a8161fc1e1e5e5139fcdbfd6ad58c1bc758fbd14eaa9` |
| `bootloader.bin` | `0x0` | `de7f693f8673ee1b4d36d05ae946462a9c7d5f9fc8323a41af01e985d31ab54d` |
| `partition-table.bin` | `0x8000` | `4811619cacae08ef2e0e71b7220c6033a346ca5da7ca179082408c963ef530b5` |
| `ota_data_initial.bin` | `0xd000` | `7d2c7ac4888bfd75cd5f56e8d61f69595121183afc81556c876732fd3782c62f` |
| `generated_assets.bin` | `0x800000` | `9b702a0e87b6bb587b8cad2d990847e6c3a65d6f2a285c2f2eb23a1b4a558dee` |
| `xiaozhi.elf` (depuración) | — | `43f63097f9d3c89764f360160fd62937c4121ac9fdf8c4c5ad70073af21929de` |

ESP-IDF `release/v6.0` @ `90f35139`. Reproducción, verificación y recuperación:
`docs/esp32s3-voice-v1.0.md`.

## Limitaciones conocidas

- La imagen conserva el diagnóstico de validación; está pendiente una variante de producción.
- La recepción UDP mantiene el buzón lwIP de 6 y el lector de prioridad 1. En redes con agrupación
  o pérdida de paquetes puede haber cortes; no es un problema del decodificador.
- `AUDIO_REFERENCE_DELAY_US` sin calibrar.
