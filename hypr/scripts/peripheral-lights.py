#!/usr/bin/env python3
"""
Tokyo 80s TRV30 — Peripheral Lights Controller
Turns off & restores lighting for:
  1. Built-in ThinkPad keyboard backlight (tpacpi::kbd_backlight)
  2. External MonsGeek USB keyboard (3151:5029) via HID 0x05/0x85 on Interface 2
  3. External USB mice (0b05:1c8f ASUS ROG Harpe Mini Core, 1532:* Razer) via HID / USB sysfs
"""
import ctypes
import fcntl
import glob
import os
import subprocess
import sys
import time

STATE_DIR = "/tmp/trv30_lights_state"
MOUSE_USB_IDS = {
    ("0b05", "1c8f"),  # ASUS ROG Harpe Mini Core
}
RAZER_VID = "1532"


def ensure_state_dir():
    os.makedirs(STATE_DIR, exist_ok=True)


def set_thinkpad_kbd(turn_on: bool):
    dev = "tpacpi::kbd_backlight"
    if not os.path.exists(f"/sys/class/leds/{dev}"):
        return
    try:
        if turn_on:
            subprocess.run(["brightnessctl", "-d", dev, "-r"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        else:
            subprocess.run(["brightnessctl", "-d", dev, "-s", "set", "0"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    except Exception:
        pass


class HidDeviceInfo(ctypes.Structure):
    pass


HidDeviceInfo._fields_ = [
    ("path", ctypes.c_char_p),
    ("vendor_id", ctypes.c_ushort),
    ("product_id", ctypes.c_ushort),
    ("serial_number", ctypes.c_wchar_p),
    ("release_number", ctypes.c_ushort),
    ("manufacturer_string", ctypes.c_wchar_p),
    ("product_string", ctypes.c_wchar_p),
    ("usage_page", ctypes.c_ushort),
    ("usage", ctypes.c_ushort),
    ("interface_number", ctypes.c_int),
    ("next", ctypes.POINTER(HidDeviceInfo)),
    ("bus_type", ctypes.c_int),
]


def load_hidapi(prefer_hidraw=False):
    libs = ["/usr/lib/libhidapi-hidraw.so.0", "/usr/lib/libhidapi-libusb.so.0"]
    if not prefer_hidraw:
        libs = list(reversed(libs))
    for path in libs:
        if os.path.exists(path):
            try:
                lib = ctypes.CDLL(path)
                lib.hid_enumerate.restype = ctypes.POINTER(HidDeviceInfo)
                lib.hid_open_path.restype = ctypes.c_void_p
                return lib
            except Exception:
                continue
    return None


def find_hid_path(lib, vid: int, pid: int, iface: int = -1, usage_page: int = 0):
    head = lib.hid_enumerate(vid, pid)
    cur = head
    chosen = None
    while cur:
        d = cur.contents
        if (iface == -1 or d.interface_number == iface) and (usage_page == 0 or d.usage_page == usage_page):
            chosen = d.path
            break
        cur = d.next
    lib.hid_free_enumeration(head)
    return chosen


def control_monsgeek(turn_on: bool):
    ensure_state_dir()
    state_file = os.path.join(STATE_DIR, "monsgeek_disabled")

    attempts = 3 if turn_on else 1
    for attempt in range(attempts):
        # Prefer hidraw if permissions allow; fallback to libusb Interface 2
        for prefer_hidraw in (True, False):
            lib = load_hidapi(prefer_hidraw=prefer_hidraw)
            if not lib:
                continue
            try:
                lib.hid_init()
                path = find_hid_path(lib, 0x3151, 0x5029, iface=2)
                if not path and prefer_hidraw:
                    path = find_hid_path(lib, 0x3151, 0x5029, usage_page=0xFFFF)
                if not path:
                    lib.hid_exit()
                    continue

                dev = lib.hid_open_path(path)
                if not dev:
                    lib.hid_exit()
                    continue

                try:
                    if not turn_on:
                        # Query current LED disable flag (0x85)
                        q = (ctypes.c_ubyte * 65)()
                        q[0] = 0x00
                        q[1] = 0x85
                        q[8] = (0xFF - 0x85) & 0xFF
                        lib.hid_send_feature_report(ctypes.c_void_p(dev), q, 65)
                        resp = (ctypes.c_ubyte * 65)()
                        resp[0] = 0x00
                        rc = lib.hid_get_feature_report(ctypes.c_void_p(dev), resp, 65)
                        prev_disabled = 0
                        if rc >= 3 and resp[1] == 0x85:
                            prev_disabled = int(resp[2])
                        with open(state_file, "w") as f:
                            f.write(str(prev_disabled))

                        # Set LED disable = 1 (turn off RGB without overwriting mode/colors)
                        p = (ctypes.c_ubyte * 65)()
                        p[0] = 0x00
                        p[1] = 0x05
                        p[2] = 0x01
                        p[8] = (0xFF - ((0x05 + 0x01) & 0xFF)) & 0xFF
                        rc_set = lib.hid_send_feature_report(ctypes.c_void_p(dev), p, 65)
                        if rc_set < 0:
                            continue
                    else:
                        prev_disabled = 0
                        if os.path.exists(state_file):
                            try:
                                prev_disabled = int(open(state_file).read().strip() or "0")
                            except Exception:
                                prev_disabled = 0
                        if prev_disabled == 0:
                            p = (ctypes.c_ubyte * 65)()
                            p[0] = 0x00
                            p[1] = 0x05
                            p[2] = 0x00
                            p[8] = (0xFF - 0x05) & 0xFF
                            rc_set = lib.hid_send_feature_report(ctypes.c_void_p(dev), p, 65)
                            if rc_set < 0:
                                continue
                        if os.path.exists(state_file):
                            try:
                                os.remove(state_file)
                            except Exception:
                                pass
                    return True
                finally:
                    lib.hid_close(ctypes.c_void_p(dev))
                    lib.hid_exit()
            except Exception:
                try:
                    lib.hid_exit()
                except Exception:
                    pass
        if attempt + 1 < attempts:
            time.sleep(0.35)
    return False


def control_asus_mouse_hid(turn_on: bool):
    ensure_state_dir()
    aura_flag = os.path.join(STATE_DIR, "asus_aura_off")
    for prefer_hidraw in (True, False):
        lib = load_hidapi(prefer_hidraw=prefer_hidraw)
        if not lib:
            continue
        try:
            lib.hid_init()
            path = find_hid_path(lib, 0x0B05, 0x1C8F, iface=0)
            if not path:
                lib.hid_exit()
                continue
            dev = lib.hid_open_path(path)
            if not dev:
                lib.hid_exit()
                continue

            try:
                if not turn_on:
                    # Send RAM-only Static Black (brightness=0) across all zones without touching flash
                    for zone in (3, 0, 1, 2):
                        pkt = (ctypes.c_ubyte * 65)()
                        pkt[0] = 0x00
                        pkt[1] = 0x51
                        pkt[2] = 0x28
                        pkt[3] = zone
                        pkt[4] = 0x00
                        pkt[5] = 0x00  # Static
                        pkt[6] = 0x00  # Brightness 0
                        pkt[7] = 0x00  # R
                        pkt[8] = 0x00  # G
                        pkt[9] = 0x00  # B
                        lib.hid_write(ctypes.c_void_p(dev), pkt, 65)
                        time.sleep(0.005)
                    open(aura_flag, "w").write("1")
                else:
                    if os.path.exists(aura_flag):
                        os.remove(aura_flag)
                return True
            finally:
                lib.hid_close(ctypes.c_void_p(dev))
                lib.hid_exit()
        except Exception:
            try:
                lib.hid_exit()
            except Exception:
                pass
    return False


def is_usb_mouse(dev_dir: str) -> bool:
    try:
        vid = open(os.path.join(dev_dir, "idVendor")).read().strip().lower()
        pid = open(os.path.join(dev_dir, "idProduct")).read().strip().lower()
        if (vid, pid) in MOUSE_USB_IDS or vid == RAZER_VID:
            return True
        prod = ""
        prod_p = os.path.join(dev_dir, "product")
        if os.path.exists(prod_p):
            prod = open(prod_p).read().strip().lower()
        return "mouse" in prod
    except Exception:
        return False


def control_usb_mice_sysfs(turn_on: bool):
    ensure_state_dir()
    auth_record = os.path.join(STATE_DIR, "mouse_usb_devs")

    if not turn_on:
        toggled = []
        for dev_dir in sorted(glob.glob("/sys/bus/usb/devices/*")):
            if not os.path.isfile(os.path.join(dev_dir, "idVendor")):
                continue
            if not is_usb_mouse(dev_dir):
                continue

            # Try HID LED off first while device is still authorized
            vid = open(os.path.join(dev_dir, "idVendor")).read().strip().lower()
            pid = open(os.path.join(dev_dir, "idProduct")).read().strip().lower()
            if vid == "0b05" and pid == "1c8f":
                control_asus_mouse_hid(False)

            auth_path = os.path.join(dev_dir, "authorized")
            ctrl_path = os.path.join(dev_dir, "power", "control")
            delay_path = os.path.join(dev_dir, "power", "autosuspend_delay_ms")
            try:
                if os.access(ctrl_path, os.W_OK):
                    open(ctrl_path, "w").write("auto\n")
                if os.access(delay_path, os.W_OK):
                    open(delay_path, "w").write("0\n")
                if os.access(auth_path, os.W_OK):
                    open(auth_path, "w").write("0\n")
                    toggled.append(dev_dir)
            except Exception:
                pass

        if toggled:
            with open(auth_record, "w") as f:
                f.write("\n".join(toggled) + "\n")
    else:
        targets = []
        if os.path.exists(auth_record):
            try:
                targets = [x.strip() for x in open(auth_record).read().splitlines() if x.strip()]
                os.remove(auth_record)
            except Exception:
                targets = []

        if not targets:
            for dev_dir in sorted(glob.glob("/sys/bus/usb/devices/*")):
                if os.path.isfile(os.path.join(dev_dir, "idVendor")) and is_usb_mouse(dev_dir):
                    targets.append(dev_dir)

        reauthorized = False
        for dev_dir in targets:
            auth_path = os.path.join(dev_dir, "authorized")
            ctrl_path = os.path.join(dev_dir, "power", "control")
            try:
                if os.access(ctrl_path, os.W_OK):
                    open(ctrl_path, "w").write("on\n")
                if os.access(auth_path, os.W_OK):
                    if open(auth_path).read().strip() != "1":
                        open(auth_path, "w").write("1\n")
                        reauthorized = True
            except Exception:
                pass

        # If ASUS Aura RAM override was used without USB deauth, reset USB to reload onboard flash LED profile
        aura_flag = os.path.join(STATE_DIR, "asus_aura_off")
        if os.path.exists(aura_flag):
            try:
                os.remove(aura_flag)
                if not reauthorized:
                    subprocess.run(["usbreset", "0b05:1c8f"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            except Exception:
                pass


def main():
    if len(sys.argv) < 2 or sys.argv[1] not in ("on", "off"):
        print("Usage: peripheral-lights.py <on|off>", file=sys.stderr)
        sys.exit(1)

    ensure_state_dir()
    lock_path = os.path.join(STATE_DIR, "lock")
    off_active = os.path.join(STATE_DIR, "off_active")
    turn_on = sys.argv[1] == "on"

    with open(lock_path, "w") as lock_fp:
        fcntl.flock(lock_fp, fcntl.LOCK_EX)
        if not turn_on:
            # Prevent duplicate off invocations from overwriting saved pre-sleep state
            if os.path.exists(off_active):
                return
            with open(off_active, "w") as f:
                f.write("1\n")
        else:
            if os.path.exists(off_active):
                try:
                    os.remove(off_active)
                except Exception:
                    pass

        set_thinkpad_kbd(turn_on)
        control_monsgeek(turn_on)
        control_usb_mice_sysfs(turn_on)


if __name__ == "__main__":
    main()
