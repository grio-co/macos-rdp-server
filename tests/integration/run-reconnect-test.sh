#!/bin/bash
# Reconnection integration test: the two paths run-display-test.sh does not reach.
#
#   handover  a second connection by the same user while the first is still open
#             takes the session over (the first hands its displays over)
#   expiry    a client that never comes back: after RDP_RECONNECT_GRACE_SEC the
#             kept displays are released and the Mac's displays put back
#
#   tests/integration/run-reconnect-test.sh [--virtual]
#
# Default mode serves the main display: nothing on screen changes, and only the
# handover decision is checked (there are no displays to keep). --virtual creates
# real virtual displays and checks that they are handed over, kept, and released;
# the screen flickers, so do not run it while someone is working on the Mac.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
PORT="${RDP_TEST_PORT:-33899}"
BIN="${RDP_TEST_BIN:-$ROOT/build/release/macos-rdp-daemon}"
DIR="${RDP_PROBE_DIR:-$ROOT/build/probe}"
PROBE="$DIR/rdp_probe"
LOG="${RDP_TEST_LOG:-$DIR/daemon-reconnect-test.log}"
GRACE=3
[[ -x "$PROBE" ]] || "$ROOT/tests/integration/build-probe.sh" >/dev/null

VD=0
[[ "${1:-}" == "--virtual" ]] && VD=1

env RDP_CERT_DIR="${RDP_CERT_DIR:-$HOME/.macos-rdp}" RDP_ALLOW_NO_AUTH=1 RDP_NLA=off RDP_VIRTUAL_DISPLAY=$VD RDP_SHARED_MODE=1 \
    RDP_NO_TCC_PROMPT=1 RDP_KEYBOARD_LAYOUT="${RDP_KEYBOARD_LAYOUT:-keep}" RDP_CURSOR_SHAPES=0 RDP_UPDATE_ENABLED=0 RDP_RECONNECT_GRACE_SEC=$GRACE \
    "$BIN" --port "$PORT" --bind 127.0.0.1 --log-level "${RDP_TEST_LOG_LEVEL:-verbose}" >"$LOG" 2>&1 &
DPID=$!
APID=
trap 'kill $APID $DPID 2>/dev/null; wait 2>/dev/null' EXIT
for _ in $(seq 1 50); do nc -z 127.0.0.1 "$PORT" 2>/dev/null && break; sleep 0.1; done

ARGS=(/v:127.0.0.1:"$PORT" /u:probe /p:probe /cert:ignore /size:1280x720 -clipboard /audio-mode:2 /gfx:AVC420 /log-level:OFF)
RC=0
fail() { echo "FAIL: $1"; RC=1; }
wait_log() {   # wait_log <seconds> <pattern> [count]
    local n="${3:-1}"
    for _ in $(seq 1 $(( $1 * 10 ))); do
        [[ $(grep -cE "$2" "$LOG") -ge $n ]] && return 0
        sleep 0.1
    done
    return 1
}

# A connects and stays. B, the same user, connects while A is still there.
"$PROBE" --quick --hold-ms 30000 -- "${ARGS[@]}" >"$DIR/probe-a.out" 2>&1 &
APID=$!
wait_log 15 "session active for" 1 || fail "first connection did not become active"
"$PROBE" --quick --hold-ms 1500 -- "${ARGS[@]}" >"$DIR/probe-b.out" 2>&1
BRC=$?
[[ $BRC -eq 0 ]] || fail "second connection failed (see $DIR/probe-b.out)"
grep -q "handing 127.0.0.1's session over" "$LOG" || fail "the first session was not handed over"
wait "$APID" 2>/dev/null; APID=
grep -q "connection dropped" "$DIR/probe-a.out" || fail "the first connection was not closed"
# ... and was told why, so a real client does not reconnect and take the session back.
grep -q "error info 0x00000005" "$DIR/probe-a.out" || fail "the first connection was not told another connection replaced it"

if [[ $VD -eq 1 ]]; then
    grep -q "superseded — keeping" "$LOG" || fail "handover did not keep the displays"
    grep -q "resumes on .* kept display" "$LOG" || fail "the second session did not resume on the kept displays"
    # B is gone now and nobody comes back: the grace period must end it.
    wait_log $(( GRACE + 8 )) "did not come back in time" || fail "kept displays were not released after the grace period"
    wait_log 20 "restored the arrangement" || fail "the physical displays were not put back"
else
    grep -qE "keeping [0-9]+ display" "$LOG" && fail "displays were kept although none are virtual"
fi

kill $DPID 2>/dev/null; wait $DPID 2>/dev/null
echo "--- daemon log (reconnect lines): $LOG"
grep -E "reconnect|handing|TAKEOVER|restored the arrangement" "$LOG" | sed 's/^/  /' | head -30
[[ $RC -eq 0 ]] && echo "RESULT: PASS" || echo "RESULT: FAIL"
exit $RC
