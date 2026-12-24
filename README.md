# ⚡ SmartEC — ESP32-C3 Smart Electricity Meter

![PlatformIO](https://img.shields.io/badge/PlatformIO-ESP32--C3-orange?logo=platformio)
![Framework](https://img.shields.io/badge/Framework-Arduino-00979D?logo=arduino)
![Protocol](https://img.shields.io/badge/Protocol-MQTTS%20%7C%20ThingsBoard-blue)
![Power](https://img.shields.io/badge/Mode-Deep%20Sleep%20%2B%20Daily%20TX-success)

An ultra-low-power IoT smart electricity meter firmware built on the **ESP32-C3 SuperMini** for monitoring power consumption from pulse-output electricity meters (S0 / optical sensor) and securely transmitting telemetry to **ThingsBoard** over **MQTTS**.

Designed for long-term battery operation, SmartEC combines hardware interrupt pulse counting in Deep Sleep, hourly NVS Flash persistence, daily `total_kwh` and battery telemetry uploads (with server-side timestamping on ThingsBoard), an interactive Hebrew Captive Portal with automatic pulse-width calibration, and a dedicated passive UART diagnostic logger for field troubleshooting without a PC.

---

## ✨ Key Features

### 🔌 Main Meter Controller (`main_c3.cpp`)
- **Ultra-Low-Power Pulse Counting (Deep Sleep):**
  - Wakes briefly on each physical meter pulse (`GPIO 4`) without initializing the Wi-Fi modem, ADC, or Serial interface, then immediately returns to Deep Sleep.
  - Preserves pulse counts and runtime state across sleep cycles in `RTC_DATA_ATTR` memory, with hourly NVS Flash backups (`Preferences`).
- **Hourly Flash Backup & Daily Telemetry Transmission:**
  - Wakes every hour (`TIME_TO_SLEEP_SEC = 3600`) to safely persist `pulse_count` to Flash and increment the daily hour counter (`hourly_save_count`) without enabling Wi-Fi.
  - Once every **24 hours** (`DAILY_TX_INTERVAL_SEC`), wakes the Wi-Fi radio and transmits `total_kwh`, `battery_voltage`, and (when recovering from power loss) `"alert": "power_loss_detected"` to ThingsBoard, which assigns the timestamp server-side without requiring NTP.
  - Legacy 12-hour batch-record logic (`[LEGACY_BATCH_MODE]`) is preserved in comments inside `src/main_c3.cpp` with step-by-step restoration instructions.
- **Built-in Captive Portal & Auto Pulse Calibration:**
  - Starts an independent Wi-Fi Access Point (`SmartMeter-Setup`) with automatic DNS Captive Portal redirection on Android and iOS.
  - **Step 1 — Connection Check & Pulse-Width Measurement:** Measures incoming physical pulse widths over a 2-minute test window and automatically calculates optimal debounce filtering (`Debounce = pulse_width + 30ms`).
  - **Step 2 — Configuration Form:** Configures 2.4GHz Wi-Fi credentials, meter pulse constant (`Imp/kWh`), initial meter reading (`kWh`), meter label, and customer email.
- **Secure ThingsBoard Integration (MQTTS + Auto-Provisioning):**
  - Performs automated device provisioning on port `8883` (`/provision/request` & `/provision/response`) to obtain and persist a unique device access token (`tb_token` in NVS).
  - Publishes client attributes (`email`, `label`, `last_month_read`) and telemetry (`v1/devices/me/telemetry`).
  - Reports cold-boot/power-loss recovery alerts (`"alert": "power_loss_detected"`) and supports instant manual uploads via a dedicated button (`GPIO 5`) without resetting the 24-hour schedule.
- **Battery Voltage Monitoring:**
  - Samples battery voltage via a `1MΩ + 1MΩ` voltage divider on `GPIO 0` (`ADC1_CH0`, 16-sample averaging) both at idle and under Wi-Fi RF load (`RF Load Sag`).
- **ESP32-C3 SuperMini Stability Optimizations:**
  - Caps Wi-Fi TX power at `8.5 dBm` (`WIFI_POWER_8_5dBm`) to prevent voltage regulator brownouts, disables the brownout detector, and locks LED GPIO state during Deep Sleep (`gpio_deep_sleep_hold_en`).

### 📡 Passive Diagnostic Logger / UART Sniffer (`logger_c3.cpp`)
An optional secondary **ESP32-C3 SuperMini** that passively captures UART debug logs from the meter controller for field diagnostics:
- **Smart Filter:** Automatically strips noisy ESP-ROM bootloader lines and writes only meaningful wakeup sessions to **LittleFS** (`/uart_log.txt`, up to 1.5MB with automatic archiving to `/uart_log_old.txt`).
- **Low-Power Standby:** Runs the CPU at `80MHz` with the Wi-Fi radio completely off (`WIFI_OFF`) by default.
- **On-Demand Mobile Web UI:** Pressing the `BOOT` button (`GPIO 9`) temporarily launches a Wi-Fi Access Point (`SmartEC-Logger-AP`) to view recent logs, download the full `.txt` log, or clear logs at `http://192.168.4.1` (auto-disables after 3 minutes).
- **USB Serial CLI:** Supports interactive commands over USB (`d` = dump log, `s` = status, `c` = clear, `w` = toggle Wi-Fi AP, `h` = help).

---

## 🏗️ System Architecture

```mermaid
flowchart LR
    Meter["Electricity Meter (S0 / Optical Pulse)"] -->|GPIO 4 - Falling Edge| MCU["ESP32-C3 SuperMini (Meter)"]
    Bat["Battery + 1MΩ/1MΩ Divider"] -->|GPIO 0 - ADC1| MCU
    Btn["Manual TX Button (GPIO 5)"] --> MCU
    MCU -->|Deep Sleep + Hourly Flash Save| MCU
    MCU -->|Daily MQTTS :8883 / TLS| TB["ThingsBoard Cloud"]
    MCU -.->|UART TX GPIO 21| Logger["ESP32-C3 Logger (GPIO 7 RX)"]
    Logger -->|LittleFS + On-Demand Wi-Fi AP| Phone["Mobile Browser / USB Serial"]
```

---

## 📌 Pinout

### Main Meter Controller (`esp32-c3-devkitm-1`)

| Function | GPIO | Notes |
|---|---|---|
| Meter Pulse Input (`PULSE_PIN`) | `GPIO 4` | `INPUT_PULLUP`, `FALLING` edge interrupt & Deep Sleep wakeup |
| Manual TX Button (`MANUAL_TX_PIN`) | `GPIO 5` | `INPUT_PULLUP`, wakes from sleep and triggers immediate upload (preserves 24h counter) |
| Battery Voltage ADC (`BATTERY_ADC_PIN`) | `GPIO 0` | `ADC1_CH0` via `1MΩ + 1MΩ` voltage divider (ratio `2.0`) |
| Setup / Factory Reset (`RESET_BUTTON`) | `GPIO 9` | Built-in `BOOT` button: short press (`<3s`) opens Setup Portal, long press (`≥3s`) performs Factory Reset |
| Status LED (`LED_PIN`) | `GPIO 8` | Built-in SuperMini LED (`Active LOW`), held OFF during Deep Sleep |
| UART Debug Output to Logger | `GPIO 21` | `UART TX` line (active when `ENABLE_SERIAL_DEBUG` is defined) |

### Diagnostic Logger (`logger_c3`)

| Function | GPIO | Notes |
|---|---|---|
| UART Sniffer Input (`SNIFFER_RX_PIN`) | `GPIO 7` | `UART1 RX` (`INPUT_PULLUP`), connects to Meter `GPIO 21` TX |
| Wi-Fi AP Toggle (`AP_TOGGLE_BTN`) | `GPIO 9` | Built-in `BOOT` button to toggle the diagnostic Web UI AP |
| Status LED (`LED_PIN`) | `GPIO 8` | ON (`Active LOW`) while the Wi-Fi AP is active |

---

## 📂 Project Structure

```text
smartEC/
├── platformio.ini                  # PlatformIO config & build environments (Meter + Logger)
├── src/
│   ├── main_c3.cpp                 # Main electricity meter firmware for ESP32-C3 SuperMini
│   └── logger_c3.cpp               # Passive UART diagnostic logger / sniffer firmware
├── hardware/                       # Custom PCB design, schematics, BOM & Gerber files
│   ├── README.md                   # Hardware revisions index
│   └── v1.0/                       # Rev v1.0: SCT-013-000 CT energy harvester + ESP32-C3 carrier PCB
├── backup/
│   └── main_esp32_wroom_backup.cpp # Legacy firmware backup for ESP32-WROOM
├── include/
│   └── secrets.h.example           # Template for server & provisioning credentials
├── lib/
└── test/
```

> 🔧 **Custom Hardware & PCB Fabrication:** Full schematics, PCB photos, Bill of Materials (`BOM.csv`), EasyEDA source files, and production Gerbers are documented in [`hardware/v1.0/README.md`](hardware/v1.0/README.md).

---

## 🚀 Setup & Flashing (PlatformIO)

### Prerequisites
- [PlatformIO](https://platformio.org/) (VS Code extension or CLI)
- **ESP32-C3 SuperMini** board (plus a second board if using the diagnostic Logger)

### 1. Create Your Local Secrets File
Copy the provided template [`include/secrets.h.example`](include/secrets.h.example) to `include/secrets.h` (which is ignored by Git) and fill in your private values:

```bash
cp include/secrets.h.example include/secrets.h
```

Edit `include/secrets.h` with your details:
- `SECRET_MQTT_SERVER`: Your ThingsBoard broker hostname.
- `SECRET_PROVISION_KEY` / `SECRET_PROVISION_SECRET`: Your ThingsBoard auto-provisioning credentials.
- `SECRET_METER_AP_PASS` / `SECRET_LOGGER_AP_PASS`: Local Wi-Fi Access Point passwords (minimum 8 characters).

### 2. Configure Sampling & Daily TX Intervals
Before building, review the timing constants at the top of [`src/main_c3.cpp`](src/main_c3.cpp) as needed:
- `TIME_TO_SLEEP_SEC`: Hourly Flash-save interval (default: `3600ULL` — 1 hour; a `30ULL` test option is commented out).
- `DAILY_TX_INTERVAL_SEC`: Daily upload interval (default: `24 * 3600ULL` — every 24 hours; a `2 * 60ULL` test option is commented out).

### 3. Flash the Main Meter Controller
The default PlatformIO environment is `esp32-c3-devkitm-1`:

```bash
pio run -e esp32-c3-devkitm-1 -t upload
```

### 4. Flash the Diagnostic Logger (Optional)

```bash
pio run -e logger_c3 -t upload
```

Open the Serial Monitor at `115200` baud:

```bash
pio device monitor -b 115200
```

---

## 🛠️ Usage & Initial Configuration

1. **First Boot / Setup Portal:**
   - On first boot with no saved settings (or on a short press of the `BOOT` button within 2 seconds of power-on), the device starts the **`SmartMeter-Setup`** Wi-Fi AP (using `SECRET_METER_AP_PASS` from `include/secrets.h`).
   - Connect to the AP; the configuration page opens automatically via Captive Portal, or manually at `http://192.168.4.1`.
2. **Step 1 — Connection Check & Pulse Calibration:**
   - Turn on a high-power appliance (e.g., water heater or AC) and click the connection check button.
   - The controller detects two consecutive valid pulses and automatically sets the debounce interval.
3. **Step 2 — Network & Meter Details:**
   - Enter your **2.4GHz** Wi-Fi SSID & password, pulse constant (`Imp/kWh`), starting meter reading (`kWh`), meter name, and email address.
   - Upon saving, pulse counting arms immediately, the device provisions itself on ThingsBoard, and an initial telemetry packet is sent.
4. **Factory Reset:**
   - Hold the `BOOT` button (`GPIO 9`) for **3 seconds** — the LED blinks rapidly 8 times and all NVS credentials/tokens and buffered RTC records are wiped.
5. **Manual Immediate Upload:**
   - Press the button connected to `GPIO 5` to wake the meter and immediately transmit `total_kwh` and `battery_voltage` to ThingsBoard without resetting the 24-hour scheduled counter.
6. **Viewing Field Logs (with Logger attached):**
   - Press the `BOOT` button on the Logger board, connect to **`SmartEC-Logger-AP`** (using `SECRET_LOGGER_AP_PASS` from `include/secrets.h`), and open `http://192.168.4.1`.
