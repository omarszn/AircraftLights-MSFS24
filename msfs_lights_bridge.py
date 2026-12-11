"""MSFS 2024 -> AircraftLights UDP bridge.

Waits until MSFS is ready, then sends NAV/BEACON/STROBE switch state
plus detected aircraft preset (ACFT=...) to the ESP32 over UDP (~20 Hz).

Usage:
  py -m pip install SimConnect
  py msfs_lights_bridge.py 192.168.0.101
  py msfs_lights_bridge.py 192.168.0.101 --debug

Or set AIRCRAFTLIGHTS_IP, or edit DEFAULT_ESP_HOST below.

On the dashboard, select: MSFS 2024 UDP Auto
Board IP is shown under Settings -> Wi-Fi.
"""
import argparse
import os
import socket
import time

from SimConnect import SimConnect, AircraftRequests

DEFAULT_ESP_HOST = "192.168.0.101"  # change me, or pass IP on the command line
ESP_PORT = 4210
RETRY_SEC = 2.0

# Python-SimConnect uses underscore keys (maps to SimVars with spaces).
VARS = {
    "NAV": ("LIGHT_NAV", "LIGHT_NAV_ON"),
    "BCN": ("LIGHT_BEACON", "LIGHT_BEACON_ON"),
    "STR": ("LIGHT_STROBE", "LIGHT_STROBE_ON"),
}

# Keyword -> preset name (first match wins; order matters).
ACFT_RULES = [
    ("airbus", ("airbus", "a318", "a319", "a320", "a321", "a330", "a340", "a350", "a380", "a22")),
    ("embraer", ("embraer", "e170", "e175", "e190", "e195", "ejet", "phenom")),
    ("bizjet", ("citation", "lear", "challenger", "gulfstream", "global 6", "global 7",
                "falcon", "hawker", "premier", "phenom 300", "latitude", "longitude", "bizjet")),
    ("cessna", ("cessna", "c152", "c172", "c182", "c208", "skyhawk", "skylan", "caravan",
                "piper", "diamond", "da40", "da62", "bonanza", "cirrus", "sr20", "sr22", "ga ")),
    ("boeing", ("boeing", "b737", "b747", "b757", "b767", "b777", "b787",
                "737", "747", "757", "767", "777", "787", "bbj", "max ")),
]


def parse_args():
    p = argparse.ArgumentParser(
        description="MSFS 2024 SimConnect -> AircraftLights UDP bridge"
    )
    p.add_argument(
        "ip",
        nargs="?",
        default=None,
        help="Board IP (default: AIRCRAFTLIGHTS_IP env or DEFAULT_ESP_HOST)",
    )
    p.add_argument(
        "-d",
        "--debug",
        action="store_true",
        help="Print raw MSFS light/aircraft values (on change + every 2s)",
    )
    return p.parse_args()


def resolve_host(cli_ip):
    if cli_ip and cli_ip.strip():
        return cli_ip.strip()
    env = os.environ.get("AIRCRAFTLIGHTS_IP", "").strip()
    if env:
        return env
    return DEFAULT_ESP_HOST


def connect_sim():
    """Retry SimConnect until MSFS 2024 is running and accepting connections."""
    print("Waiting for MSFS 2024...", flush=True)
    while True:
        try:
            sm = SimConnect()
            aq = AircraftRequests(sm, _time=0)
            _ = aq.get("LIGHT_NAV")
            print("Connected to MSFS 2024.", flush=True)
            return sm, aq
        except Exception:
            time.sleep(RETRY_SEC)


def read_raw(aq, name):
    try:
        return aq.get(name)
    except Exception as e:
        return f"ERR:{e}"


def as_bit(raw):
    if raw is None:
        return 0
    try:
        return 1 if float(raw) else 0
    except (TypeError, ValueError):
        return 1 if raw else 0


def as_text(raw):
    if raw is None:
        return ""
    if isinstance(raw, bytes):
        try:
            return raw.decode("utf-8", errors="ignore")
        except Exception:
            return str(raw)
    return str(raw)


def detect_aircraft(aq):
    """Map TITLE / ATC TYPE / ATC MODEL to a dashboard preset name."""
    title = as_text(read_raw(aq, "TITLE"))
    atc_type = as_text(read_raw(aq, "ATC_TYPE"))
    atc_model = as_text(read_raw(aq, "ATC_MODEL"))
    blob = f"{title} {atc_type} {atc_model}".lower()
    preset = "boeing"
    for name, keys in ACFT_RULES:
        if any(k in blob for k in keys):
            preset = name
            break
    return preset, title.strip() or atc_model.strip() or atc_type.strip() or "unknown"


def read_lights(aq, debug=False):
    """Return (bits dict, raw dict) using switch vars, falling back to *_ON."""
    bits = {}
    raw = {}
    for label, (switch_key, on_key) in VARS.items():
        v = read_raw(aq, switch_key)
        if debug:
            raw[switch_key] = v
        if v is None:
            v2 = read_raw(aq, on_key)
            if debug:
                raw[on_key] = v2
            bits[label] = as_bit(v2)
        else:
            bits[label] = as_bit(v)
    if debug:
        raw["LIGHT_ON_STATES"] = read_raw(aq, "LIGHT_ON_STATES")
        raw["LIGHT_STATES"] = read_raw(aq, "LIGHT_STATES")
    return bits, raw


def main():
    args = parse_args()
    debug = bool(args.debug)
    host = resolve_host(args.ip)
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)

    print(f"AircraftLights bridge -> {host}:{ESP_PORT}", flush=True)
    print("Dashboard must be on: MSFS 2024 UDP Auto", flush=True)
    if debug:
        print("Debug on: raw MSFS values will be printed.", flush=True)

    sm, aq = connect_sim()
    print("Bridge running. Toggle NAV / BEACON / STROBE in the cockpit.", flush=True)

    last_bits = None
    last_acft = None
    last_title = None
    last_print = 0.0
    acft = "boeing"
    title = ""
    title_check_at = 0.0

    while True:
        try:
            now = time.time()
            # Aircraft title changes rarely; poll ~2 Hz
            if (now - title_check_at) >= 0.5:
                acft, title = detect_aircraft(aq)
                title_check_at = now
                if acft != last_acft or title != last_title:
                    print(f"Aircraft: {title or 'unknown'} -> preset {acft}", flush=True)
                    last_acft = acft
                    last_title = title

            bits, raw = read_lights(aq, debug=debug)
            msg = (
                f"NAV={bits['NAV']} BCN={bits['BCN']} STR={bits['STR']} "
                f"ACFT={acft}"
            )
            sock.sendto(msg.encode(), (host, ESP_PORT))

            if debug:
                changed = bits != last_bits
                if changed or (now - last_print) >= 2.0:
                    print(
                        f"MSFS  send[{msg}]  title={title!r}  "
                        f"raw LIGHT_NAV={raw.get('LIGHT_NAV')!r} "
                        f"LIGHT_BEACON={raw.get('LIGHT_BEACON')!r} "
                        f"LIGHT_STROBE={raw.get('LIGHT_STROBE')!r}  "
                        f"ON_STATES={raw.get('LIGHT_ON_STATES')!r}",
                        flush=True,
                    )
                    last_bits = dict(bits)
                    last_print = now
        except Exception as e:
            print(f"bridge error: {e} - reconnecting...", flush=True)
            time.sleep(RETRY_SEC)
            sm, aq = connect_sim()
            last_bits = None
            last_acft = None
            last_title = None
            continue
        time.sleep(0.05)


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        print("\nBridge stopped.", flush=True)
