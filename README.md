# Vesemir Lamp

Okrągła płytka z ESP32-S3 i ośmioma diodami WS2812B, która zamienia lampę
w inteligentne światło sterowane przez przeglądarkę, MQTT i Home Assistant.
Własny projekt PCB (Altium) i własny firmware na ESP-IDF / FreeRTOS.

*A round ESP32-S3 board with eight WS2812B LEDs that turns a lantern into a
smart light – web UI, MQTT and Home Assistant. Custom PCB (Altium) and
ESP-IDF / FreeRTOS firmware.*

<p align="center">
  <img src="docs/images/lamp.jpg" width="38%" alt="Lampa Vesemir">
  <img src="docs/images/pcb-assembled-top.jpg" width="58%" alt="Zmontowana płytka">
</p>

**📖 Dokumentacja: [Wiki](../../wiki)**

## Co potrafi

- 8 diod WS2812B: kolor RGB, jasność i efekty – ogień, wolny ogień, tęcza,
  żółta fala, zielony nurt
- strona WWW w lampie (PL/EN, jasny/ciemny motyw), działa też bez internetu
- Home Assistant przez MQTT discovery – jasność, kolor i efekty w jednej encji
- aktualizacja przez sieć (OTA) z automatycznym powrotem do poprzedniej wersji
- tryb konfiguracji: własna sieć Wi-Fi `esp32-lamp` z portalem przechwytującym
- wgrywanie po USB-C bez naciskania przycisków (wbudowany USB-Serial-JTAG)

## Zawartość repozytorium

| Folder | |
|---|---|
| [`firmware/`](firmware) | firmware ESP-IDF 5.5 (C++, FreeRTOS) |
| [`hardware/`](hardware) | projekt Altium: schematy, PCB, BOM, Gerbery, PDF-y |
| [`docs/images/`](docs/images) | zdjęcia |

## Szybki start

```bash
cd firmware
idf.py set-target esp32s3
idf.py menuconfig        # Vesemir lamp -> Web admin password (wymagane)
idf.py -p COM4 flash monitor
```

Potem połącz się z siecią `esp32-lamp`, otwórz `http://192.168.0.1` i wybierz
swoją sieć Wi-Fi. Szczegóły: [Wiki → Pierwsze uruchomienie](../../wiki/Pierwsze-uruchomienie).

## Sprzęt w skrócie

| | |
|---|---|
| MCU | ESP32-S3 (QFN56), flash W25Q64 8 MB, kwarc 40 MHz |
| Zasilanie | USB-C 5 V → PMEG6030 → TPS562201 (3,3 V / 2 A); diody z 5 V |
| LED | 8 × WS2812B w łańcuchu, DIN na GPIO38 |
| Złącza | USB-C (zasilanie + USB-Serial-JTAG), P1 UART/BOOT, P2 JTAG |

Więcej: [Wiki → Sprzęt](../../wiki/Sprzet).
