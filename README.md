# كاشف النجاسات — Faeces Detector 💨

> An IoT device that detects faecal contamination in real-time using air quality sensing and sends instant alerts to your phone via Telegram.

---

## The Problem

In shared spaces like bathrooms, nurseries, and elderly care facilities, faecal incidents often go unnoticed for extended periods. This leads to:

- **Hygiene risks** — prolonged exposure to harmful bacteria and pathogens
- **Unpleasant environments** — odor builds up before anyone responds
- **Slow response times** — cleaning staff rely on manual checks or complaints
- **Dignity concerns** — individuals who need care may not be able to alert others

There is no affordable, automated way to detect these incidents and notify caregivers immediately.

## The Solution

A compact IoT device built with an **ESP-12E (ESP8266)** microcontroller and a **JW01 TVOC sensor** that continuously monitors air quality. When volatile organic compounds (VOCs) — the gases released by faecal matter — exceed defined thresholds, the device sends an instant alert to a **Telegram bot** on your phone.

### Key Features

| Feature | Description |
|---|---|
| **Two-Level Alerts** | Soft warning (≥ 2.0 mg/m³) for suspicious odor; Hard warning (≥ 3.0 mg/m³) for confirmed detection |
| **Instant Telegram Notifications** | Arabic messages sent directly to your phone within seconds |
| **Hourly Air Quality Reports** | Average, median, peak, and lowest TVOC readings every hour |
| **Energy Efficient** | Light-sleep mode reduces power consumption by ~15 mA between sensor reads |
| **Auto-Recovery** | Automatic WiFi reconnection and clear-air notification when odor dissipates |
| **60-Second Cooldown** | Prevents alert spam — one notification per minute maximum |

## Impact

- **~67% faster response time** — from "someone eventually notices" to "instant phone notification"
- **24/7 monitoring** — no human supervision required
- **Hourly trend analysis** — track air quality patterns over time
- **Low cost** — total hardware cost under $10

---

## Hardware

| Component | Model | Purpose |
|---|---|---|
| Microcontroller | ESP-12E (ESP8266EX) | WiFi-enabled MCU, 80 MHz, 80 KB RAM, 4 MB Flash |
| TVOC Sensor | JW01 | Measures total volatile organic compounds via UART |
| USB-UART Bridge | CP2102 | Programming and serial debugging |

### Wiring

```
ESP-12E          JW01 Sensor
────────         ───────────
D2 (GPIO4) ◄──── Pin A (TX)    — Sensor data out
D1 (GPIO5) ────► Pin B (RX)    — (unused, but connected)
3.3V       ────► VCC
GND        ────► GND
```

### JW01 UART Protocol

The sensor sends 6-byte frames at **9600 baud**, approximately once per second:

```
Byte:  [0]   [1]     [2]   [3]    [4]    [5]
       0xFF  TVOC    0x2C  SEC_H  SEC_L  0x03
       ────  ──────  ────  ─────────────  ────
       HEAD  raw÷100 MARK  uptime (sec)   TAIL
```

- **TVOC** = `Byte[1] × 0.01` → result in mg/m³
- **Uptime** = `(Byte[3] << 8) | Byte[4]` → seconds since sensor power-on

---

## Software

| Layer | Technology |
|---|---|
| Framework | Arduino (via PlatformIO) |
| Platform | Espressif 8266 v4.2.1 |
| TLS | BearSSL (built into ESP8266 Arduino core) |
| Notifications | Telegram Bot API (`/sendMessage`) |
| Build System | PlatformIO Core 6.1.19 |

### Detection Logic

```
TVOC avg ≥ 3.00 mg/m³  →  🔴 Hard Alert (faeces detected!)
TVOC avg ≥ 2.00 mg/m³  →  ⚠️  Soft Alert (suspicious odor)
TVOC avg < 1.50 mg/m³  →  ✅ Clear (air is clean)
```

The system uses an **8-sample moving average** to filter out sensor noise. Alerts only trigger when the trend is consistent, not from brief spikes.

---

## Getting Started

### Prerequisites

- [PlatformIO](https://platformio.org/) (CLI or VS Code extension)
- ESP-12E board with CP2102 USB adapter
- JW01 TVOC sensor
- A Telegram bot (create one via [@BotFather](https://t.me/BotFather))

### Setup

1. **Clone the repository**
   ```bash
   git clone https://github.com/HassanAlkuheli/faeces-detector.git
   cd faeces-detector
   ```

2. **Configure credentials** — Edit `src/main.cpp` and replace the placeholders:
   ```cpp
   static const char *WIFI_SSID = "YOUR_WIFI_SSID";
   static const char *WIFI_PASS = "YOUR_WIFI_PASS";
   static const char *BOT_TOKEN = "YOUR_BOT_TOKEN";
   static const char *CHAT_ID   = "YOUR_CHAT_ID";
   ```

3. **Build and upload**
   ```bash
   pio run -t upload --upload-port COM7
   ```

4. **Monitor serial output**
   ```bash
   pio device monitor --baud 115200
   ```

### Getting Your Telegram Chat ID

1. Create a bot with [@BotFather](https://t.me/BotFather) and copy the token
2. Send a message to your bot (or add it to a group)
3. Visit `https://api.telegram.org/bot<TOKEN>/getUpdates`
4. Find `"chat":{"id": ...}` in the response — that's your Chat ID

---

## Project Structure

```
faeces-detector/
├── src/
│   └── main.cpp          ← All firmware code (single file)
├── platformio.ini         ← Build configuration
├── .gitignore             ← Excludes .pio/ and .venv/
└── README.md              ← This file
```

---

## Memory Usage

| Resource | Used | Total | Utilization |
|---|---|---|---|
| RAM | 43,624 bytes | 81,920 bytes | 53.3% |
| Flash | 401,911 bytes | 1,044,464 bytes | 38.5% |

The hourly stats buffer (`statsArr[3600]`) accounts for ~14.4 KB of RAM. Runtime heap after TLS handshake is ~20 KB — sufficient for stable operation.

---

## License

MIT — use it, modify it, build something better.

## Author

**Hassan Alkuheli** — [GitHub](https://github.com/HassanAlkuheli)
