#!/usr/bin/env bash
# ══════════════════════════════════════════════════════════════════════════════
#  TOKYO 80s TRV30 — FIX KEYBOARD DISCONNECT ON WAKE FROM SLEEP
#  Fixes MonsGeek / Akko USB keyboards (3151:5029) dropping after suspend
# ══════════════════════════════════════════════════════════════════════════════

set -e

echo "╔══════════════════════════════════════════════════════════════════╗"
echo "║  MONSGEEK KEYBOARD SLEEP & RESUME FIX                            ║"
echo "║  東京 80's デジタル — キーボード復帰パッチ                        ║"
echo "╚══════════════════════════════════════════════════════════════════╝"
echo ""

if [ "$EUID" -ne 0 ]; then
    echo "🔒 Root privileges required. Re-running with sudo..."
    exec sudo bash "$0" "$@"
fi

# 1. Install Udev Rule: Disable USB autosuspend, faulty remote wakeup, and grant hidraw access
echo "[1/4] Installing udev power management & hidraw rules..."
cat << 'EOF' > /etc/udev/rules.d/99-monsgeek-keyboard.rules
# MonsGeek / Akko USB Keyboard (Vendor 3151, Product 5029)
# 1. Keep USB device port powered on and disable faulty remote wakeup (usb_device only)
ACTION=="add|change", SUBSYSTEM=="usb", ENV{DEVTYPE}=="usb_device", ATTRS{idVendor}=="3151", ATTRS{idProduct}=="5029", ATTR{power/control}="on", ATTR{power/autosuspend}="-1", ATTR{power/wakeup}="disabled"

# 2. Allow user-space access to USB & hidraw nodes so LED toggles do not detach kernel usbhid
SUBSYSTEM=="usb", ATTRS{idVendor}=="3151", ATTRS{idProduct}=="5029", MODE="0666", TAG+="uaccess"
SUBSYSTEM=="hidraw", ATTRS{idVendor}=="3151", ATTRS{idProduct}=="5029", MODE="0666", TAG+="uaccess"
EOF

# 2. Install Systemd Sleep Hook: Quiesce USB port cleanly before s2idle and re-enable on wake
echo "[2/4] Installing systemd sleep & resume recovery hook..."
mkdir -p /etc/systemd/system-sleep/
cat << 'EOF' > /etc/systemd/system-sleep/monsgeek-keyboard-resume.sh
#!/bin/sh
# Safely quiesces the MonsGeek USB port before s2idle suspend (avoiding xhci_hcd -EBUSY / -16
# disconnects) and re-enables / resets it upon waking so no physical replug is needed.

STATE_FILE="/run/monsgeek-sleep-ports"

case "$1/$2" in
  pre/*)
    : > "$STATE_FILE"
    for dev in /sys/bus/usb/devices/*; do
      [ -f "$dev/idVendor" ] && [ -f "$dev/idProduct" ] || continue
      V=$(cat "$dev/idVendor" 2>/dev/null)
      P=$(cat "$dev/idProduct" 2>/dev/null)
      if [ "$V" = "3151" ] && [ "$P" = "5029" ] && [ -e "$dev/port" ]; then
        PORT_DIR=$(readlink -f "$dev/port" 2>/dev/null)
        if [ -n "$PORT_DIR" ] && [ -w "$PORT_DIR/disable" ]; then
          echo "$PORT_DIR" >> "$STATE_FILE"
          echo 1 > "$PORT_DIR/disable" 2>/dev/null || true
        fi
      fi
    done
    ;;
  post/*)
    # Wait briefly for AMD xHCI root hub to power back up before re-enabling port
    sleep 0.4
    RESTORED=0
    if [ -s "$STATE_FILE" ]; then
      while IFS= read -r PORT_DIR; do
        [ -n "$PORT_DIR" ] && [ -w "$PORT_DIR/disable" ] || continue
        echo 0 > "$PORT_DIR/disable" 2>/dev/null || true
        RESTORED=1
      done < "$STATE_FILE"
    fi
    rm -f "$STATE_FILE"
    if [ "$RESTORED" -eq 0 ] && /usr/bin/lsusb -d 3151:5029 >/dev/null 2>&1; then
      /usr/bin/usbreset 3151:5029 >/dev/null 2>&1 || true
    fi
    ;;
esac
EOF
chmod +x /etc/systemd/system-sleep/monsgeek-keyboard-resume.sh

# 3. Reload and trigger udev rules immediately
echo "[3/4] Applying udev rules to currently connected devices..."
udevadm control --reload-rules
udevadm trigger --subsystem-match=usb --subsystem-match=hidraw

# Apply live power settings to connected keyboard right now
for dev in /sys/bus/usb/devices/*; do
    if [ -f "$dev/idVendor" ] && [ -f "$dev/idProduct" ]; then
        VENDOR=$(cat "$dev/idVendor" 2>/dev/null || true)
        PRODUCT=$(cat "$dev/idProduct" 2>/dev/null || true)
        if [ "$VENDOR" = "3151" ] && [ "$PRODUCT" = "5029" ]; then
            echo "on" > "$dev/power/control" 2>/dev/null || true
            echo "-1" > "$dev/power/autosuspend" 2>/dev/null || true
            echo "disabled" > "$dev/power/wakeup" 2>/dev/null || true
            echo "  ✓ Live power settings applied to USB device at $(basename "$dev")"
        fi
    fi
done

# 4. Configure systemd-logind to suspend on lid close even when connected to an external display
echo "[4/4] Setting systemd-logind to suspend on lid close with external displays..."
mkdir -p /etc/systemd/logind.conf.d/
cat << 'EOF' > /etc/systemd/logind.conf.d/lid-docked-suspend.conf
[Login]
HandleLidSwitchDocked=suspend
EOF

echo ""
echo "╔══════════════════════════════════════════════════════════════════╗"
echo "║  ✅ SUCCESS: Keyboard and Lid Sleep Patches Installed!          ║"
echo "║  - MonsGeek keyboard won't crash or disconnect on resume.        ║"
echo "║  - Laptop will properly sleep on lid close even with monitors.   ║"
echo "║  - (Use Super+O if you ever want Clamshell / Insomnia mode)      ║"
echo "╚══════════════════════════════════════════════════════════════════╝"
