#!/bin/bash
# AVC444 (RDP_GFX_CODEC=avc444): the display test with a client that asks for
# AVC444. Every H.264 frame must be AVC444, decode without error, and the
# decoded picture must not be blank. Resizes, two monitors, HiDPI and the
# reconnect all run in this mode. Set RDP_PROBE_DUMP=file.ppm to keep the
# decoded picture (quarter size) and look at its colours.
#
# Serves the main display; nothing on the Mac's screens changes.
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
RDP_GFX_CODEC=avc444 RDP_PROBE_PRE="--expect-avc444 ${RDP_PROBE_PRE:-}" \
    RDP_PROBE_ARGS="/gfx:AVC444 ${RDP_PROBE_ARGS:-}" \
    exec "$ROOT/tests/integration/run-display-test.sh" "$@"
