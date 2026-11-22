# 2I — plan de captura de red UDP sin tocar firmware

Parte de [el análisis del receptor UDP](esp32s3-n16r8-dual-mic-phase2i-udp-rx-analisis.md). Es un plan: no se ejecutó ninguna captura, ni se accedió al ESP32, al router o a la UART, ni se instaló nada. Sólo se leyó configuración del host (WSL, Windows, ARP, `usbipd list`) y se usaron los logs 2I ya existentes.

## 1. Lo que muestra el host

| Elemento | Observado | Consecuencia |
| --- | --- | --- |
| WSL2 | `<IP_WSL>/20`, puerta `<GW_WSL>` (vSwitch Hyper-V), modo NAT (no hay `.wslconfig`), kernel 6.18.33.2 | WSL **no está en la LAN <LAN>/24**: no ve el tráfico del ESP |
| Herramientas WSL | sin `tcpdump`, `tshark`, `dumpcap`, `iw`; sí `python3`, `ssh`, `nc`; sin `scapy` | el análisis offline debe ser Python puro (`struct`) |
| Windows (`<PC_HOSTNAME>`, Windows 11) | Wi-Fi `<IP_PC>/24`, puerta/DHCP/DNS `<IP_ROUTER>`; Ethernet Realtek GbE **sin cable** | el PC está en la misma LAN que el ESP (`<IP_ESP32>` en la sesión 2I) |
| Wi-Fi del PC | SSID `<SSID_HOME>`, 5 GHz canal 48, 802.11be, BSSID `<BSSID_ROUTER_5G>`, RSSI −40 | **no es el AP del ESP** (2,4 GHz, BSSID `<BSSID_NODE2_A>`, canal 1, SSID `<SSID_HOME_ALT>` según el log 2I) |
| Herramientas Windows | `pktmon.exe` (integrado, requiere administrador; la sesión actual no lo es), `python.exe`; sin Wireshark ni Npcap | el PC no puede esnifar tráfico ajeno aunque instalara Npcap (unicast de otros clientes, sin modo monitor) |
| ARP del PC | `.1` = `<MAC_ROUTER_LAN>`; `.10` = `<MAC_NODE2>`; `.42`, `.152`, `.157` otros. El ESP **no** aparece (no hubo tráfico PC↔ESP) | `.10` comparte el prefijo `18:65:73` con los BSSID de `<SSID_HOME_ALT>` (`<BSSID_NODE2_B>`, `…3a:0d`): **hipótesis** de que es un AP/extensor |
| Hora | WSL sincronizado por NTP; Windows con `time.windows.com`, última sync 15:17 y dispersión de raíz 8,3 s | los relojes del PC no son referencia fiable por sí solos |
| USB | `1a86:55d3` (CH343, ESP 2I) figura *Attached* en `usbipd` hacia WSL (`/dev/ttyACM0` existe) | no se abrió; una captura UART futura debe autorizarse aparte |
| Wi-Fi en WSL | `cfg80211`/`mac80211` como módulos, **sin** drivers de adaptadores (mt76, ath9k…) | monitor mode vía `usbipd` no es viable sin kernel/módulos propios |

Discrepancia a resolver: el log del ESP dice `<SSID_HOME_ALT>`, Windows ve `<SSID_HOME>`. Puede ser otra SSID del mismo router (2,4 GHz) o un error de lectura; no se asume.

## 2. Datos que faltan (a pedir antes de decidir dónde capturar)

