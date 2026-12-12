#!/bin/bash
# Picture for clients without the graphics pipeline: connects the probe three
# times against a loopback test daemon and requires a non-blank picture each time.
#
#   RemoteFX      -gfx /rfx          Surface Bits, RemoteFX codec
#   planar        -gfx               Bitmap Updates, RDP 6 planar, 32 bpp
#   interleaved   -gfx /bpp:16       Bitmap Updates, interleaved RLE, 16 bpp
#
# Serves the main display; nothing on the Mac's screens changes.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
PORT="${RDP_TEST_PORT:-33899}"
BIN="${RDP_TEST_BIN:-$ROOT/build/release/macos-rdp-daemon}"
DIR="${RDP_PROBE_DIR:-$ROOT/build/probe}"
PROBE="$DIR/rdp_probe"
LOG="${RDP_TEST_LOG:-$DIR/daemon-legacy-test.log}"
[[ -x "$PROBE" ]] || "$ROOT/tests/integration/build-probe.sh" >/dev/null

env RDP_CERT_DIR="${RDP_CERT_DIR:-$HOME/.macos-rdp}" RDP_ALLOW_NO_AUTH=1 RDP_NLA=off RDP_VIRTUAL_DISPLAY=0 RDP_SHARED_MODE=1 \
    RDP_NO_TCC_PROMPT=1 RDP_KEYBOARD_LAYOUT=keep RDP_CURSOR_SHAPES=0 RDP_UPDATE_ENABLED=0 RDP_RECONNECT_GRACE_SEC=0 \
    "$BIN" --port "$PORT" --bind 127.0.0.1 --log-level "${RDP_TEST_LOG_LEVEL:-verbose}" >"$LOG" 2>&1 &
DPID=$!
trap 'kill $DPID 2>/dev/null; wait $DPID 2>/dev/null' EXIT
for _ in $(seq 1 50); do nc -z 127.0.0.1 "$PORT" 2>/dev/null && break; sleep 0.1; done

RC=0
run() {   # run <name> <expected log text> <client args...>
    local name="$1" want="$2"; shift 2
    echo "== $name"
    local before; before=$(grep -c "legacy output ready" "$LOG")
    if ! "$PROBE" --legacy -- /v:127.0.0.1:"$PORT" /u:probe /p:probe /cert:ignore /size:1280x720 \
            -clipboard /audio-mode:2 -gfx /log-level:OFF "$@" 2>/dev/null | sed 's/^/  /'; then :; fi
    [[ ${PIPESTATUS[0]} -eq 0 ]] || { echo "FAIL: $name: probe failed"; RC=1; }
    if ! tail -n +1 "$LOG" | grep "legacy output ready" | tail -n +$((before + 1)) | grep -q "$want"; then
        echo "FAIL: $name: the daemon did not use $want"; RC=1
    fi
}
run "RemoteFX"    "RemoteFX"     /rfx
run "planar"      "(planar)"
run "interleaved" "(interleaved)" /bpp:16

# Window resize: the client asks for 1600x900, the server resizes the desktop
# with a deactivate-reactivate, and a picture of the new size must arrive.
resize() {   # resize <name> <client args...>
    local name="$1"; shift
    echo "== resize, $name"
    local before; before=$(grep -c "legacy output: desktop resized" "$LOG")
    "$PROBE" --legacy-resize -- /v:127.0.0.1:"$PORT" /u:probe /p:probe /cert:ignore /size:1280x720 \
        -clipboard /audio-mode:2 -gfx /dynamic-resolution /log-level:OFF "$@" 2>/dev/null | sed 's/^/  /'
    [[ ${PIPESTATUS[0]} -eq 0 ]] || { echo "FAIL: resize, $name: probe failed"; RC=1; }
    [[ $(grep -c "legacy output: desktop resized" "$LOG") -gt $before ]] ||
        { echo "FAIL: resize, $name: the daemon did not resize the desktop"; RC=1; }
}
resize "RemoteFX" /rfx
resize "planar"
resize "interleaved" /bpp:16

kill $DPID 2>/dev/null; wait $DPID 2>/dev/null
echo "--- daemon log: $LOG"
grep -E "legacy|\[ERROR\] \[(peer|session|legacy)\]" "$LOG" | sed 's/^/  /' | cut -c1-170 | head -20
[[ $RC -eq 0 ]] && echo "RESULT: PASS" || echo "RESULT: FAIL"
exit $RC
