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
USB_DEVICES_DIR = "/sys/bus/usb/devices"
TRACKED_USB_IDS = {("3151", "5029"), ("0b05", "1c8f")}
RAZER_VID = "1532"


def get_connected_peripherals() -> frozenset:
    """Return active tracked USB device identities (vid, pid, busnum, devnum)."""
    found = set()
    try:
        for name in os.listdir(USB_DEVICES_DIR):
            dev_dir = os.path.join(USB_DEVICES_DIR, name)
            vid_p = os.path.join(dev_dir, "idVendor")
            if not os.path.isfile(vid_p):
                continue
            try:
                vid = open(vid_p).read().strip().lower()
                pid = open(os.path.join(dev_dir, "idProduct")).read().strip().lower()
                if (vid, pid) not in TRACKED_USB_IDS and vid != RAZER_VID:
                    continue
                busnum = open(os.path.join(dev_dir, "busnum")).read().strip()
                devnum = open(os.path.join(dev_dir, "devnum")).read().strip()
                found.add((vid, pid, busnum, devnum))
            except Exception:
                continue
    except Exception:
        pass
    return frozenset(found)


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
    known_devs = get_connected_peripherals()

    # Recover lights cleanly on daemon start if displays are currently active
    if not get_all_displays_off():
        apply_lights(True)

    def sync_lights():
        nonlocal lights_are_off, known_devs
        all_off = get_all_displays_off()
        current_devs = get_connected_peripherals()
        new_devs = current_devs - known_devs
        known_devs = current_devs

        if all_off and not lights_are_off:
            apply_lights(False)
            lights_are_off = True
        elif not all_off and lights_are_off:
            apply_lights(True)
            lights_are_off = False
        elif not all_off and new_devs:
            # Wait briefly for newly attached / re-enumerated USB HID interfaces to bind
            time.sleep(0.45)
            if not get_all_displays_off():
                apply_lights(True)
                lights_are_off = False

    while True:
        try:
            s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            s.settimeout(2.0)
            s.connect(sock_path)
            s_file = s.makefile("r", encoding="utf-8")

            while True:
                try:
                    line = s_file.readline()
                    if not line:
                        break
                    line = line.strip()
                    if line.startswith(("dpms>>", "monitoradded>>", "monitorremoved>>")):
                        sync_lights()
                except socket.timeout:
                    sync_lights()
        except Exception:
            time.sleep(1.0)


if __name__ == "__main__":
    main()
