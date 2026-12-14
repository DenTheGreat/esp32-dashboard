#!/bin/bash
# Every off-device test, before every flash:
#   the sim: the real firmware UI rendered on the host, its asserts, the renders (tools/sim/out/*.png) and the layout
#            sweep over every screen; again without the cover cache and with a stored brightness;
#   the host: test_gsi.py (CS2), test_dota.py (Dota 2 and the CS2/Dota routing), test_c4audio.py (the beep sync; its replay of recordings of CS2's audio, which are not in the repo, is skipped with a
#             note when they are absent: C4REC=<dir>, default ~/.local/share/esp32dash/c4rec/), test_sensors.py
#             (detection, audio, setup), test_net.py (the connection health, fake sockets), test_esp32dash.py (ports,
#             ~2.5 min).
# No hardware is touched: the host tests abort if they ever reach a real serial port, the live daemon's port, D-Bus or
# the connection-health probe target.
# Exit status: 0 only if everything passed. Ends with one line per screen and per suite.
set -u
cd "$(dirname "$0")/.."
ROOT=$PWD
LOGS=$(mktemp -d "${TMPDIR:-/tmp}/esp32dash-tests.XXXXXX")
PY=${PY:-/usr/bin/python3}  # the host tests need pyserial and jeepney; override with PY=/path/to/python
failed=()
summary=()

step() { # name, log file, command...
    local name=$1 log=$2
    shift 2
    printf '%-26s' "$name"
    local t0=$SECONDS
    if "$@" >"$log" 2>&1; then
        echo "ok ($((SECONDS - t0)) s)"
    else
        echo "FAILED ($((SECONDS - t0)) s), log: $log"
        tail -15 "$log" | sed 's/^/    /'
        failed+=("$name")
    fi
}

checks() { # a host suite's "  ok"/"  FAIL" lines
    echo "$(grep -c '^  ok ' "$1") checks, $(grep -c '^  FAIL' "$1") failed"
}

cd "$ROOT/tools/sim"
step "build sim" "$LOGS/build.log" make -j"$(nproc)" sim2 sim2_slide
# The cover-art fixture is not tracked (*.rgb565 is ignored): generate a synthetic one when it is missing.
if [ ! -f art.rgb565 ]; then
    echo "tools/sim/art.rgb565 missing: generating a synthetic cover (mkart.py)"
    "$PY" mkart.py art.rgb565 || { echo "mkart.py failed"; exit 1; }
fi
rm -f out/*.rgb565 out/*.png
step "sim + layout sweep" "$LOGS/sim.log" stdbuf -oL ./sim2
mkdir -p "$LOGS/nocache/out" && cp art.rgb565 "$LOGS/nocache/"
step "sim, no cover cache" "$LOGS/sim_nocache.log" bash -c "cd '$LOGS/nocache' && SIM_NO_CACHE=1 '$ROOT/tools/sim/sim2'"
step "sim, stored brightness" "$LOGS/sim_bright.log" env SIM_BRIGHT=30 ./sim2
# The other navigation build (CONFIG_DASH_NAV_SLIDE: sliding pages and dots, its own navigation tests);
# its renders stay in the log directory, tools/sim/out holds the default (menu) build's.
mkdir -p "$LOGS/slide/out" && cp art.rgb565 "$LOGS/slide/"
step "sim, slide navigation" "$LOGS/sim_slide.log" bash -c "cd '$LOGS/slide' && '$ROOT/tools/sim/sim2_slide'"
step "renders to PNG" "$LOGS/png.log" $PY topng.py out
step "true-size sheet" "$LOGS/truesize.log" $PY truesize.py out
cd "$ROOT"
step "host: test_gsi.py" "$LOGS/gsi.log" $PY host/test_gsi.py
step "host: test_dota.py" "$LOGS/dota.log" $PY host/test_dota.py
step "host: test_c4audio.py" "$LOGS/c4audio.log" $PY host/test_c4audio.py
step "host: test_sensors.py" "$LOGS/sensors.log" $PY host/test_sensors.py
step "host: test_net.py" "$LOGS/net.log" $PY host/test_net.py
step "host: test_esp32dash.py" "$LOGS/esp32dash.log" $PY host/test_esp32dash.py

echo
echo "screens (layout sweep):"
if grep -q " frames, " "$LOGS/sim.log"; then
    grep " frames, " "$LOGS/sim.log" | grep -v "^swipe " | sed 's/^ */  /'
else
    echo "  (no sweep summary: the sim stopped early)"
fi
echo "slide navigation build:"
if grep -q " frames, " "$LOGS/sim_slide.log"; then
    grep " frames, " "$LOGS/sim_slide.log" | grep -v "^swipe " | sed 's/^ */  /'
else
    echo "  (no sweep summary: the slide sim stopped early)"
fi
echo "sim asserts:   $(grep -cE ' ok$' "$LOGS/sim.log") test groups passed, $(ls tools/sim/out/*.png 2>/dev/null | wc -l) renders in tools/sim/out/"
echo "test_gsi:      $(checks "$LOGS/gsi.log")"
echo "test_dota:     $(checks "$LOGS/dota.log")"
echo "test_c4audio:  $(checks "$LOGS/c4audio.log")$(grep -m1 '^  skipped' "$LOGS/c4audio.log" | sed 's/^  /; replay /')"
echo "test_sensors:  $(checks "$LOGS/sensors.log")"
echo "test_net:      $(checks "$LOGS/net.log")"
echo "test_esp32dash: $(checks "$LOGS/esp32dash.log")"
echo "logs: $LOGS"
if [ ${#failed[@]} -gt 0 ]; then
    echo "FAILED: ${failed[*]}"
    exit 1
fi
echo "ALL PASSED"
