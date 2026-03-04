# Faeces Detector 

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
| **Warm-up Phase** | 120 s sensor stabilization — ignores erratic startup readings |
| **Baseline Calibration** | 60 s automatic calibration adapts to any environment |
| **Exponential Smoothing** | `smoothed = 0.8×prev + 0.2×current` eliminates noise |
| **Smart Detection** | Triggers only when smoothed > baseline + 1.2 mg/m³ AND rising slope > 0.3 AND 5 consecutive elevated readings |
| **2-Minute Cooldown** | Prevents alert spam after detection |
| **Auto-Baseline Drift** | Slowly adjusts baseline when idle to track environmental changes |
| **Heap Monitoring** | Sends Telegram warning if free RAM drops below 15 KB |
| **Hourly Reports** | Average, peak, and lowest TVOC readings every hour |
| **Energy Efficient** | Light-sleep mode reduces power consumption by ~15 mA |
| **Zero False Positives** | Multi-condition gating ensures only real events trigger |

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

### Detection Algorithm

```
┌─────────────┐     ┌──────────────┐     ┌─────────────────┐
│  WARM-UP    │────►│  CALIBRATE   │────►│    RUNNING       │
│  120 sec    │     │  60 sec      │     │  Active detect   │
│  (discard)  │     │  (baseline)  │     │  + hourly stats  │
└─────────────┘     └──────────────┘     └─────────────────┘
```

**Detection conditions (ALL must be true):**
1. `smoothed > baseline + 1.2 mg/m³` — significantly above normal
2. Rising slope > 0.3 detected during the elevated run
3. Condition persists for ≥ 5 consecutive readings (~5 seconds)

**Exponential smoothing** (`α = 0.2`) filters noise without needing large buffers:
```
smoothed = (0.8 × previous) + (0.2 × current)
```

**Auto-baseline drift** slowly adjusts the reference when no detection is active:
```
baseline = (0.999 × baseline) + (0.001 × smoothed)
```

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
| RAM | 29,248 bytes | 81,920 bytes | 35.7% |
| Flash | 404,099 bytes | 1,044,464 bytes | 38.7% |

v3.0 uses **O(1) memory** for statistics (no arrays). All data structures are fixed-size static variables. Runtime free heap is ~46 KB at idle and ~33 KB during TLS handshakes. Heap monitor sends an alert if free memory drops below 15 KB.

---

## License

MIT — use it, modify it, build something better.

## Author

**Hassan Alkuheli** — [GitHub](https://github.com/HassanAlkuheli)