1. Router (`<IP_ROUTER>`, MAC `<MAC_ROUTER_LAN>`): marca, modelo, firmware, si ofrece SSH, captura de paquetes, espejo de puerto o `tcpdump`; qué interfaces expone (WAN, `br-lan`, Wi-Fi).
2. ¿Qué equipo emite `<SSID_HOME_ALT>` en el canal 1 (router, `.10` u otro)? ¿Es malla/extensor, con retorno cableado o inalámbrico? ¿Cuántos nodos y sus MAC/IP?
3. Tipo de WAN: DHCP/PPPoE/CGNAT/DS-Lite (decide la interfaz WAN y si hay IPv4 pública) y si pasa por un ONT/módem con puerto accesible.
4. ¿Hay QoS/SQM, smart-connect o canal automático? Anotar canal/banda y reserva DHCP para el ESP (fijarla requiere tocar el router).
5. Switches gestionables entre router y AP (¿espejo SPAN?).
6. Segundo equipo disponible: Raspberry Pi/Linux con puerto Ethernet o adaptador USB-Ethernet; adaptador Wi-Fi con modo monitor.
7. La IP/puerto UDP del servidor: no están en el log (`ESP_LOGI` comentado, `mqtt_protocol.cc:541`). Se descubren en la fase 0.

## 3. Formato del protocolo (verificado en código)

Cabecera de 16 B en claro, seguida del Opus cifrado con AES-CTR (los 16 B actúan además de IV). `mqtt_protocol.cc:341–377`, `SendAudio` y `udp_probe.h`:

| Offset (desde el inicio del payload UDP) | Campo | Codificación |
| --- | --- | --- |
| 0 | tipo: `0x01` audio, `0x02` PING, `0x03` PONG | 1 B |
| 1 | flags | 1 B |
| 2–3 | `payload_len` (sin cabecera) | big-endian (`ntohs`) |
| 4–7 | `ssrc` (en el probe, `aes_nonce+4`) | 4 B, constante por sesión |
| 8–11 | `timestamp` | big-endian (`ntohl`) |
| 12–15 | `sequence` | **big-endian** (`ntohl`); `htonl` en el envío |

El datagrama de audio mide 16 + `payload_len` (≈205 B de media en 2I → ≈221 B UDP, ≈249 B IP). El PING/PONG mide 32 B (`payload[2:4]=0x0010`, secuencia propia en 12–15 y HMAC en 16–31) y se envía cada 15 s + jitter hasta 1,5 s (13 sondas en 569 s). Que el servidor use el mismo `ssrc` en el audio descendente **se asume** y se comprueba en la fase 0. El payload no lo altera el NAT: sirve de clave entre WAN y LAN.

**Localizar el flujo tras NAT**: el audio descendente llega a `IP_ESP:puerto_efímero` desde `IP_servidor:puerto_servidor` (`connect()` a ese par); en WAN el origen es el mismo y el destino es `IP_pública:puerto_NAT`. El NAT sólo existe tras el primer paquete saliente (PING al abrir el canal; las sondas cada ≈15 s mantienen la entrada UDP). Filtro BPF independiente de la capa de enlace (incluido PPPoE): `udp[8]` es el byte 0 del payload.

- Descubrimiento (en LAN): `host <IP_ESP32> and udp and udp[8]==2 and udp[10]==0 and udp[11]==16` → el destino del PING es el servidor.
- Audio descendente: `dst host <IP_ESP32> and udp and udp[8]==1`; ascendente (micrófono): `src host <IP_ESP32>`.
- Clave de unión entre puntos: `(ssrc, seq)` por dirección; no usar puertos.

## 4. Capturas propuestas, por capacidad

