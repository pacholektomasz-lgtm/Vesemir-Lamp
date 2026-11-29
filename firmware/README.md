# Vesemir lamp – firmware (ESP-IDF / FreeRTOS)

Firmware for the Vesemir lamp: ESP32-S3, 8 × WS2812 LEDs, web UI, MQTT with
Home Assistant discovery, OTA updates. Built with **ESP-IDF 5.5**.

Full documentation: see the project wiki.

## Build

```bash
idf.py set-target esp32s3      # once
idf.py menuconfig              # Vesemir lamp -> set "Web admin password" (required)
idf.py build
idf.py -p COM4 flash monitor   # COM port of the lamp's USB-C
```

VS Code: open this folder with the Espressif ESP-IDF extension, then
*ESP-IDF: Build / Flash / Monitor*.

The build intentionally fails until a web admin password is set – a public
default password would let anybody on the network flash their own firmware.

### menuconfig → Vesemir lamp

| Option | Default | |
|---|---|---|
| WS2812 data GPIO | 38 | |
| Number of LEDs | 8 | |
| Default WiFi SSID / password | empty | used only when nothing was saved from the UI |
| Setup AP SSID | `esp32-lamp` | |
| Setup AP password | empty (open) | min. 8 chars for WPA2 |
| Setup AP IP | `192.168.0.1` | also DHCP gateway and captive-portal DNS |
| Web admin user / password | `admin` / **required** | HTTP Basic auth |
| Seconds without WiFi before the AP starts | 30 | |
| LED state save delay | 3000 ms | debounced NVS write |

## Flashing over USB without touching BOOT

The lamp's USB-C is the ESP32-S3 built-in USB-Serial-JTAG. esptool resets the
chip into the ROM download mode through it, so `idf.py flash` works without the
BOOT jumper – even when the firmware is boot-looping. If the chip is left
waiting in download mode (`boot:0x0 ... waiting for download`), start the
firmware with:

```bash
python -m esptool --chip esp32s3 -p COM4 --before no_reset --after hard_reset run
```

## Block diagram

```mermaid
flowchart LR
  subgraph EXT["Outside world"]
    BROWSER["Browser / phone"]
    BROKER["MQTT broker<br/>⇄ Home Assistant"]
    PC["PC on USB-C<br/>idf.py / terminal"]
  end

  subgraph IN["Input tasks"]
    HTTPD["<b>httpd</b><br/>web_server<br/>web UI · REST · OTA"]
    MQTT["<b>mqtt_task</b><br/>mqtt_manager<br/>commands · HA discovery"]
    CONSOLE["<b>console</b><br/>serial commands"]
  end

  STATE{{"<b>app_state</b><br/>LedState + DeviceConfig<br/>FreeRTOS mutex"}}

  subgraph OUT["Output tasks"]
    LED["<b>led</b><br/>led_control<br/>effects · blinks · restart"]
    TMR["<b>Tmr Svc</b><br/>save 3 s after<br/>the last change"]
  end

  subgraph HW["ESP32-S3 hardware"]
    LEDS["RMT → 8 × WS2812B<br/>GPIO38"]
    FLASH[("Flash<br/>NVS · SPIFFS · app0/app1")]
  end

  BROWSER -- "HTTP" --> HTTPD
  BROKER -- "set/…" --> MQTT
  PC -- "commands" --> CONSOLE

  HTTPD -- "update_led()" --> STATE
  MQTT -- "update_led()" --> STATE
  CONSOLE -- "update_led()" --> STATE

  STATE -- "queue msg" --> LED
  STATE -- "xTimerReset" --> TMR
  STATE -. "listener: publish state/…" .-> MQTT

  LED --> LEDS
  TMR -- "storage: NVS" --> FLASH
  HTTPD -. "OTA image" .-> FLASH
```

More diagrams (network side, slider sequence, Wi-Fi states): [Wiki → Firmware architecture](https://github.com/pacholektomasz-lgtm/Vesemir-Lamp/wiki/Firmware-Architecture).

## Tasks

| Task | Core | Prio | Role |
|---|---|---|---|
| `led` | 1 | 5 | only owner of the WS2812 strip (RMT): effects, status blinks, restart |
| `wifi_sup` | 0 | 4 | WiFi events, reconnect with back-off, setup AP, captive portal, scan |
| `httpd` | 0 | 5 | web UI, REST, OTA |
| `mqtt_task` | – | 5 | esp-mqtt client |
| `dns` | 0 | 3 | captive-portal DNS while the setup AP is active |
| `console` | – | 2 | serial commands over USB |
| `Tmr Svc` | – | – | debounced NVS write of the LED state |

Shared state lives in `app_state` behind a FreeRTOS mutex; other tasks get
copies. The WiFi/IP event handlers only set flags – all work happens in
`wifi_sup` (the system event task has a small stack).

## Files

| File | |
|---|---|
| `main/main.cpp` | start-up, OTA image confirmation after 60 s |
| `main/app_state.*` | thread-safe LED state + configuration |
| `main/storage.*` | NVS (same keys as the old Arduino firmware) |
| `main/ws2812.*` | WS2812 driver on the RMT peripheral |
| `main/led_control.*` | LED task and effects |
| `main/wifi_manager.*` | STA/AP supervisor |
| `main/captive_dns.*` | DNS server for the setup AP |
| `main/web_server.*` | HTTP server, templates, OTA, uploads |
| `main/mqtt_manager.*` | MQTT + Home Assistant discovery (JSON schema) |
| `main/console.*` | serial console |
| `main/web/index.html` | web UI (embedded in the firmware, PL/EN, light/dark) |
| `main/web/ota.html` | fallback OTA page `/ota` |
| `partitions.csv` | 4 MB layout: nvs, otadata, 2 × 1.25 MB app, spiffs, coredump |
