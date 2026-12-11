# AircraftLights - MSFS 2024

ESP32-S3 exterior aircraft lighting for Microsoft Flight Simulator 2024: live SimConnect → UDP sync, on-device web dashboard, and first-boot Wi‑Fi setup.

Wall-projected **nav / strobe / beacon** LEDs behind your monitor, driven from USB power through a ULN2803A (CJMCU-2803).

**As seen on Reddit:** [Wired up real nav, beacon, and strobe lights behind the monitor](https://www.reddit.com/r/MicrosoftFlightSim/comments/1ygvvf2/wired_up_real_nav_beacon_and_strobe_lights_behind/) (`r/MicrosoftFlightSim`)

![AircraftLights on-device dashboard](docs/dashboard-ui.png)

*Live web dashboard: LED monitor, cockpit switches, strobe timing, and per-channel brightness.*

---

## Disclaimer - proceed at your own risk

This project is **educational / hobbyist** only. Building it involves soldering (including bridging ESP32 IN-OUT pads), high-power LEDs, and USB current draw. That can cause shorts, overheating, fire, or damage to your PC / USB ports / hardware.

**The author assumes no responsibility or liability** for injury, property damage, fire, hardware loss, or any other damages from using or assembling this project. By building or using it, you accept full responsibility and proceed **entirely at your own risk**.

Full wording: [`MSFS2024_Aircraft_Lighting_Build_Guide.pdf`](MSFS2024_Aircraft_Lighting_Build_Guide.pdf).

License: MIT (software provided **AS IS**, without warranty).

---

## What’s in this repo

| Path | Role |
|------|------|
| `AircraftLights.ino` | ESP32-S3 firmware (PWM lights, captive Wi‑Fi portal, web UI, OTA) |
| [`msfs_lights_bridge.py`](msfs_lights_bridge.py) | MSFS 2024 SimConnect → UDP bridge (runs on the sim PC) |
| [`DASHBOARD_MANUAL.md`](DASHBOARD_MANUAL.md) | Dashboard & Settings control reference (every button / slider) |
| [`docs/dashboard-ui.png`](docs/dashboard-ui.png) | Screenshot of the on-device dashboard |
| [`MSFS2024_Aircraft_Lighting_Build_Guide.pdf`](MSFS2024_Aircraft_Lighting_Build_Guide.pdf) | Full hardware build guide ([view or download](MSFS2024_Aircraft_Lighting_Build_Guide.pdf)) |
| `.github/workflows/firmware-ota.yml` | CI build to GitHub Release for over-the-air updates |

---

## Quick start (software)

1. **Flash** `AircraftLights.ino` with Arduino IDE  
   - Board: **ESP32S3 Dev Module** (USB CDC On Boot as needed)  
   - Use the **COM** USB-C port on the YD-ESP32-S3  
2. On first boot (or hold **BOOT** ~2s at reset), join Wi‑Fi **`AircraftLights-Setup`** (open)  
3. Open **`http://4.3.2.1/`**, scan, save your **2.4 GHz** home network  
4. Dashboard: **`http://aircraftlights.local/`** (or the IP shown after connect)  
5. On the sim PC: run [`msfs_lights_bridge.py`](msfs_lights_bridge.py) (see below), set dashboard to **MSFS 2024 UDP Auto** (UDP **4210**)

Wi-Fi credentials are stored in NVS via the setup portal (**not** hardcoded in the sketch).

**UI help:** see **[Dashboard & Settings Manual](DASHBOARD_MANUAL.md)** for what each control does.

---

## Hardware summary (from the build guide)

**Stack:** YD-ESP32-S3 → 44-pin breakout → CJMCU-2803 (ULN2803A) → 5× 3W star LEDs + 2W series resistors + 1000 µF bulk cap on 5Vin/GND.

**Common-anode:** all LED `+` on the +5V bus (USB via bridged IN-OUT). Each LED `-` → resistor → ULN output. ESP32 GPIOs drive ULN inputs (active-low sink).

| Light | GPIO | ULN | Resistor |
|-------|------|-----|----------|
| Left red nav | 4 | 4B→4C | 6.8 Ω 2W |
| Right green nav | 5 | 2B→2C | 4.7 Ω 2W |
| Left white strobe | 6 | 1B→1C | 4.7 Ω 2W |
| Right white strobe | 7 | 3B→3C | 4.7 Ω 2W |
| Top red beacon | 8 | 5B→5C | 6.8 Ω 2W |

**Critical checks before power:**

- Cap polarity: stripe = **GND**  
- Shared GND: ESP32 ↔ ULN ↔ cap  
- After bridging **IN-OUT**, never also feed external 5V into 5Vin  
- Keep the **USB current safety cap** ≤ ~85% (lower if ports brown out)

Assembly steps, silkscreen offsets, and troubleshooting → **PDF**.

---

## Firmware features

- Manual simulation + **MSFS UDP Auto** (nav / beacon / strobe)  
- Flight-phase presets and an aircraft blink-rate library (dropdown) 
- Brightness per channel + USB current safety slider  
- Adjustable live-preview delay (default **0 ms**) in Settings  
- Captive setup portal + **ArduinoOTA** / web `/update` + optional **GitHub Releases** OTA (`GH_OWNER` / `GH_REPO` in the sketch)  
- **Local only** update mode by default (air-gapped until you opt in)

---

## SimConnect bridge (MSFS 2024 → ESP32)

The ESP does **not** talk to MSFS directly. A small Python script on the **sim PC** reads cockpit light switches via SimConnect and sends UDP to the board.

**Packet format** (port **4210**): `NAV=0|1 BCN=0|1 STR=0|1 ACFT=<library-id>`

Library ids include type-specific entries (`b737`, `a320`, `e170`, `c172`, …) plus family fallbacks (`boeing`, `airbus`, …). The bridge maps MSFS `TITLE` / ATC type/model to the closest id. In **MSFS 2024 UDP Auto**, the dashboard locks strobe timing to that entry (brightness/power stay editable). Manual mode uses the same library via the **Aircraft blink library** dropdown.

### Requirements

- ESP and PC on the **same LAN** (PC may be Ethernet; ESP on 2.4 GHz Wi‑Fi is fine)
- Board IP from **Settings → Wi‑Fi → Board IP** (prefer IP over `.local` on Windows)
- Dashboard mode: **MSFS 2024 UDP Auto** (Manual mode ignores UDP)

### Install & run (Windows)

```powershell
py -m pip install SimConnect
py msfs_lights_bridge.py 192.168.0.101
```

Replace `192.168.0.101` with your Board IP. You can also set `AIRCRAFTLIGHTS_IP` or edit `DEFAULT_ESP_HOST` in the script.

Optional **debug** (prints raw SimConnect values on change + every 2s):

```powershell
py msfs_lights_bridge.py 192.168.0.101 --debug
```

The bridge prints **Waiting for MSFS 2024...** once until the sim is ready, then **Connected** / **Bridge running**. Start the script anytime; load into a flight when ready. Ctrl+C stops it.

If MSFS quits, the script waits and reconnects automatically.

Hardware / wiring detail: [build guide PDF](MSFS2024_Aircraft_Lighting_Build_Guide.pdf) (section 6).

---

## Docs

- **This README**: overview and safe quick path  
- **[msfs_lights_bridge.py](msfs_lights_bridge.py)**: SimConnect UDP bridge for MSFS 2024  
- **[Dashboard & Settings Manual](DASHBOARD_MANUAL.md)**: description of every button and slider  
- **[Build guide PDF](MSFS2024_Aircraft_Lighting_Build_Guide.pdf)**: BOM, wiring, assembly, bridge notes ([view or download](MSFS2024_Aircraft_Lighting_Build_Guide.pdf))  
- **[Reddit](https://www.reddit.com/r/MicrosoftFlightSim/comments/1ygvvf2/wired_up_real_nav_beacon_and_strobe_lights_behind/)**: as seen on `r/MicrosoftFlightSim`  

*Proceed at your own risk.*
