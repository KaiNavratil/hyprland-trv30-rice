#!/bin/bash
# ══════════════════════════════════════════════════════════════════════════════
#  TOKYO 80s TRV30 — CRASH-SAFE LOCKSCREEN DISPATCHER
#  Primary: hyprlock (CRT fisheye theme)
#  Failsafe Backup: trv30-lock (pure wl_shm + ext-session-lock-v1 + PAM)
# ══════════════════════════════════════════════════════════════════════════════

LOCK_GUARD="/tmp/trv30_lock.lock"
exec 9>"$LOCK_GUARD"
if ! flock -n 9; then
    exit 0
fi

# Never kill an already-active lockscreen (that triggers Hyprland's lockdead screen)
if pgrep -x hyprlock >/dev/null 2>&1 || pgrep -x trv30-lock >/dev/null 2>&1; then
    exit 0
fi

BACKUP_LOCK="/home/kaijnav/.config/hypr/scripts/trv30-lock"

if [ "${1:-}" = "--backup" ]; then
    "$BACKUP_LOCK" >/tmp/trv30_lock_fallback.log 2>&1
    exit $?
fi

rm -f /tmp/glitch_start

# Generate CRT scanline pattern, fullscreen overlay, and vignette mask ONCE (caches them for instant use)
if [ ! -f /tmp/scanline_fullscreen.png ] || [ ! -f /tmp/vignette.png ]; then
    magick -size 2x4 xc:transparent -fill "rgba(0,0,0,0.15)" -draw "rectangle 0,0 2,1" /tmp/scanline.png 2>/dev/null
    magick -size 1920x4 tile:/tmp/scanline.png /tmp/scanline_row.png 2>/dev/null
    magick -size 1920x1920 tile:/tmp/scanline_row.png /tmp/scanline_fullscreen.png 2>/dev/null
    magick -size 1920x1200 xc:transparent -stroke "black" -strokewidth 300 -fill none -draw "rectangle 0,0 1920,1200" /tmp/vignette.png 2>/dev/null
fi

# Render CRT background atomically; fall back to clean dark canvas if capture fails
if grim - | magick - /tmp/vignette.png -compose over -composite \
       -color-matrix "0.95 0 0 0, 0 0.65 0 0, 0 0 0.2 0, 0 0 0 1" \
       -distort Barrel "0.0 0.0 -0.15 1.15" \
       /tmp/lock_fisheye.tmp.png 2>/dev/null; then
    mv -f /tmp/lock_fisheye.tmp.png /tmp/lock_fisheye.png
else
    rm -f /tmp/lock_fisheye.tmp.png
    if [ ! -f /tmp/lock_fisheye.png ]; then
        magick -size 1920x1080 xc:"#0a0808" /tmp/lock_fisheye.png 2>/dev/null || true
    fi
fi

# Ensure session lock restoration is enabled even on unexpected crashes
hyprctl keyword misc:allow_session_lock_restore true >/dev/null 2>&1 || true

# Primary lock: hyprlock
hyprlock >/tmp/hyprlock.log 2>&1
RC=$?

# If hyprlock exited abnormally (crashed/killed while locked), immediately take over with backup locker
ATTEMPT=0
while [ "$RC" -ne 0 ] && [ "$ATTEMPT" -lt 6 ]; do
    # Exit code 2 from trv30-lock means another valid locker already owns the session lock
    if [ "$RC" -eq 2 ] && (pgrep -x hyprlock >/dev/null 2>&1 || pgrep -x trv30-lock >/dev/null 2>&1); then
        break
    fi

    echo "[$(date -Iseconds)] Primary locker exited with code $RC; engaging failsafe trv30-lock (attempt $((ATTEMPT + 1)))" >> /tmp/trv30_lock_fallback.log

    if [ -x "$BACKUP_LOCK" ]; then
        "$BACKUP_LOCK" >>/tmp/trv30_lock_fallback.log 2>&1
        RC=$?
    else
        hyprlock --no-fade-in >>/tmp/trv30_lock_fallback.log 2>&1
        RC=$?
    fi

    if [ "$RC" -eq 0 ]; then
        break
    fi
    ATTEMPT=$((ATTEMPT + 1))
    sleep 0.2
done

exit 0
