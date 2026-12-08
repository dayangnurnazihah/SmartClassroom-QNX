#!/usr/bin/env python3
"""Smart Classroom UDP terminal dashboard (Python standard library only)."""

import socket
import json
from datetime import datetime


LISTEN_HOST = "0.0.0.0"
LISTEN_PORT = 5005


def yes_no(value):
    return "YES" if value else "no"


def render(state, sender):
    reading = state.get("reading", {})
    aggregate = state.get("aggregate", {})
    ipc = state.get("ipc", {})
    alerts = state.get("alerts", {})
    active_alerts = [name.replace("_", " ").upper()
                     for name, active in alerts.items() if active]
    received_at = datetime.now().astimezone().strftime("%Y-%m-%d %H:%M:%S %Z")

    print("\033[2J\033[H", end="")
    print("+================================================================+")
    print("|                 SMART CLASSROOM LIVE DASHBOARD                 |")
    print("+================================================================+")
    print(f"  Received : {received_at}")
    print(f"  QNX peer : {sender[0]}:{sender[1]}")
    print(f"  Sequence : {reading.get('sequence', '-')}")
    print()
    print("  ENVIRONMENT")
    print(f"    Temperature : {reading.get('temperature_c', '-')} C")
    print(f"    CO2         : {reading.get('co2_ppm', '-')} ppm")
    print(f"    Occupancy   : {reading.get('occupancy', '-')}")
    print(f"    Fan         : {yes_no(reading.get('fan_on'))}")
    print(f"    Alarm       : {yes_no(reading.get('alarm_on'))}")
    print(f"    Fault flags : {reading.get('fault_flags', 0)}")
    print()
    print("  ROLLING AGGREGATE")
    print(f"    Samples     : {aggregate.get('samples', 0)}")
    print(f"    Avg temp    : {aggregate.get('avg_temperature_c', 0):.2f} C")
    print(f"    Avg CO2     : {aggregate.get('avg_co2_ppm', 0):.2f} ppm")
    print()
    print("  IPC / SECURITY")
    print(f"    Last mode   : {ipc.get('last_mode', '-')}")
    print(f"    Latency     : {ipc.get('last_latency_ms', 0):.3f} ms "
          f"(max {ipc.get('max_latency_ms', 0):.3f} ms)")
    print(f"    Packets     : {ipc.get('packets_sent', 0)} sent / "
          f"{ipc.get('packets_received', 0)} received")
    print(f"    Rejections  : {ipc.get('broker_rejections', 0)} broker / "
          f"{ipc.get('integrity_rejections', 0)} integrity")
    print(f"    Fault tests : {ipc.get('injected_faults', 0)}")
    print(f"    Errors      : {ipc.get('transport_errors', 0)}")
    print()
    if active_alerts:
        print("  !!! ALERT: " + " | ".join(active_alerts))
    else:
        print("  STATUS: NORMAL")
    print("+================================================================+")
    print("  Ctrl+C to stop")


def main():
    listener = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    listener.bind((LISTEN_HOST, LISTEN_PORT))
    print(f"Listening for QNX telemetry on UDP {LISTEN_HOST}:{LISTEN_PORT} ...")
    try:
        while True:
            packet, sender = listener.recvfrom(65535)
            try:
                state = json.loads(packet.decode("utf-8"))
                if not isinstance(state, dict):
                    raise ValueError("top-level JSON value is not an object")
                render(state, sender)
            except (UnicodeDecodeError, json.JSONDecodeError, ValueError) as error:
                stamp = datetime.now().astimezone().isoformat(timespec="seconds")
                print(f"[{stamp}] Rejected packet from {sender}: {error}")
    except KeyboardInterrupt:
        print("\nDashboard stopped.")
    finally:
        listener.close()


if __name__ == "__main__":
    main()
