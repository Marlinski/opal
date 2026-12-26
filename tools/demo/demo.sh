#!/bin/bash
# OPAL demo: one phone (ESP32-S3 on USB-C, OPAL Tester app) and two ESP32-C6 on this computer (opal, recorded when it was opal-tui).
# Records the phone screen (scrcpy: the ROM's own `screenrecord` crashes on the OnePlus 9 Pro) and the TUI (tools/tmux_rec.py), and writes scenes.txt
# (host time + caption) for tools/demo/compose.sh.
#
#   OPAL_ADB=IP:PORT OPAL_A=/dev/serial/by-id/...C6-A OPAL_B=/dev/serial/by-id/...C6-B tools/demo/demo.sh OUTDIR
#
# Before:
#   - the boards run firmware/opal_node (preset s3 / c6); tools/opal is built (cargo build --release);
#   - the phone runs the OPAL Tester app, connected to its node, chat empty (force-stop, open, Connect);
#     its display name and status are set (Node tab);
#   - the picture the phone sends is in the app's private storage (the shell cannot grant it a media URI):
#       adb push docs/demo/from-phone.jpg /data/local/tmp/hello-pc.jpg
#       adb shell run-as dev.opal.tester mkdir -p files/demo
#       adb shell run-as dev.opal.tester cp /data/local/tmp/hello-pc.jpg files/demo/hello-pc.jpg
#   - scrcpy, tmux, ffmpeg and Pillow are installed; the TUI is not running.
# Then: tools/demo/compose.sh OUTDIR OUT.mp4 ~/Downloads/opal/photo-<n>.jpg
set -u
OUT=${1:?outdir}; mkdir -p "$OUT"
cd "$(dirname "$0")/../.."
PH=tools/demo/phone.sh
PY=${PYTHON:-python3}
TUI=tools/opal/target/release/opal
adbp() { adb -s "$OPAL_ADB" "$@"; }
scene() { echo "$(date +%s.%N) $*" >> "$OUT/scenes.txt"; echo "== $*"; }
tui() { tmux send-keys -t opal "$@"; }
say() { tui "$1" Enter; }   # type a line in the TUI

: > "$OUT/scenes.txt"
tmux kill-session -t opal 2>/dev/null
tmux new-session -d -s opal -x 180 -y 46 "$TUI $OPAL_A=PC-Alice $OPAL_B=PC-Bob"
sleep 6
# Bob leaves first, and everyone forgets him (lost after 10 Imax + 1 s = 11 s)
tui Tab; say "/radio off"; tui Tab
$PH tap Neighbours; sleep 13

# --- recording
$PY tools/tmux_rec.py record opal "$OUT/tui.jsonl" & REC=$!
scrcpy -s "$OPAL_ADB" --no-window --no-audio --no-control --video-bit-rate=12M --max-fps=30 \
  --record="$OUT/phone.mp4" > "$OUT/scrcpy.log" 2>&1 & SR=$!
# scrcpy buffers its log when it is not a terminal: wait for the first bytes of the video instead
until [ -s "$OUT/phone.mp4" ]; do sleep 0.02; done
echo "$(date +%s.%N)" > "$OUT/phone_start.txt"
sleep 3

scene "Discovery: PC-Bob switches its radio on, and everyone sees it at once"
tui Tab; say "/radio on"; tui Tab
sleep 5

scene "Group chat: one frame reaches every neighbour, no connection set up"
say "Hello everyone in range!"
sleep 1; $PH tap Chat; sleep 1; $PH tap "Everyone (group)"; sleep 0.7
$PH tap "Message everyone in range"; $PH type "Hi from the phone"; $PH tap Send
sleep 4

scene "Encrypted unicast: zero handshake, the key is derived from the beacons"
$PH tap PC-Alice; sleep 1
$PH tap "Encrypted message"; $PH type "Only Alice can read this one"; $PH tap Send
sleep 2
tui Down; sleep 0.5
say "Got it. Encrypted, acked in a few ms"
sleep 4

scene "Ping: round trip phone -> S3 -> air -> C6 -> PC, and back"
$PH key KEYCODE_BACK; sleep 0.5
$PH tap Neighbours; sleep 1; $PH tap "Ping ×10"; sleep 5

scene "A photo from the PC to the phone (32 KB, 27 frames)"
$PH tap Chat; sleep 1
say "/file docs/demo/opal-postcard.jpg"
sleep 5

scene "And a photo from the phone to the PC"
adbp shell am start -a android.intent.action.SEND -t image/jpeg \
  --eu android.intent.extra.STREAM file:///data/data/dev.opal.tester/files/demo/hello-pc.jpg \
  -n dev.opal.tester/.ui.MainActivity >/dev/null
sleep 5

scene "PC-Bob goes out of range: declared lost after 11 s of silence (10 Imax + 1 s)"
tui Tab; say "/radio off"; tui Tab
$PH tap Neighbours
sleep 14

scene "OPAL v1 · ESP32-S3 + 2× ESP32-C6 · github.com/Marlinski/opal"
sleep 4
echo "$(date +%s.%N) end" >> "$OUT/scenes.txt"

kill -TERM $SR; wait $SR   # SIGINT is ignored by background jobs of a script
kill -TERM $REC; wait $REC 2>/dev/null
echo "done: $OUT"
