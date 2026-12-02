#!/usr/bin/env bash
# ══════════════════════════════════════════════════════════════════════════════
#  TOKYO 80s TRV30 — FROZEN REGION SNIPPER
#  Captures all outputs BEFORE slurp grabs pointer focus so hover popups,
#  tooltips, and context menus remain frozen cleanly on screen while snipping.
# ══════════════════════════════════════════════════════════════════════════════

OUT_FILE="$1"
shift || true

if [ -z "$OUT_FILE" ]; then
    exit 1
fi

pkill -x slurp 2>/dev/null || true
pkill -x trv30-freeze 2>/dev/null || true

TMPDIR="/tmp/trv30-snip-$$"
mkdir -p "$TMPDIR"
FREEZE_PID=""

cleanup() {
    if [ -n "$FREEZE_PID" ]; then
        kill "$FREEZE_PID" 2>/dev/null || true
        wait "$FREEZE_PID" 2>/dev/null || true
    fi
    rm -rf "$TMPDIR"
}
trap cleanup EXIT INT TERM

MON_JSON=$(hyprctl monitors -j 2>/dev/null)
if [ -z "$MON_JSON" ]; then
    GEOM=$(slurp "$@" 2>/dev/null)
    [ -n "$GEOM" ] && grim -g "$GEOM" "$OUT_FILE"
    exit 0
fi

mapfile -t MON_LINES < <(printf '%s' "$MON_JSON" | jq -r '
  .[] | select(.disabled | not) |
  (if (.transform % 2) == 1 then (.height / .scale) else (.width / .scale) end | round) as $lw |
  (if (.transform % 2) == 1 then (.width / .scale) else (.height / .scale) end | round) as $lh |
  "\(.name)|\(.x)|\(.y)|\($lw)|\($lh)"
')

if [ "${#MON_LINES[@]}" -eq 0 ]; then
    GEOM=$(slurp "$@" 2>/dev/null)
    [ -n "$GEOM" ] && grim -g "$GEOM" "$OUT_FILE"
    exit 0
fi

# Capture every active output in parallel BEFORE opening overlay or slurp
FREEZE_ARGS=()
PIDS=()
for line in "${MON_LINES[@]}"; do
    IFS='|' read -r mname mx my mlw mlh <<< "$line"
    ppm="$TMPDIR/$mname.ppm"
    grim -o "$mname" -t ppm "$ppm" &
    PIDS+=("$!")
    FREEZE_ARGS+=("$mx,$my,$mlw,$mlh,$ppm")
done

for pid in "${PIDS[@]}"; do
    wait "$pid" || true
done

# Display frozen framebars on all monitors and wait until mapped
mkfifo "$TMPDIR/ready.fifo"
/home/kaijnav/.config/hypr/scripts/trv30-freeze "${FREEZE_ARGS[@]}" > "$TMPDIR/ready.fifo" 2>/dev/null &
FREEZE_PID=$!
read -r -t 2 _ < "$TMPDIR/ready.fifo" || true

# Run slurp over the frozen screen
GEOM=$(slurp "$@" 2>/dev/null)
if [ -z "$GEOM" ]; then
    exit 0
fi

# Parse GEOM: "X,Y WxH"
GX="${GEOM%%,*}"
REST="${GEOM#*,}"
GY="${REST%% *}"
SIZE="${REST#* }"
GW="${SIZE%%x*}"
GH="${SIZE#*x}"

if [ -z "$GW" ] || [ -z "$GH" ] || [ "$GW" -le 0 ] || [ "$GH" -le 0 ]; then
    exit 0
fi

# If selection fits within a single monitor, crop directly from its native T=0 PPM
MATCH_PPM=""
CROP_SPEC=""
for line in "${MON_LINES[@]}"; do
    IFS='|' read -r mname mx my mlw mlh <<< "$line"
    if [ "$GX" -ge "$mx" ] && [ "$GY" -ge "$my" ] && \
       [ $((GX + GW)) -le $((mx + mlw)) ] && [ $((GY + GH)) -le $((my + mlh)) ]; then
        ppm="$TMPDIR/$mname.ppm"
        if [ -f "$ppm" ]; then
            read -r pw ph < <(sed -n '2p' "$ppm")
            if [ -n "$pw" ] && [ -n "$ph" ] && [ "$mlw" -gt 0 ] && [ "$mlh" -gt 0 ]; then
                CROP_SPEC=$(awk -v gx="$GX" -v gy="$GY" -v gw="$GW" -v gh="$GH" \
                                -v mx="$mx" -v my="$my" -v lw="$mlw" -v lh="$mlh" \
                                -v pw="$pw" -v ph="$ph" '
                    BEGIN {
                        px = int((gx - mx) * pw / lw + 0.5);
                        py = int((gy - my) * ph / lh + 0.5);
                        cw = int(gw * pw / lw + 0.5);
                        ch = int(gh * ph / lh + 0.5);
                        if (cw < 1) cw = 1;
                        if (ch < 1) ch = 1;
                        if (px + cw > pw) cw = pw - px;
                        if (py + ch > ph) ch = ph - py;
                        printf "%dx%d+%d+%d", cw, ch, px, py;
                    }')
                MATCH_PPM="$ppm"
                break
            fi
        fi
    fi
done

if [ -n "$MATCH_PPM" ] && [ -n "$CROP_SPEC" ]; then
    kill "$FREEZE_PID" 2>/dev/null || true
    wait "$FREEZE_PID" 2>/dev/null || true
    FREEZE_PID=""
    magick "$MATCH_PPM" -crop "$CROP_SPEC" +repage "$OUT_FILE"
else
    # Selection spans multiple monitors: grab directly off the frozen overlays
    grim -g "$GEOM" "$OUT_FILE"
fi
