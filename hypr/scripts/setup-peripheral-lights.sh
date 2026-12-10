#!/usr/bin/env bash
# ══════════════════════════════════════════════════════════════════════════════
#  TOKYO 80s TRV30 — PERIPHERAL LIGHTS UDEV SETUP
#  Grants user access to external keyboard & mouse HID / USB power nodes so
#  their lights turn off automatically when displays enter DPMS off / lock.
# ══════════════════════════════════════════════════════════════════════════════

set -e

if [ "$EUID" -ne 0 ]; then
    echo "🔒 Root privileges required to install udev rules. Re-running with sudo..."
    exec sudo bash "$0" "$@"
fi

cat << 'EOF' > /etc/udev/rules.d/99-peripheral-lights.rules
# MonsGeek Keyboard (3151:5029) HIDRAW access for non-disruptive LED toggle
SUBSYSTEM=="hidraw", ATTRS{idVendor}=="3151", ATTRS{idProduct}=="5029", MODE="0666", TAG+="uaccess"

# ASUS ROG Harpe Mini Core (0b05:1c8f) USB + HIDRAW + sysfs power/authorized access
SUBSYSTEM=="usb", ATTRS{idVendor}=="0b05", ATTRS{idProduct}=="1c8f", MODE="0666", TAG+="uaccess"
SUBSYSTEM=="hidraw", ATTRS{idVendor}=="0b05", ATTRS{idProduct}=="1c8f", MODE="0666", TAG+="uaccess"
ACTION=="add|change", SUBSYSTEM=="usb", ATTRS{idVendor}=="0b05", ATTRS{idProduct}=="1c8f", TEST=="authorized", RUN+="/bin/chmod 0666 %S%p/authorized %S%p/power/control %S%p/power/autosuspend_delay_ms"

# Razer Mice (1532:*) fallback access
SUBSYSTEM=="usb", ATTRS{idVendor}=="1532", MODE="0666", TAG+="uaccess"
SUBSYSTEM=="hidraw", ATTRS{idVendor}=="1532", MODE="0666", TAG+="uaccess"
ACTION=="add|change", SUBSYSTEM=="usb", ATTRS{idVendor}=="1532", TEST=="authorized", RUN+="/bin/chmod 0666 %S%p/authorized %S%p/power/control %S%p/power/autosuspend_delay_ms"
EOF

udevadm control --reload-rules
udevadm trigger --subsystem-match=usb --subsystem-match=hidraw

# Apply immediately to any already-connected mouse/keyboard
for dev in /sys/bus/usb/devices/*; do
    [ -f "$dev/idVendor" ] || continue
    V=$(cat "$dev/idVendor" 2>/dev/null || true)
    P=$(cat "$dev/idProduct" 2>/dev/null || true)
    if { [ "$V" = "0b05" ] && [ "$P" = "1c8f" ]; } || [ "$V" = "1532" ]; then
        chmod 0666 "$dev/authorized" "$dev/power/control" "$dev/power/autosuspend_delay_ms" 2>/dev/null || true
    fi
done

echo "✅ Peripheral lights udev rules installed and applied!"