| Nivel | Punto | Qué separa | Requisito |
| --- | --- | --- | --- |
| A (preferido) | **Router: WAN y `br-lan`/interfaz del AP a la vez**, con `tcpdump` | Servidor/Internet ↔ router ↔ AP/Wi-Fi ↔ dispositivo | acceso SSH o función de captura; hora NTP |
| A2 | AP/extensor `.10` (o el nodo que emite `<SSID_HOME_ALT>`), interfaz inalámbrica o puente | último salto cableado→radio | el nodo debe ser Linux/OpenWrt o dejar capturar |
| B | PC Ethernet **en línea** entre ONT/módem y router (2 NICs, puente de Windows) + `pktmon` | servidor/Internet ↔ resto, sin soporte del router | 2.ª NIC USB-Ethernet; corte de Internet de minutos; admin; sólo lado WAN |
| C (siempre, complemento) | **Sondas activas desde el PC** durante la prueba: `ping` con hora a `<IP_ESP32>`, `.1`, `.10` y a un host externo | latencia/pérdida PC→AP→ESP del salto local, independiente del servidor | el ESP responde a ICMP vía lwIP; el ahorro de energía debe estar en NONE (sólo en estado speaking) |
| D | Monitor mode en canal 1/BW20 (PC/Pi con adaptador adecuado) | reintentos 802.11, tiempos, A-MPDU; contenido sólo con el 4-way y la clave | adaptador compatible; PMF desactivado en el AP del ESP; reinicio del ESP para capturar el handshake |
| — | Windows `pktmon` como esnifer | **no sirve**: sólo ve el tráfico del propio PC | — |

Alternativa del encargo (PC por Ethernet): sin espejo de puerto o paso en línea, un PC por cable sólo ve difusión y su tráfico. El caso B (puente en línea) es la única forma de verlo sin router capaz. Un punto de acceso o hotspot de Windows (ICS) permitiría ver todo con un único reloj, pero exige que el ESP se conecte a otra SSID (cambia las credenciales en NVS, rompe el invariante de NVS idéntico y altera el entorno radio): **no recomendado** salvo como experimento de control con autorización específica.

Comandos propuestos (no ejecutados; ajustar interfaces a lo que el router muestre):

```sh
# Fase 0: descubrir servidor y puertos (ESP en sesión, 30 s)
tcpdump -ni <lan_if> -c 10 -s 96 \
  'host <IP_ESP32> and udp and udp[8]==2 and udp[10]==0 and udp[11]==16'

# Fase 1: capturas simultáneas (cabecera = 14+20+8+16; snaplen 96 evita llevar el Opus cifrado)
tcpdump -ni <wan_if> -s 96 --time-stamp-precision=nano -w /tmp/wan.pcap \
  'udp and host <SERVER_IP> and (udp[8]==1 or udp[8]==2 or udp[8]==3)'
tcpdump -ni <br_lan_o_wlan_if> -s 96 --time-stamp-precision=nano -w /tmp/lan.pcap \
  'udp and host <IP_ESP32> and (udp[8]==1 or udp[8]==2 or udp[8]==3)'
# Reloj de referencia, justo antes de arrancar y justo después
date -u +%s.%N
```

```powershell
# Sondas desde el PC (Windows; un ping por segundo basta para detectar huecos de ≈3 s)
$t = @('<IP_ESP32>','<IP_ROUTER>','<IP_LAN_HOST>','<IP_externa_o_servidor_ICMP>')
foreach ($h in $t) { Start-Job { param($h) ping.exe -t -w 1000 $h | ForEach-Object { "$([DateTime]::UtcNow.ToString('o')) $h $_" } } -ArgumentList $h }
```

Volumen: ≈17 paquetes/s × 112 B ≈ 2 MB/10 min por punto. Guardar en `tmp/` (ignorado por Git) con SHA-256.

## 5. Procedimiento de correlación (offline)

