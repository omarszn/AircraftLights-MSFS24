# AircraftLights - Dashboard & Settings Manual

Guide to every control on the on-device web UI. Open the dashboard at `http://aircraftlights.local/` (or the board’s IP). Open **Settings** from the top-right link (`/update`).

![Dashboard overview](docs/dashboard-ui.png)

Lighting preferences (modes, timing, brightness, preview delay, update prefs) are saved to **flash (NVS)** a short moment after you change them. The green **SAVED IN FLASH** badge confirms a write.

**As seen on Reddit:** [r/MicrosoftFlightSim build post](https://www.reddit.com/r/MicrosoftFlightSim/comments/1ygvvf2/wired_up_real_nav_beacon_and_strobe_lights_behind/)

---

## Status badges (header)

| Control | What it does |
|---------|----------------|
| **Online / Offline** | Browser ↔ ESP link. **Online** means `/state` polls succeed. **Offline** means the page cannot reach the board (Wi‑Fi, power, or wrong IP). |
| **SAVED IN FLASH** | Last settings write to NVS succeeded. Briefly updates when you change controls. |
| **Version** | Firmware version currently running on the board. |
| **Settings** | Opens the Settings page (Wi‑Fi, preview delay, updates, manual `.bin` upload). |

---

## Header - updates (dashboard)

| Control | What it does |
|---------|----------------|
| **Check for updates** | Asks GitHub for the latest release **only if Local only is OFF** in Settings. Does nothing while air-gapped. |
| **What’s new** | Shows release notes for a newer version when a check finds one. |
| **Install …** | Downloads the release `.bin` from GitHub and flashes it (LEDs turn off during flash; board reboots). Blocked while **Local only** is ON. |

---

## Live LED Output Monitor

Top-down plane preview of the five channels. Glows and % labels follow the same timing as the hardware (optionally delayed - see Settings → Live preview delay).

| Label | Channel |
|-------|---------|
| **L NAV** | Left red nav (GPIO 4) |
| **R NAV** | Right green nav (GPIO 5) |
| **L STR / R STR** | Left / right white strobes (GPIO 6 / 7) |
| **BCN** | Upper fuselage red beacon (GPIO 8) |

---

## Master Cockpit Switches

### Mode

| Button | What it does |
|--------|----------------|
| **MSFS 2024 UDP Auto** | Lights follow UDP from [`msfs_lights_bridge.py`](msfs_lights_bridge.py) (`NAV` / `BCN` / `STR`). The bridge also detects the aircraft and sends `ACFT=…` so strobe timing auto-matches (Boeing / Airbus / …). **Strobe Sync & Flash Timing** is locked gray; brightness/power stay editable. |
| **Simulation / Manual** | You control NAV / BEACON / STROBES and all timing presets from the browser. UDP is ignored while this mode is active. |

### Light master toggles

| Button | What it does |
|--------|----------------|
| **NAV** | Turns both nav LEDs on/off (when their pattern is active). |
| **BEACON** | Enables/disables the red anti-collision beacon flash. |
| **STROBES** | Enables/disables left/right white strobe bursts. |

### Phase of flight presets

Quick combinations for typical exterior-light use. They set NAV / BEACON / STROBE masters (and switch to Manual if needed):

| Preset | Typical result |
|--------|----------------|
| **Taxi** | NAV + BEACON on, strobes off |
| **Takeoff** | NAV + BEACON + STROBES on |
| **Cruise** | NAV + BEACON + STROBES on |
| **Landing** | NAV + BEACON on, strobes off |
| **Night Park** | NAV on only |

| Button | What it does |
|--------|----------------|
| **ALL OFF** | Turns NAV, BEACON, and STROBES off immediately (emergency stop for the LEDs). |

---

## Strobe Sync & Flash Timing

### Sync / pattern toggles

| Button | What it does |
|--------|----------------|
| **Sync L+R** | **ON** = left and right strobes flash together. **OFF** = alternating left/right (classic GA look). |
| **Alt Beacon** | When available with certain patterns, runs the beacon in sequence with the strobe cycle instead of fully independent timing. |
| **Pulse: AUTO / MANUAL** | **AUTO** = strobe pulse width is derived from burst count and cycle time (pulse slider disabled). **MANUAL** = you set **Strobe Flash Pulse** yourself. |

### Aircraft blink library

Use the **Aircraft blink library** dropdown under Strobe Sync & Flash Timing. It loads an approximate sync / burst / timing recipe for common types (Boeing 737/777/787, Airbus A320/A350, E-Jets, CRJ, Citation, C172, CometFlash, and more). You can still fine-tune sliders after picking one.

In **MSFS 2024 UDP Auto**, the bridge detects the flown aircraft and selects the matching library entry automatically; the dropdown stays locked until you switch back to Manual.

### Timing sliders

| Control | What it does |
|---------|----------------|
| **Flashes per Burst** | How many strobe pulses in each burst (1×-10×). |
| **Strobe Cycle Speed** | How often the whole strobe sequence repeats (ms). Longer = fewer flashes per minute. |
| **Strobe Flash Pulse** | How long each individual strobe flash stays lit (ms). Editable only when **Pulse: MANUAL**. |
| **Beacon Cycle Speed** | How often the red beacon flashes (ms). |
| **Beacon Pulse Width** | How long the beacon stays lit each flash (ms). |

---

## Channel Brightness & Power Limit

Per-channel brightness (0-100%) for PWM drive. Values are scaled by the safety cap.

| Control | What it does |
|---------|----------------|
| **Left Red Nav (GPIO 4)** | Brightness of left nav LED. |
| **Right Green Nav (GPIO 5)** | Brightness of right nav LED. |
| **Left White Strobe (GPIO 6)** | Peak brightness of left strobe flashes. |
| **Right White Strobe (GPIO 7)** | Peak brightness of right strobe flashes. |
| **Top Red Beacon (GPIO 8)** | Peak brightness of beacon flashes. |
| **USB-A Current Safety Cap** | Global scale on peak current (about 30-100%). Lower this if the USB port browns out, resets, or the LEDs flicker under load. **~85% or less** is a sensible default for many PC ports. |

---

## Settings page (`/update`)

### Wi‑Fi (stored in device NVS)

| Control | What it does |
|---------|----------------|
| **Connected to / Board IP** | Shows the current Wi‑Fi SSID and the board’s LAN IP (use this IP from an Ethernet PC if `.local` fails). |
| **SSID / Password** | Home **2.4 GHz** network. Password field blank = keep the current password. |
| **Save & Reboot** | Writes credentials to NVS and reboots to join that network. OTA does **not** wipe Wi‑Fi. |
| **Forget & Setup Portal** | Clears Wi‑Fi from NVS and reboots into the **AircraftLights-Setup** hotspot (`http://4.3.2.1/`). Same idea as holding **BOOT** ~2s at reset. |

### Live preview delay

| Control | What it does |
|---------|----------------|
| **Delay (0-1000 ms)** | Holds the **browser plane preview** behind the math so it can match physical LED lag. **Default is 0** (preview tracks as tightly as possible). Raise it if the on-screen plane looks ahead of the real LEDs. |
| **Reset 0 ms** | Sets delay back to 0. |

This only affects the web preview timing - not the hardware flash schedule itself.

### Firmware updates

| Control | What it does |
|---------|----------------|
| **Local only** | **ON (default)** = air-gapped. The board never contacts GitHub for updates. **OFF** = online checks/installs are allowed. |
| **Auto-check** | When Local only is OFF, periodically checks GitHub Releases (~every 6 hours after boot). |
| **Auto-update** | When Auto-check is ON, downloads and installs a newer release automatically (on enable, on Check, and on the periodic check). The Install button stays gray and the progress bar runs. Leave **OFF** unless you want unattended upgrades. |
| **Check for updates** | Manual GitHub check (requires Local only OFF). If Auto-update is ON, a newer release is installed immediately. |
| **Update to latest / Install** | Manual download + flash when Auto-update is OFF. Disabled while Auto-update is ON or an install is in progress. |

### Manual `.bin` upload

| Control | What it does |
|---------|----------------|
| **Choose firmware .bin** | Select a binary from Arduino IDE (*Sketch → Export Compiled Binary*) or a GitHub Release asset. |
| **Upload & Flash** | Flashes over the local network (no GitHub). Works while **Local only** is ON. Keep power and Wi‑Fi stable until reboot. |

Use a matching partition scheme (e.g. **8M with SPIFFS / 3MB APP**) when building the `.bin`.

---

## MSFS bridge (sim PC)

1. Note **Board IP** under Settings → Wi‑Fi.  
2. On the Windows sim PC: `py -m pip install SimConnect`  
3. Run: `py msfs_lights_bridge.py <Board-IP>` (add `--debug` to print raw MSFS values)  
4. Select **MSFS 2024 UDP Auto** on the dashboard.  
5. Load a flight; the script waits until MSFS is ready, then syncs light switches.

Details: [README – SimConnect bridge](README.md#simconnect-bridge-msfs-2024--esp32) and [`msfs_lights_bridge.py`](msfs_lights_bridge.py).

---

## Related docs

- [README](README.md): overview and quick start  
- [Dashboard & Settings Manual](DASHBOARD_MANUAL.md): every button and slider on the config UI  
- [msfs_lights_bridge.py](msfs_lights_bridge.py): MSFS 2024 SimConnect → UDP bridge  
- [Build guide PDF](MSFS2024_Aircraft_Lighting_Build_Guide.pdf): hardware, wiring, SimConnect bridge ([view or download](MSFS2024_Aircraft_Lighting_Build_Guide.pdf))  

*Proceed at your own risk. See the README disclaimer.*
