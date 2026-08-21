# CYD Crawler (Wardrive Dungeon) 🏰⚔️

CYD Crawler converts local passive signal intelligence—specifically Wi-Fi Access Points and Bluetooth Low Energy (BLE) signals—into an interactive retro RPG dungeon crawl. As you walk, your physical steps advance floor levels while surrounding radio signals spawn encounters, traps, bosses, and lootable entities.

The system uses an **ESP32 Cheap Yellow Display (CYD)** to handle local sensing and HUD rendering, an **MPU6050** for pedometer logic, and a **Flask backend** for offloading, salted hashing, and persistent hero analytics[cite: 1, 4].

---

## ⚠️ Educational Disclaimer & Responsible Use

> **FOR EDUCATIONAL AND EXPERIMENTAL USE ONLY**
> 
> This tool is designed strictly for educational research, personal signal analysis, and recreational hardware development. It operates in a purely passive monitoring capacity. 
> 
> * **DO NOT** use this software or hardware setup to attack, disrupt, intercept, or gain unauthorized access to any network or device.
> * **DO NOT** attempt to bypass security measures or exploit vulnerabilities on networks you do not own or have explicit permission to audit.
> * Users are solely responsible for ensuring compliance with all local, state, and federal laws regarding radio spectrum monitoring and wireless research.

---

## 🔒 Privacy Architecture

To ensure passive scanning does not compromise neighbor privacy:
* **Salted HMAC-SHA256 Hashing:** SSIDs are salted and hashed upon ingest before reaching the database or dashboard UI[cite: 1].
* **In-Memory Streaming:** USB/Flask offload logs process in-memory and drop raw string representations directly[cite: 1].
* **Non-Persistent Plaintext:** Unhashed network names are never stored on disk or committed to public source control[cite: 1].

---

## 🛠 Hardware & Parts List

| Component | Description | Quantity |
| :--- | :--- | :--- |
| **ESP32 CYD Board** | Cheap Yellow Display (ESP32-2432S028R) with integrated TFT & Touch | 1 |
| **MPU6050** | 3-Axis Accelerometer & Gyroscope Module (I2C) | 1 |
| **MicroSD Card** | Formatted FAT32 for local `.jsonl` logging and state tracking | 1 |
| **Protoboard & Jumpers** | Circuit prototyping board and male-to-female jumper leads | Various |
| **Micro-USB Cable** | Data-capable cable for flashing firmware and hands-free offloading | 1 |

### Wiring Pinout (I2C Re-mapping)
The MPU6050 connects to the CYD SPI header pins re-mapped to I2C:
* **MPU6050 SDA** $\rightarrow$ `GPIO 27` (IO27 / CS)
* **MPU6050 SCL** $\rightarrow$ `GPIO 23` (IO23 / MOSI)
* **VCC / GND** $\rightarrow$ `3.3V / GND`

---

## 🚀 Repository Structure

```text
.
├── firmware/
│   ├── CYD_Crawler.ino       # ESP32 main firmware (Pedometer, Display, SD, BLE/Wi-Fi)
│   └── diagnostics/          # NimBLE & BT Controller hardware diagnostic scripts
├── server/
│   ├── app.py                # Flask Web UI, REST API, & SQLite Dungeon Engine
│   └── serial_offloader.py   # Hands-free USB COM port offloader script
└── README.md