1. **Reloj del dispositivo ↔ host.** Con la captura UART existente (bloques con `host_monotonic`), la envolvente inferior de `host − uptime` por cubos de 10 s se ajusta a una recta; sobre los datos 2I reales sale una deriva de 45 ppm y residuos de −4 a +2 ms (script temporal `tmp/phase2i-analysis/clocksync.py`). El tick de log es de 10 ms, así que la hora del dispositivo queda en ≈±15 ms. `esp_timer` = tick de log − 0,161 s.
2. **Host ↔ router.** Anotar `date -u +%s.%N` en WSL y router en el mismo instante (dos terminales) antes y después. Refinar con los PONG: el log del ESP imprime `UDP RTT` al recibirlo, y el PONG aparece en la captura LAN; hay ≈30 anclas en 8 min. Offset = mediana de (hora log del PONG − hora captura LAN del PONG); la dispersión da el error.
3. **Eventos del dispositivo**: líneas `wrong sequence: got, expected` (hora = llegada al callback; perdidos = `got−expected`), `UDP RTT`, cambios `State:` y las ventanas `StreamTrace` (WriteInterval máx, DmaZeroIdle).
4. **Por cada seq 1…N de la sesión** construir `t_wan(seq)`, `t_lan(seq)` y `t_dev(seq)` (sólo conocido para el primero tras un salto y por la presencia/ausencia). Calcular: `Δ_wan→lan`, huecos de llegada a cada punto (>250 ms), conjunto perdido por punto, y para cada salto del dispositivo si los seq perdidos **estaban** en LAN.
5. **Clasificar** cada episodio (≥5 seq perdidos o hueco ≥1 s):

| WAN | LAN | Dispositivo | Interpretación |
| --- | --- | --- | --- |
| hueco/ráfaga o falta | igual | igual | Servidor o Internet |
| continuo | hueco/falta o ráfaga | igual | Router, retorno de malla o AP |
| continuo | continuo y completo | falta/hueco | Radio, driver, lwIP, callback: instrumentar (apartado 7 del informe previo) |
| continuo | continuo | continuo, pero hay silencio | Fallo posterior al callback (decode/cola); revisar traza |

6. **Sondas del PC** (apartado 4, C) como contexto: pérdida de ICMP a `.151` coincidente con el episodio apunta al salto Wi-Fi/lwIP local, no al servidor; pérdida a `.1`/`.10` apunta al LAN.
7. Análisis con un script Python puro (`struct`, lectura de pcap clásico/nanosegundos y del tipo de enlace); `scapy`/`tshark` no están disponibles.

## 6. Plan de ejecución y criterios

- Preparar un día en el que el entorno esté estable: canal, banda y reservas DHCP anotados; sin otros reinicios del ESP.
- Orden: (1) fase 0 de descubrimiento; (2) arrancar capturas A y sondas C; (3) abrir el monitor UART 2I habitual; (4) ≥5 ejecuciones de «música pop» de 2–3 min (en 2I hubo 8 avisos de salto y 1 episodio grave en 67 s de música); (5) detener con marcas de hora; (6) cierres normales.
- Éxito: al menos un episodio ≥1 s o ≥10 seq perdidos con captura en WAN y LAN a la vez. Sin episodio tras ≈15 min de música: no concluyente y no sirve para comparar B/2I.
- No cambiar firmware, canal ni SSID entre ejecuciones; guardar logs UART, pcaps, sondas y anotaciones de la hora de cada silencio percibido.

## 7. Puntos que requieren autorización expresa

1. Acceso administrativo al router/AP/extensor (SSH/web) y cualquier cambio (espejo de puerto, reserva DHCP, activar captura); riesgo de carga en el router y de almacenar tráfico del hogar.
2. Insertar un equipo en línea (caso B): interrumpe Internet y puede perderse la sesión.
3. Elevar privilegios en Windows (`pktmon`), instalar Wireshark/Npcap, `tcpdump` o adaptadores/drivers.
4. Enviar `ping` u otro tráfico al ESP (<IP_ESP32>) y a terceros; ejecutar jobs de sondas.
5. Abrir la UART de 2I (está *Attached* en `usbipd` hacia WSL) y repetir el ensayo musical con el servicio real.
6. Capturar el handshake WPA2 (reiniciar el ESP) o usar un adaptador en modo monitor; cualquier reprovisionamiento Wi-Fi del ESP.
7. Conservar o compartir los pcap: contienen IP/MAC del dispositivo y cabeceras de sesión (`ssrc`, `timestamp`, `seq`), aunque se trunquen a 96 B y el Opus quede fuera.
