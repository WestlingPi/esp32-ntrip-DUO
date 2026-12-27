# ESP32 NTRIP Duo

Dual NTRIP server (source) firmware for ESP32, built on **ESP-IDF v6.1.1**. Reads RTCM 3.x correction data over UART from a GNSS base receiver (such as a **Quectel/Waveshare LC29H(BS)** or **Unicore UM980**) and pushes it simultaneously to two NTRIP casters (for example Onocoy and a local caster or RTK2go).

Forked from [designer2k2/esp32-ntrip-DUO](https://github.com/designer2k2/esp32-ntrip-DUO) (originally based on [nebkat/esp32-xbee](https://github.com/nebkat/esp32-xbee) and [incarvr6/esp32-ntrip-DUO](https://github.com/incarvr6/esp32-ntrip-DUO)).

---

## Features

- **ESP-IDF v6.1.1** — modern toolchain, MbedTLS 4.x / PSA Crypto stack, and current Wi-Fi/lwIP fixes
- **Dual NTRIP output** — two independent NTRIP 1.0 server connections running in parallel
- **Web UI** — configure Wi-Fi, NTRIP credentials, UART pins/baud, and optional **UART boot commands** from a browser
- **Hardened HTTP & runtime** — fixed `basic_auth()` validation with constant-time Base64 comparison, path-traversal check, bounded string copies, `malloc` NULL checks, and fixed `config_restart()` priority assert
- **OTA firmware updates** — upload app updates over Wi-Fi at `http://<device-ip>/ota`
- **Live log & diagnostics** — real-time logs at `http://<device-ip>/log.html`, `/status` JSON endpoint, and `/core_dump` download
- **Auto-reconnect & heap watchdog** — exponential backoff on caster disconnect and automatic restart if free heap drops below 20 KB

---

## Hardware

| Component | Details |
|-----------|---------|
| MCU | ESP32 (4 MB flash), e.g., 30-pin ESP32-WROOM-32D dev board |
| GNSS receiver | Quectel/Waveshare **LC29H(BS)**, **Unicore UM980**, or any UART RTCM3 base receiver |
| UART (default) | **UART2** — TX `GPIO17` -> GNSS RX, RX `GPIO16` <- GNSS TX, `115200` 8N1 |
| LED (optional) | `GPIO21` Red, `GPIO22` Green, `GPIO23` Blue (common anode, active low) |

![Wiring diagram](docs/wiring.svg)

**Power supply note:** When the ESP32 and GNSS receiver share a 5 V rail, place a **470 µF** (`16–25 V`, `105°C`) electrolytic capacitor in parallel with a **100 nF** (`50 V`, `X7R`) ceramic capacitor across `5 V` and `GND` near the boards to prevent voltage sag during Wi-Fi TX spikes.

---

## GNSS Receiver Setup

### Quectel / Waveshare LC29H(BS) *(Default)*

1. On the Waveshare LC29H(BS) HAT, set the UART jumper to **Position B** and wire:
   - `5V` (Pin 2/4) <-> ESP32 `VIN` (`5V`)
   - `GND` (Pin 6) <-> ESP32 `GND`
   - Pin 8 (Pi TXD / LC29H `RXD`) <-> ESP32 `GPIO17` (`TX2`)
   - Pin 10 (Pi RXD / LC29H `TXD`) <-> ESP32 `GPIO16` (`RX2`)
2. Configure the receiver into Base mode and run Survey-In (or enter Fixed ECEF coordinates) via QGNSS or the Web UI **Serial Command** box, then save with `$PQTMSAVEPAR*5A`:

   ```text
   $PQTMCFGRCVRMODE,W,2*29
   $PAIR434,1*24
   $PAIR432,1*22
   $PQTMCFGSVIN,W,1,3600,15.0,0,0,0*3D
   $PQTMSAVEPAR*5A
   ```

3. **Boot commands (MSM7 persistence):** `LC29H(BS)` reverts `$PAIR432,1` (MSM7) back to MSM4 across a cold power cycle even after `$PQTMSAVEPAR*5A`. By default, this firmware sends the following commands from **UART -> Boot Commands** on every boot (editable in the Web UI):

   ```text
   $PAIR434,1*24
   $PAIR432,1*22
   ```

### Unicore UM980

1. Wire ESP32 `GPIO17` (`TX2`) -> UM980 `RX`, ESP32 `GPIO16` (`RX2`) <- UM980 `TX`, and common `GND` (check carrier board supply voltage before connecting `5V`).
2. Configure the UM980 into BASE mode (with Survey-In or surveyed fixed coordinates) and enable the desired RTCM3 messages, then persist with `SAVECONFIG`:

   ```text
   MODE BASE
   SAVECONFIG
   ```

3. In the ESP32 Web UI under **UART -> Configure**, clear the **Boot Commands** box and click **Save** (UM980 persists its RTCM settings internally with `SAVECONFIG`, so no boot commands are needed).

---

## Pre-built Firmware

Use the [latest release](https://github.com/WestlingPi/esp32-ntrip-DUO/releases/latest) — binaries are built automatically by CI with ESP-IDF v6.1.1:

| File | Use for |
|------|---------|
| `ESP32-NTRIP-DUO-flash.bin` | **First-time flash** — full image (bootloader + partition table + firmware + web UI). Use with ESPHome Web or `esptool`. |
| `ESP32-NTRIP-DUO-ota.bin` | **OTA updates** — app binary only. Upload at `http://<device-ip>/ota` after the first flash. |

> **Note:** `/ota` updates the app partition (`factory` / `ota_0`), not the `www` SPIFFS web UI partition. If the Web UI (`www/`) changed, flash `build/www.bin` at `0x210000` (preserves NVS settings) or flash the full merged image via USB.

---

## Build & Flash

**Requirements:** [ESP-IDF v6.1.1](https://docs.espressif.com/projects/esp-idf/en/v6.1.1/esp32/get-started/) or Docker (`espressif/idf:v6.1.1`).

### Build with Docker *(No Host Toolchain Needed)*

```bash
docker run --rm -u "$(id -u):$(id -g)" -e HOME=/tmp \
  -v "$PWD":/project -w /project \
  espressif/idf:v6.1.1 \
  bash -c "idf.py build && idf.py merge-bin -o ESP32-NTRIP-DUO-flash.bin"
```

### Build with Native ESP-IDF v6.1.1

```bash
idf.py build
idf.py merge-bin -o ESP32-NTRIP-DUO-flash.bin
```

Output files:

| File | Use for |
|------|---------|
| `build/esp32-xbee.bin` | App-only binary for OTA updates via `http://<device-ip>/ota` |
| `build/www.bin` | SPIFFS Web UI partition image (`0x210000`) |
| `build/ESP32-NTRIP-DUO-flash.bin` | Full merged image for first-time flash at `0x0` |

### First-Time Flash — ESPHome Web Flasher

1. Open [ESPHome Web](https://web.esphome.io) in Chrome or Edge.
2. Connect the ESP32 via USB, click **Connect**, and select the serial port.
3. Click **Install** and select `build/ESP32-NTRIP-DUO-flash.bin`.

### First-Time Flash — `idf.py`

```bash
idf.py flash
```

### Updating Both App and Web UI Without Erasing NVS

```bash
python3 -m esptool --chip esp32 write-flash 0x10000 build/esp32-xbee.bin 0x210000 build/www.bin
```

---

## Flash Layout

| Partition | Size | Description |
|-----------|------|-------------|
| `nvs` | 24 KB | Configuration (Wi-Fi, NTRIP credentials, UART & boot commands) |
| `factory` | 1 MB | Primary firmware |
| `ota_0` | 1 MB | OTA update target |
| `www` | 1 MB | Web UI files (SPIFFS) |
| `coredump` | 192 KB | Crash core dump storage |
| `otadata` | 8 KB | OTA boot partition selector |

---

## First Boot

1. Device starts a Wi-Fi hotspot (`ESP_XBee_*`).
2. Connect and open `http://192.168.4.1`.
3. Configure your Wi-Fi credentials, Web UI Basic Auth password, UART settings / boot commands, and NTRIP server credentials (for Onocoy NTRIP 1.0, enter your Onocoy NTRIP username in the **Mountpoint** field).
4. Click **Save** — the device restarts cleanly and connects.

---

## Remote Diagnostics

| URL | Description |
|-----|-------------|
| `http://<ip>/log.html` | Live log stream |
| `http://<ip>/status` | JSON: heap, uptime, reset reason, Wi-Fi RSSI, stream byte counts |
| `http://<ip>/core_dump` | Download crash core dump (if available) |
| `http://<ip>/ota` | OTA firmware update page |

Analyse a downloaded core dump:

```bash
idf.py coredump-info -c core_dump.bin
```
