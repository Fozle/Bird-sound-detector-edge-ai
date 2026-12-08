# BirdMonitor

A low-cost IoT bird-sound detector. A Seeed Studio XIAO ESP32-S3 with an ICS43434 I2S microphone records 5-second clips, uploads them to a cloud server, and the server identifies species with BirdNET Analyzer. Results are shown on a web dashboard.

## Architecture

```
ICS43434 mic -> XIAO ESP32-S3 -> Wi-Fi -> FastAPI (/upload) -> BirdNET Analyzer -> SQLite -> Dashboard
```

- **Firmware:** Arduino (ESP32 core 2.0.18), in `firmware/`
- **Server:** FastAPI + BirdNET Analyzer on a VPS, SQLite database
- **Dashboard:** React / Next.js

## Hardware

| Part | Notes |
|---|---|
| Seeed Studio XIAO ESP32-S3 | Board |
| ICS43434 I2S MEMS microphone | Left channel (SEL tied to GND) |

### Wiring

| ICS43434 | XIAO ESP32-S3 |
|---|---|
| 3V | 3V3 |
| GND | GND |
| SEL | GND |
| BCLK | D8 (GPIO 7) |
| LRCL | D9 (GPIO 8) |
| DOUT | D10 (GPIO 9) |

## Firmware

Open `firmware/BirdMonitor_XIAO_Provisioning/BirdMonitor_XIAO_Provisioning.ino` in Arduino IDE.

**Arduino settings**

- Board: `XIAO_ESP32S3`
- Arduino ESP32 core: 2.0.18
- Tools → USB CDC On Boot: **Enabled**
- Library: ArduinoJson

**Wi-Fi setup (no code changes needed)**

1. On first boot, or after Wi-Fi keeps failing, the device starts a setup hotspot named `BirdMonitor-XXXXXX`.
2. Connect a phone to that hotspot and open `http://192.168.4.1`.
3. Choose your 2.4 GHz network, enter its password, and save.
4. The device restarts and connects.

Change `SETUP_AP_PASSWORD` in the sketch before giving devices to other people.

## Server

The upload endpoint is `POST /upload` (multipart form with `file` and `device_id`). It returns JSON with `status`, `total_detections`, and `top_detection`.
Website :https://birdnet-cloud-dashboard.vercel.app/
## Status

| Part | State |
|---|---|
| Wi-Fi connection | Working |
| Microphone recording | Working |
| Upload to server | Working |
| BirdNET detections | Working (voice detections seen; bird detection still to confirm) |
| Wi-Fi setup mode | Written, not yet tested |
| Per-device IDs on server | Not yet implemented |
| Upload authentication | Not yet implemented |

## Known issues

- The gain values (`I2S_SHIFT`, `GAIN_FACTOR`) may clip loud audio. Verify with recordings before changing them.
- The upload endpoint has no authentication yet, so anyone who knows the server address can send audio.
- `device_id` is sent with uploads, but the server does not store it yet.
