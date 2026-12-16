#!/bin/sh
# All input is sent to a private Xvfb instance, never the user's display.
set -eu
work=$(mktemp -d "${TMPDIR:-/tmp}/gwm-test.XXXXXXXX")
wm=
server=
cleanup() {
    if [ -n "$wm" ]; then kill "$wm" 2>/dev/null || true; wait "$wm" 2>/dev/null || true; fi
    if [ -n "$server" ]; then kill "$server" 2>/dev/null || true; wait "$server" 2>/dev/null || true; fi
    rm -rf "$work"
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM

$CC $CFLAGS tests/regression.c -o "$work/check" $LDFLAGS
# Exercise the installed launcher and its layout with a stand-in for the hardware.
export ASUS_DIALPAD_DIR="$work/driver"
cp -R tests/dialpad "$ASUS_DIALPAD_DIR"
mkdir -p "$ASUS_DIALPAD_DIR/.env/bin"
ln -s "$(command -v python3)" "$ASUS_DIALPAD_DIR/.env/bin/python3"
# Use the same binary under test even when the parent make used -B.
"$MAKE" -o gwm install PREFIX="/test install" DESTDIR="$work" >/dev/null
export PATH="$work/test install/bin:$PATH"
export HOME="$work" TMPDIR="$work" XAUTHORITY="$work/Xauthority"
number=$((100 + $$ % 5000))
export DISPLAY=:$number
touch "$XAUTHORITY"
xauth add "$DISPLAY" . "$(od -An -N16 -tx1 /dev/urandom | tr -d ' \n')"
set -- -nolisten tcp
if [ "$(uname -s)" = Darwin ] && [ ! -d /tmp/.X11-unix ]; then
    # XQuartz cannot create a root-owned socket directory as a normal user.
    set -- -nolisten local -nolisten unix -listen tcp
    export DISPLAY=127.0.0.1:$number
fi
Xvfb ":$number" -screen 0 1280x800x24 -auth "$XAUTHORITY" -noreset "$@" &
server=$!
tries=0
until xdpyinfo >/dev/null 2>&1; do
    kill -0 "$server"
    tries=$((tries + 1))
    [ "$tries" -lt 80 ] || { echo "Xvfb failed to start" >&2; exit 1; }
    sleep 0.05
done

if ./gwm --zoom-in 2>"$work/no-wm.log"; then
    echo "Zoom command succeeded without a running GWM" >&2
    exit 1
fi
grep -q 'no running GWM' "$work/no-wm.log"

for test in focus grab zoom dialpad buttons wrap menus workspace snap drag fullscreen panel screenshot; do
    kill -0 "$server"
    ./gwm >"$work/wm.log" 2>&1 &
    wm=$!
    if ! "$work/check" "$test"; then cat "$work/wm.log" >&2; exit 1; fi
    sleep 0.1
    kill "$wm"
    wait "$wm" 2>/dev/null || true
    wm=
    if [ -s "$work/wm.log" ]; then cat "$work/wm.log" >&2; exit 1; fi
    echo "ok  $test"
done
