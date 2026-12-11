"""MSFS 2024 -> AircraftLights UDP bridge.

Waits until MSFS is ready, then sends NAV/BEACON/STROBE switch state
to the ESP32 over UDP (~20 Hz).

Usage:
  py -m pip install SimConnect
  py msfs_lights_bridge.py 192.168.0.101

Or set AIRCRAFTLIGHTS_IP, or edit DEFAULT_ESP_HOST below.

On the dashboard, select: MSFS 2024 UDP Auto
Board IP is shown under Settings -> Wi-Fi.
"""
import os
import socket
import sys
import time

from SimConnect import SimConnect, AircraftRequests

DEFAULT_ESP_HOST = "192.168.0.101"  # change me, or pass IP on the command line
ESP_PORT = 4210
RETRY_SEC = 2.0


def resolve_host():
    if len(sys.argv) > 1 and sys.argv[1].strip():
        return sys.argv[1].strip()
    env = os.environ.get("AIRCRAFTLIGHTS_IP", "").strip()
    if env:
        return env
    return DEFAULT_ESP_HOST


def connect_sim():
    """Retry SimConnect until MSFS 2024 is running and accepting connections."""
    attempt = 0
    while True:
        attempt += 1
        try:
            print("Waiting for MSFS 2024...", flush=True)
            sm = SimConnect()
            aq = AircraftRequests(sm, _time=0)
            _ = aq.get("LIGHT NAV")
            print("Connected to MSFS 2024.", flush=True)
            return sm, aq
        except Exception as e:
            msg = str(e).strip() or type(e).__name__
            print(f"  not ready yet ({msg}) - retry in {RETRY_SEC:.0f}s [{attempt}]", flush=True)
            time.sleep(RETRY_SEC)


def on(aq, name):
    try:
        v = aq.get(name)
        return 1 if v else 0
    except Exception:
        return 0


def main():
    host = resolve_host()
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    print(f"AircraftLights bridge -> {host}:{ESP_PORT}", flush=True)
    print("Dashboard must be on: MSFS 2024 UDP Auto", flush=True)

    sm, aq = connect_sim()
    print("Bridge running. Toggle NAV / BEACON / STROBE in the cockpit.", flush=True)

    while True:
        try:
            msg = (
                f"NAV={on(aq, 'LIGHT NAV')} "
                f"BCN={on(aq, 'LIGHT BEACON')} "
                f"STR={on(aq, 'LIGHT STROBE')}"
            )
            sock.sendto(msg.encode(), (host, ESP_PORT))
        except Exception as e:
            print(f"bridge error: {e} - reconnecting...", flush=True)
            time.sleep(RETRY_SEC)
            sm, aq = connect_sim()
            continue
        time.sleep(0.05)


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        print("\nBridge stopped.", flush=True)
