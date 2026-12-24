# 🔧 SmartEC Hardware

This directory contains all PCB design sources, schematics, bills of materials, fabrication outputs (Gerbers), and hardware photos for **SmartEC**, organized by hardware revision.

## 📦 Revisions

| Revision | Status | MCU | Key Features | Documentation |
|---|---|---|---|---|
| **[v1.0](v1.0/README.md)** | Active / Manufactured | `ESP32-C3 SuperMini` | `SCT-013-000` CT energy harvesting, `BQ25570` boost charger, `1:1` battery ADC divider, hardware RC pulse filter | [View v1.0 Docs →](v1.0/README.md) |

## 📂 Structure Convention

Each hardware revision directory (`vX.Y/`) follows a standard layout:

```text
hardware/
├── README.md               # Hardware revisions index (this file)
└── v1.0/
    ├── README.md           # Full hardware architecture, BOM & assembly notes
    ├── fabrication/        # Production Gerbers (.zip) and BOM (.csv)
    ├── images/             # Bare PCB, soldered board, 3D render & copper layout images
    ├── schematics/         # Exported schematic diagrams
    └── source/             # Editable CAD project files (EasyEDA Pro .eprj2)
```
