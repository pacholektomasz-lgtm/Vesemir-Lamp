# Vesemir Lamp

A round ESP32-S3 board with eight WS2812B LEDs that turns a lantern into a
smart light – controlled from a browser, over MQTT and from Home Assistant.
Custom PCB (Altium) and custom ESP-IDF / FreeRTOS firmware.

<p align="center">
  <img src="docs/images/lamp.jpg" width="38%" alt="Vesemir lamp">
  <img src="docs/images/pcb-assembled-top.jpg" width="58%" alt="Assembled board">
</p>

**📖 Documentation: [Wiki](../../wiki)**

## Features

- 8 × WS2812B LEDs: RGB colour, brightness and effects – fire, slow fire,
  rainbow, rolling yellow, green flow
- web UI served by the lamp (English/Polish, light/dark theme), works without
  internet access
- Home Assistant via MQTT discovery – brightness, colour and effects in one entity
- over-the-air updates (OTA) with automatic rollback to the previous version
- setup mode: own Wi-Fi network `esp32-lamp` with a captive portal
- flashing over USB-C without pressing any buttons (built-in USB-Serial-JTAG)

## Repository contents

| Folder | |
|---|---|
| [`firmware/`](firmware) | ESP-IDF 5.5 firmware (C++, FreeRTOS) |
| [`hardware/`](hardware) | Altium project: schematics, PCB, BOM, Gerbers, PDFs |
| [`docs/images/`](docs/images) | photos |

## Quick start

```bash
cd firmware
idf.py set-target esp32s3
idf.py menuconfig        # Vesemir lamp -> Web admin password (required)
idf.py -p COM4 flash monitor
```

Then connect to the `esp32-lamp` network, open `http://192.168.0.1` and pick
your Wi-Fi network. Details: [Wiki → Getting started](../../wiki/Getting-Started).

## Hardware at a glance

| | |
|---|---|
| MCU | ESP32-S3 (QFN56), 8 MB W25Q64 flash, 40 MHz crystal |
| Power | USB-C 5 V → PMEG6030 → TPS562201 (3.3 V / 2 A); LEDs powered from 5 V |
| LEDs | 8 × WS2812B daisy-chained, DIN on GPIO38 |
| Connectors | USB-C (power + USB-Serial-JTAG), P1 UART/BOOT, P2 JTAG |

More: [Wiki → Hardware](../../wiki/Hardware).
