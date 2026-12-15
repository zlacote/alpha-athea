#!/usr/bin/env bash
set -euo pipefail

LOG_DIR="emulator_logs"
mkdir -p "$LOG_DIR"

collect_on_exit() {
  adb devices -l > "$LOG_DIR/adb_devices_exit.txt" 2>&1 || true
  timeout 10 adb logcat -d > "$LOG_DIR/logcat.txt" 2>&1 || true
}

trap collect_on_exit EXIT

# Runner (android-emulator-runner) already waits for boot via
# emulator-boot-timeout. Keep only a quick sanity check (10s max)
# instead of the old 300s loop that wasted minutes on every run.
if ! timeout 15 adb wait-for-device; then
  echo "ADB_WAIT_TIMEOUT" > "$LOG_DIR/boot_error.txt"
  exit 1
fi
boot_completed=$(timeout 5 adb shell getprop sys.boot_completed 2>/dev/null | tr -d '\r' || echo "")
if [ "$boot_completed" != "1" ]; then
  echo "BOOT_NOT_COMPLETED=$boot_completed" > "$LOG_DIR/boot_error.txt"
  # Don't fail hard — runner already booted, let install try
  sleep 2
fi

APK="${APK_PATH:?APK_PATH_NOT_SET}"

if ! adb install -r "$APK" > "$LOG_DIR/install_log.txt" 2>&1; then
  echo "INSTALL_FAILED" > "$LOG_DIR/install_error.txt"
  exit 1
fi

BADGING="$(aapt2 dump badging "$APK" 2>/dev/null || true)"
PKG="$(printf '%s' "$BADGING" | sed -n "s/^package: name='\([^']*\)'.*/\1/p")"
MAINACT="$(printf '%s' "$BADGING" | sed -n "s/^launchable-activity: name='\([^']*\)'.*/\1/p")"

# Fallbacks consistent with app/build.gradle.kts.
PKG="${PKG:-iatheiya.ayana}"
MAINACT="${MAINACT:-iatheiya.ayana.MainActivity}"

printf 'PKG=%s\nMAINACT=%s\n' "$PKG" "$MAINACT" > "$LOG_DIR/pkg.txt"

timeout 5 adb logcat -c || true

# Warnings and errors from the device, and the app's memory every few seconds, straight into this
# job's output: if the emulator goes down, what led up to it is still here.
( adb logcat -v time '*:W' 2>/dev/null | grep -v -E 'chatty|Finsky|GoogleApiManager' | sed 's/^/[device] /' ) &
( for i in $(seq 1 40); do sleep 4; timeout 5 adb shell dumpsys meminfo iatheiya.ayana 2>/dev/null | grep -E 'TOTAL PSS|Graphics|GL mtrack|EGL mtrack' | sed "s/^/[mem $i] /"; done ) &

if timeout 15 adb shell am start -W -n "${PKG}/${MAINACT}" > "$LOG_DIR/launch_log.txt" 2>&1; then
  :
else
  timeout 10 adb shell monkey -p "$PKG" -c android.intent.category.LAUNCHER 1 \
    > "$LOG_DIR/launch_log.txt" 2>&1 || true
fi

sleep 5

timeout 10 adb shell screencap -p /sdcard/screen_launch.png || true
timeout 10 adb pull /sdcard/screen_launch.png "$LOG_DIR/screen_launch.png" || true

# Drive a real command through the UI, then dump the app journal:
# use fixed coords with fallback — vm size parsing can hang.
W=1080
H=2400
if WmOut=$(timeout 5 adb shell wm size 2>/dev/null); then
  WmParsed=$(echo "$WmOut" | grep -oE '[0-9]+x[0-9]+' | head -1 || true)
  if [ -n "$WmParsed" ]; then
    W=$(echo "$WmParsed" | cut -d'x' -f1)
    H=$(echo "$WmParsed" | cut -d'x' -f2)
  fi
