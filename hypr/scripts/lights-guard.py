#!/usr/bin/env python3
"""
Tokyo 80s TRV30 — Display DPMS Peripheral Lights Guard
Listens to Hyprland socket2 dpms events and turns keyboard & mouse lights off
whenever all active displays turn off (even temporarily while locked), and
immediately restores them when any display wakes up.
"""
import json
import os
import socket
import subprocess
import time

LIGHTS_SCRIPT = os.path.expanduser("~/.config/hypr/scripts/peripheral-lights.py")


def get_all_displays_off() -> bool:
    try:
        out = subprocess.check_output(["hyprctl", "monitors", "-j"], text=True, stderr=subprocess.DEVNULL)
        mons = json.loads(out)
        active = [m for m in mons if not m.get("disabled", False)]
        if not active:
            return False
        return all(not m.get("dpmsStatus", True) for m in active)
    except Exception:
        return False


def apply_lights(turn_on: bool):
    mode = "on" if turn_on else "off"
    try:
        subprocess.run(["python3", LIGHTS_SCRIPT, mode], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    except Exception:
        pass


def main():
    his = os.environ.get("HYPRLAND_INSTANCE_SIGNATURE")
    xdg = os.environ.get("XDG_RUNTIME_DIR", f"/run/user/{os.getuid()}")
    if not his:
        return

    sock_path = f"{xdg}/hypr/{his}/.socket2.sock"
    lights_are_off = False

    # Recover lights cleanly on daemon start if displays are currently active
    if not get_all_displays_off():
        apply_lights(True)

    while True:
        try:
            s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            s.settimeout(5.0)
            s.connect(sock_path)
            s_file = s.makefile("r", encoding="utf-8")

            while True:
                try:
                    line = s_file.readline()
                    if not line:
                        break
                    line = line.strip()
                    if line.startswith(("dpms>>", "monitoradded>>", "monitorremoved>>")):
                        all_off = get_all_displays_off()
                        if all_off and not lights_are_off:
                            apply_lights(False)
                            lights_are_off = True
                        elif not all_off and lights_are_off:
                            apply_lights(True)
                            lights_are_off = False
                except socket.timeout:
                    all_off = get_all_displays_off()
                    if all_off and not lights_are_off:
                        apply_lights(False)
                        lights_are_off = True
                    elif not all_off and lights_are_off:
                        apply_lights(True)
                        lights_are_off = False
        except Exception:
            time.sleep(1.0)


if __name__ == "__main__":
    main()
