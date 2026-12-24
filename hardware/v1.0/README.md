# ⚡ SmartEC Hardware — Rev v1.0

![PCB Revision](https://img.shields.io/badge/Hardware-v1.0-blue)
![MCU](https://img.shields.io/badge/MCU-ESP32--C3%20SuperMini-orange)
![Harvester](https://img.shields.io/badge/Energy%20Harvester-BQ25570-purple)
![EDA](https://img.shields.io/badge/CAD-EasyEDA-00A8E8)

Custom 2-layer carrier PCB for the **SmartEC** smart electricity meter.  
This board integrates **non-invasive AC current-transformer (CT) energy harvesting**, **battery management & ADC monitoring**, and **hardware RC pulse filtering** for an **ESP32-C3 SuperMini** microcontroller.

By harvesting ambient induction energy directly from a phase wire via a split-core `SCT-013-000` CT clamp into a `BQ25570` ultra-low-power boost charger, the meter can continuously top up its rechargeable storage cell while operating in Deep Sleep.

---

## 📸 Hardware Gallery

### Assembled Prototype & 3D Render

| Fully Soldered Board with SCT-013-000 CT Clamp | 3D CAD Preview |
| :---: | :---: |
| ![Soldered SmartEC PCB with CT Clamp](images/PCB_soldered.png) | ![3D PCB Render](images/PCB_render.png) |

### Manufactured Bare PCBs & 2-Layer Copper Layout

| Manufactured Bare PCBs (v1.0) | Top & Bottom Copper / Silkscreen Layout |
| :---: | :---: |
| ![Manufactured Bare PCBs](images/PCB_bare.jpg) | ![2-Layer PCB Layout](images/PCB_layout.png) |

---

## 🏗️ Hardware Architecture

```mermaid
flowchart LR
    CT["SCT-013-000 CT Clamp<br/>(100A : 50mA AC)"] --> Rect["4x 1N5817<br/>Schottky Bridge"]
    Rect --> Clamp["47µF Input Filter +<br/>2x DB107 & LED Clamp"]
    Clamp --> BQ["CJMCU-25570<br/>(TI BQ25570 Harvester)"]
    BQ <--> Bat["Li-Ion / Storage Cell<br/>+ 220µF Bulk Cap"]
    Bat --> Div["1:1 Voltage Divider<br/>(R1 / R2)"]
    Bat -->|5V Rail| ESP["ESP32-C3 SuperMini"]
    Div -->|GPIO 0 - ADC1_CH0| ESP
    Pulse["Meter Pulse Output<br/>(S0 / Optical)"] --> RC["RC Low-Pass Filter<br/>(R_FILT + 100nF)"]
    RC -->|GPIO 4 - Wakeup/IRQ| ESP
```

### Functional Stages

1. **AC Current Transformer Input (`J_CT1`):**
   - Interfaces with a non-invasive split-core **`SCT-013-000` (`100A / 50mA`)** current-output CT clamp via a 4-pin `2.54 mm` header (designed to accept a `3.5 mm` TRRS jack breakout module, utilizing `TIP` and `SLEEVE`).
2. **Low-Drop Full-Wave Schottky Bridge (`D1–D4`):**
   - Four **`1N5817`** Schottky diodes rectify the low-level AC current coming from the CT secondary winding into `VIN_DC` with minimal forward-voltage loss during light household loads.
3. **Input Smoothing & Overvoltage Clamping (`C1`, `BR1`, `BR2`, `LED1`):**
   - **`C1` (`47 µF`)** buffers the rectified DC rail (`VIN_DC`).
   - Dual **`DB107`** bridge packages (`BR1`, `BR2`) arranged in series together with a `3 mm` red indicator LED (`LED1`) act as a protective shunt/voltage clamp to prevent excessive open-circuit CT voltages under high AC loads from exceeding the harvester's maximum input rating.
4. **Ultra-Low-Power Energy Harvester (`MOD_BQ` — `CJMCU-25570` / `BQ25570`):**
   - Boost-charges the rechargeable storage cell from microwatt/milliwatt input levels using MPPT (Maximum Power Point Tracking) and protects the cell against undervoltage/overvoltage.
   - Exposes control/status pins on `MOD_BQ_CTRL` (`GND`, `V_EN`, `EN`, `V_OK`).
5. **Energy Storage, RF Burst Decoupling & Battery Sensing (`J_BAT`, `C2`, `R1`, `R2`):**
   - **`J_BAT`** connects the rechargeable storage element to the `VBAT` rail feeding the `ESP32-C3 SuperMini` (`5V` pin).
   - **`C2` (`220 µF`)** acts as a bulk reservoir capacitor to absorb peak current spikes during `ESP32-C3` Wi-Fi MQTTS transmissions (`8.5 dBm` TX cap in firmware) and prevent brownouts.
   - **`R1` & `R2`** form a `1:1` (`ratio = 2.0`) voltage divider connected to **`GPIO 0` (`ADC1_CH0`)** for battery telemetry and RF load-sag measurements.
6. **Meter Pulse Input & Hardware RC Noise Filter (`J_PULSE`, `R_FILT`, `C_FILT`):**
   - **`J_PULSE`** receives dry-contact (`S0`) or open-collector optical pulse signals from the electricity meter.
   - **`R_FILT`** and **`C_FILT` (`100 nF`)** form a hardware low-pass RC filter ahead of **`GPIO 4`**, suppressing EMI spikes and contact bounce on long wiring runs before triggering Deep Sleep wakeups.
7. **MCU Socket (`U_ESP_L` / `U_ESP_R`):**
   - Dual 8-pin `2.54 mm` female headers allow the **`ESP32-C3 SuperMini`** to be socketed for easy USB-C flashing, diagnostics, or replacement.

---

## 📐 Schematics

### Block-Level Functional Schematic
![Functional Single-Phase Smart Meter Schematic](schematics/schematic_block.png)

### PCB Production Schematic (EasyEDA Sheet P1)
![PCB Production Schematic](schematics/schematic_pcb.png)

---

## 🧾 Bill of Materials (BOM)

A machine-readable CSV version is available in [`fabrication/BOM.csv`](fabrication/BOM.csv).

| Designator | Component / Value | Package / Footprint | Qty | Purpose |
|---|---|---|:---:|---|
| `U_ESP` (`U_ESP_L/R`) | **ESP32-C3 SuperMini** + 2× 8-pin Female Headers | `2.54 mm` `2×1x8P` | 1 | Main Wi-Fi / BLE MCU & pulse counter |
| `MOD_BQ` | **CJMCU-25570** (`TI BQ25570` module) | Daughterboard headers | 1 | MPPT boost charger & energy harvester |
| `CT Clamp` | **SCT-013-000** (`100A : 50mA`, current output) + `3.5 mm` TRRS Breakout | `1x4P` `2.54 mm` (`J_CT1`) | 1 | Non-invasive AC line energy harvesting |
| `D1–D4` | **1N5817** Schottky Diode (`20V`, `1A`) | `DO-41` Through-Hole | 4 | Low-Vf full-wave AC rectifier bridge |
| `BR1, BR2` | **DB107** Bridge Rectifier IC | `DB-4` Through-Hole | 2 | Series input overvoltage clamp stage |
| `LED1` | Red LED (`3 mm`) | `LED-DIP-3MM` | 1 | Input power / clamp visual indicator |
| `C1` | **`47 µF`** Electrolytic Capacitor (`≥16V`) | Radial THT | 1 | Rectified CT input smoothing (`VIN_DC`) |
| `C2` | **`220 µF`** Electrolytic Capacitor (`10V–25V`) | Radial THT | 1 | Bulk decoupling for Wi-Fi TX current bursts |
| `C_FILT` | **`100 nF`** Ceramic Capacitor | Radial THT (`2.54 mm`) | 1 | Pulse input low-pass EMI filter |
| `R_FILT` | **`2.2 kΩ`** Resistor *(see note below)* | Axial THT `1/4W` | 1 | Series resistor for RC pulse filter (`GPIO 4`) |
| `R1, R2` | **`100 kΩ`–`1 MΩ` (`1%`)** Matched Pair *(see note below)* | Axial THT `1/4W` | 2 | `1:1` battery voltage divider (`GPIO 0` ADC) |
| `J_BAT` | `JST-PH 2.0 mm` (`B2B-PH-K-S`) or `1x2P` `2.54 mm` Header | `2-Pin` THT | 1 | Rechargeable battery / storage connection |
| `J_PULSE` | `1x2P` `2.54 mm` Pin Header | `2-Pin` THT | 1 | Meter pulse input (`S0` / optical sensor) |

> **Assembly Notes (Important):**
> - **`R_FILT` Value (`2.2 kΩ` vs `100 kΩ`):** Populate `R_FILT` with **`2.2 kΩ`** (as shown in the functional schematic), **not** `100 kΩ`. Because firmware enables the ESP32-C3 internal pull-up resistor (`~45 kΩ`) on `GPIO 4`, a `100 kΩ` series resistor would form a voltage divider that keeps `GPIO 4` above logic `LOW` when `J_PULSE` closes to `GND`. With `2.2 kΩ`, `GPIO 4` pulls cleanly down to `~0.15 V`.
> - **`R1 / R2` Divider Pair (`100 kΩ` vs `1 MΩ`):** Any matched `1:1` pair produces the `2.0` divider ratio expected by `VOLTAGE_DIVIDER_RATIO` in [`src/main_c3.cpp`](../../src/main_c3.cpp). Using **`1 MΩ + 1 MΩ`** minimizes continuous quiescent battery drain (`~2 µA` at `4.0 V`), whereas **`100 kΩ + 100 kΩ`** provides lower source impedance for the ADC (`~20 µA` drain).
> - **`GPIO 5` Routing on PCB v1.0:** On the v1.0 PCB (`schematics/schematic_pcb.png`), `ESP32-C3 GPIO 5` (`U_ESP_R` pin 1) is routed to `MOD_BQ_CTRL` pin 4 (`VBAT_OK_SIG`). If using `GPIO 5` as an external manual-upload push button (`MANUAL_TX_PIN` in firmware), leave `MOD_BQ_CTRL` pin 4 disconnected or wire the normally-open button between `GPIO 5` and `GND`.

---

## 🔌 Board Connectors & ESP32-C3 Pin Mapping

| Connector / Net | PCB Pin | Connected To | Description |
|---|---|---|---|
| `J_CT1` | Pins `1` (`TIP`), `4` (`SLEEVE`) | Schottky Bridge (`D1–D4`) | AC input from `SCT-013-000` (`100A/50mA` current-output CT, **no internal burden resistor**) |
| `J_BAT` | Pin `1` (`+`), Pin `2` (`-`) | `VBAT` / `GND` | Rechargeable battery / storage cell |
| `J_PULSE` | Pin `1` (`PULSE_RAW`), Pin `2` (`GND`) | `R_FILT` → `ESP32-C3 GPIO 4` | Meter pulse contact (`FALLING` edge wakeup) |
| `BAT_ADC` | Midpoint of `R1` & `R2` | `ESP32-C3 GPIO 0` (`ADC1_CH0`) | Battery voltage monitoring (`0.5 × VBAT`) |
| `VBAT_OK_SIG` / `WIFI_TRIG` | `MOD_BQ_CTRL` Pin 4 | `ESP32-C3 GPIO 5` | Harvester `V_OK` signal or external manual-TX button |
| `5V` / `GND` | `U_ESP_L` Pins `1`, `2` | `VBAT` / `GND` | Power supply input to `ESP32-C3 SuperMini` |

---

## 📂 Folder Contents & Manufacturing

```text
hardware/v1.0/
├── README.md                                       # Hardware documentation (this file)
├── fabrication/
│   ├── BOM.csv                                     # Bill of Materials (CSV)
│   └── Gerber_SmartECnew_2026-11-19.zip            # Production Gerber & Excellon drill files
├── images/
│   ├── PCB_bare.jpg                                # Photo of manufactured bare v1.0 PCBs
│   ├── PCB_layout.png                              # 2D top & bottom copper/silkscreen layout
│   ├── PCB_render.png                              # 3D CAD render of the board
│   └── PCB_soldered.png                            # Photo of fully soldered PCB + SCT-013-000 clamp
├── schematics/
│   ├── schematic_block.png                         # Functional single-phase block schematic
│   └── schematic_pcb.png                           # EasyEDA PCB schematic sheet (P1)
└── source/
    └── smartMeterPCB.eprj2                         # EasyEDA Pro project source file
```

### Ordering PCBs (JLCPCB / PCBWay)
1. Upload [`fabrication/Gerber_SmartECnew_2026-11-19.zip`](fabrication/Gerber_SmartECnew_2026-11-19.zip) directly to your PCB fabrication house.
2. Recommended standard parameters:
   - **Layers:** `2`
   - **Material:** `FR-4`
   - **PCB Thickness:** `1.6 mm`
   - **Copper Weight:** `1 oz`
   - **Surface Finish:** `HASL (with lead / lead-free)` or `ENIG`

### Editing the Design
Open [`source/smartMeterPCB.eprj2`](source/smartMeterPCB.eprj2) in **EasyEDA Pro** (`File → Open → EasyEDA Pro Project`) to view or modify the schematic, footprints, and PCB routing.