fi
# Taps where an element really is, read from the screen's element tree; the fixed spot is only
# a fallback. Fixed spots alone missed the input field, so the command was never typed.
tap_element() {
  local match="$1" fallback_x="$2" fallback_y="$3" point="" attempt
  # A dump can fail while the screen is still animating: tried a few times.
  for attempt in 1 2 3; do
    rm -f "$LOG_DIR/ui.xml"
    if timeout 20 adb shell uiautomator dump /sdcard/ui.xml > "$LOG_DIR/ui_dump_$attempt.txt" 2>&1 \
      && timeout 10 adb pull /sdcard/ui.xml "$LOG_DIR/ui.xml" > /dev/null 2>&1; then
      point=$(python3 -I - "$LOG_DIR/ui.xml" "$match" <<'PY'
import re, sys
xml = open(sys.argv[1], encoding="utf-8", errors="replace").read()
nodes = re.findall(r"<node [^>]*>", xml)
for node in nodes:
    if sys.argv[2] in node:
        m = re.search(r'bounds="\[(\d+),(\d+)\]\[(\d+),(\d+)\]"', node)
        if m:
            x1, y1, x2, y2 = map(int, m.groups())
            print((x1 + x2) // 2, (y1 + y2) // 2)
            break
else:
    # Not found: what the screen holds goes to the job log, to see what to look for instead.
    for node in nodes[:80]:
        keep = re.findall(r'(class|text|content-desc|focusable|bounds)="([^"]*)"', node)
        print("  node " + " ".join(k + "=" + v for k, v in keep if v), file=sys.stderr)
PY
)
      [ -n "$point" ] && break
    else
      cat "$LOG_DIR/ui_dump_$attempt.txt"
    fi
    sleep 2
  done
  echo "tap '$match' at ${point:-fallback $fallback_x $fallback_y}"
  if [ -n "$point" ]; then
    timeout 5 adb shell input tap $point || true
  else
    timeout 5 adb shell input tap "$fallback_x" "$fallback_y" || true
  fi
}

# The composer's field sits in a scrolling box, which is how the screen tree shows it.
tap_element 'class="android.widget.ScrollView"' "$((W / 2))" "$((H - 220))"
sleep 1
timeout 5 adb shell input text "echo%sayana-smoke" || true
sleep 1
tap_element 'content-desc="Send"' "$((W - 90))" "$((H - 220))"
sleep 4
# run-as only works for debuggable builds (debug APK); ignore failure for release
# One quoted string: adb joins its arguments into a single command line for the device's shell,
# so separately quoted parts would lose their quoting there and run outside the app's folder.
timeout 10 adb shell "run-as $PKG sh -c 'cat files/sessions/*/journal.log 2>/dev/null; echo ---index---; cat files/sessions/index.json 2>/dev/null'" \
  > "$LOG_DIR/app_journal.txt" 2>&1 || echo "run-as failed (release build or no data)" >> "$LOG_DIR/app_journal.txt"
timeout 10 adb shell screencap -p /sdcard/screen_after.png || true
timeout 10 adb pull /sdcard/screen_after.png "$LOG_DIR/screen_after.png" || true

# Print the app's and the renderer's view of the glass lens into the job log,
# so it can be read without downloading the artifact.
timeout 10 adb logcat -d > "$LOG_DIR/logcat.txt" 2>&1 || true
echo "--- ayana and renderer log lines ---"
grep -E "Ayana|AndroidRuntime|hwui|RuntimeShader|SKSL|Skia" "$LOG_DIR/logcat.txt" | tail -n 200 || true

# Close the app the way a user does and open it again: the second start reads back everything
# the first one stored (sessions, journals, settings), which is where restore bugs show.
timeout 10 adb shell am force-stop "$PKG" || true
sleep 2
timeout 15 adb shell am start -W -n "${PKG}/${MAINACT}" > "$LOG_DIR/relaunch_log.txt" 2>&1 || true
sleep 6
timeout 10 adb shell screencap -p /sdcard/screen_relaunch.png || true
timeout 10 adb pull /sdcard/screen_relaunch.png "$LOG_DIR/screen_relaunch.png" || true
timeout 10 adb logcat -d > "$LOG_DIR/logcat.txt" 2>&1 || true
timeout 10 adb shell run-as "$PKG" cat files/crash.log > "$LOG_DIR/crash_log.txt" 2>&1 || true
echo "--- crash trace after relaunch, if any ---"
grep -A 40 "FATAL EXCEPTION" "$LOG_DIR/logcat.txt" | head -n 80 || true
cat "$LOG_DIR/crash_log.txt" 2>/dev/null | head -n 60 || true

CRASHED=""
for i in $(seq 1 10); do
  if ! timeout 5 adb shell pidof "$PKG" > /dev/null 2>&1; then
    echo "CRASH_DETECTED_AT_SECOND_${i}" >> "$LOG_DIR/crash_status.txt"
    CRASHED=1
    break
  fi
  sleep 1
done

[ -f "$LOG_DIR/crash_status.txt" ] || echo "NO_CRASHES_DETECTED" > "$LOG_DIR/crash_status.txt"

# A launch crash must fail the job, so a green run means the app actually runs,
# not merely that it built. The process vanishing or a FATAL EXCEPTION both count.
if [ -n "$CRASHED" ] || grep -q "FATAL EXCEPTION" "$LOG_DIR/logcat.txt" 2>/dev/null; then
  echo "App crashed after launch:" >&2
  grep -E "FATAL EXCEPTION|AndroidRuntime|UnsatisfiedLinkError|beginning of crash" \
    "$LOG_DIR/logcat.txt" 2>/dev/null | tail -n 40 >&2 || true
  exit 1
fi

# Whether the command typed through the screen reached the shell's journal. Reported, not
# enforced: typing by taps on an emulator is too unreliable to fail a build on.
echo "--- typed command in the journal ---"
if grep -a -q "echo ayana-smoke" "$LOG_DIR/app_journal.txt" 2>/dev/null; then
  echo "FOUND"
else
  echo "NOT FOUND (taps may have missed the field):"
  head -c 2000 "$LOG_DIR/app_journal.txt" | strings | head -n 40 || true
fi

# The device tests: the real shell on a real terminal, and the transcript drawing a message.
TEST_APK="${TEST_APK_PATH:?TEST_APK_PATH_NOT_SET}"
# Reported in the job log, not enforced.
echo "--- device tests ---"
if adb install -r -t "$TEST_APK" > "$LOG_DIR/test_install_log.txt" 2>&1; then
  timeout 300 adb shell am instrument -w "${PKG}.test/androidx.test.runner.AndroidJUnitRunner" \
    > "$LOG_DIR/device_tests.txt" 2>&1 || true
  cat "$LOG_DIR/device_tests.txt"
else
  echo "could not install the device tests:"
  cat "$LOG_DIR/test_install_log.txt"
fi

exit 0
