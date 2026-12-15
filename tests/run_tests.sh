#!/bin/sh
# 3dsim test suite: C++ unit binaries + headless scene tests (tests/scenes/*.json).
# Scene verdict contract: the run must exit 0, print "TTEST pass=N fail=0" (N >= 1),
# and contain no FAIL / script-error lines.
cd "$(dirname "$0")/.." || exit 1

fail=0

if ! cmake --build build -j8 > /tmp/vksim_build.log 2>&1; then
    echo "FAIL build (see /tmp/vksim_build.log)"
    exit 1
fi

for bin in dualquat_test view_proj_test anim_test collision_shape_solver_test; do
    if "./build/$bin" > "/tmp/${bin}.log" 2>&1; then
        echo "PASS $bin"
    else
        echo "FAIL $bin (see /tmp/${bin}.log)"
        fail=1
    fi
done

# scene|frames (headless: 1/60 s virtual frame @ 240 Hz physics = 4 ticks/frame)
for spec in \
    "find_probe|5" \
    "skin_probe|5" \
    "shape_probe|5" \
    "fit_probe|5" \
    "math_api|5" \
    "dynquat_check|45" \
    "force_check|245" \
    "sixdof|155" \
    "layer_check|405" \
    "trigger_check|90" \
    "vr_grab_check|40" \
    "tcap_check|120" \
    "gltf_table_check|300" \
    "collider_check|20" \
    "stuck_check|2600" \
    "sensor_ray|20" \
    "sensor_probe|400" \
    "shape_cast|20" \
    "scatter_check|10" \
    "transmission_check|5" \
    "fog_check|5" \
    "anim_raw|80" \
    "anim_gltf|80" \
    "view_check|5" \
    "button_url|5" \
    "widget_roundtrip|5" \
    "editor_check|5"
do
    name=${spec%%|*}
    frames=${spec##*|}
    log="/tmp/vksim_${name}.log"
    ./build/vksim --headless --scenes-dir tests/scenes --scene "$name" --frames "$frames" > "$log" 2>&1
    rc=$?
    if [ "$rc" -ne 0 ]; then
        echo "FAIL ${name} (exit $rc; see $log)"
        fail=1
        continue
    fi
    if grep -q "^TTEST pass=[1-9][0-9]* fail=0$" "$log" && ! grep -q "^FAIL \|^3dsim: script " "$log"; then
        echo "PASS ${name}"
    else
        echo "FAIL ${name} (verdict missing or failed; see $log)"
        fail=1
    fi
done

# The capture pair runs the real game, and adventure1 requires its modules by bare name - so this one runs against
# the game's own scenes-dir rather than tests/scenes. Its dev hook (ADVENTURE1_DEBUG_CAPTURE) takes enemy 1 down at
# frame 200 and captures it at 420; the probe asserts the schedule length (~36 s of passes plus the 10 s hold), the
# despawn, that the face bones the clip writes are handed back, and that a downed enemy never captured just stays
# where it fell, then runs off the field once the pair lets go. ~3100 frames is ~52 s of virtual time, enough for
# the schedule and the exit run to finish on their own.
log="/tmp/vksim_capture_check.log"
ADVENTURE1_DEBUG_CAPTURE=200 ./build/vksim --headless --scenes-dir assets/local/adventure1 \
    --scene capture_check --frames 3100 > "$log" 2>&1
rc=$?
if [ "$rc" -ne 0 ]; then
    echo "FAIL capture_check (exit $rc; see $log)"
    fail=1
elif grep -q "^TTEST pass=[1-9][0-9]* fail=0$" "$log" && ! grep -q "^FAIL \|^3dsim: script " "$log"; then
    echo "PASS capture_check"
else
    echo "FAIL capture_check (verdict missing or failed; see $log)"
    fail=1
fi

# graphics-required scene (windowed; needs a display)
if [ -z "$DISPLAY" ] && [ -z "$WAYLAND_DISPLAY" ]; then
    echo "SKIP tex_check (no display)"
else
    log="/tmp/vksim_tex_check.log"
    ./build/vksim --scenes-dir tests/scenes --scene tex_check --frames 12 > "$log" 2>&1
    rc=$?
    if [ "$rc" -ne 0 ]; then
        echo "FAIL tex_check (exit $rc; see $log)"
        fail=1
    elif grep -q "^TTEST pass=[1-9][0-9]* fail=0$" "$log" && ! grep -q "^FAIL \|^3dsim: script " "$log"; then
        echo "PASS tex_check"
    else
        echo "FAIL tex_check (verdict missing or failed; see $log)"
        fail=1
    fi

    # The volumetric fog passes need a real swapchain. This only checks that the scene loads, both dispatches
    # record and their targets survive a frame loop; assets/scenes/fog.json is the eyeball case.
    log="/tmp/vksim_fog.log"
    ./build/vksim --no-vr --size 320 240 --scene assets/scenes/fog.json --frames 12 > "$log" 2>&1
    rc=$?
    if [ "$rc" -ne 0 ] || grep -q "^FAIL \|^3dsim: script " "$log"; then
        echo "FAIL fog (exit $rc; see $log)"
        fail=1
    else
        echo "PASS fog"
    fi
fi

if [ "$fail" -eq 0 ]; then
    echo "ALL TESTS PASS"
else
    echo "TESTS FAILED"
fi
exit "$fail"
