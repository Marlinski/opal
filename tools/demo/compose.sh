#!/bin/bash
# Stitch a demo take into one video: phone (left) and opal-tui (right), side by side on a 1920x1080
# canvas, lined up on host time, with one caption per scene (scenes.txt from demo.sh).
#
#   tools/demo/compose.sh TAKEDIR OUT.mp4 [RECEIVED_IMAGE]
#
# RECEIVED_IMAGE, if given, is shown over the PC side during the scene whose caption starts with
# "And a photo" (the file the PC received, to show it arrived).
#
# Needs ffmpeg, and Pillow for tools/tmux_rec.py render.
set -eu
TAKE=${1:?take dir}; OUT=${2:?out.mp4}; RECV=${3:-}
cd "$(dirname "$0")/../.."
PY=${PYTHON:-python3}
FONT=/usr/share/fonts/TTF/JetBrainsMonoNLNerdFontMono-Regular.ttf
FONTB=/usr/share/fonts/TTF/JetBrainsMonoNLNerdFontMono-Bold.ttf

# The phone's encoder tags its stream with a ycgco matrix that ffmpeg's scaler refuses: retag it as
# BT.709 (bitstream metadata only, no re-encoding).
[ -f "$TAKE/phone709.mp4" ] || ffmpeg -y -loglevel error -i "$TAKE/phone.mp4" -c copy \
  -bsf:v h264_metadata=matrix_coefficients=1:colour_primaries=1:transfer_characteristics=1 "$TAKE/phone709.mp4"
[ -f "$TAKE/tui.mp4" ] || $PY tools/tmux_rec.py render "$TAKE/tui.jsonl" "$TAKE/tui.mp4" --fps 30 >/dev/null
TUI0=$($PY -c "import json;print(json.load(open('$TAKE/tui.mp4.json'))['start'])")
PH0=$(cat "$TAKE/phone_start.txt")
T0=$(head -1 "$TAKE/scenes.txt" | cut -d' ' -f1)
T0=$($PY -c "print($T0 - 2.0)")                        # 2 s before the first scene
END=$(tail -1 "$TAKE/scenes.txt" | cut -d' ' -f1)
DUR=$($PY -c "print(round($END - $T0, 2))")
SS_PH=$($PY -c "print(max(0, $T0 - $PH0))")
SS_TUI=$($PY -c "print(max(0, $T0 - $TUI0))")

# when the received picture appears: 2 s after the "And a photo" scene starts, until the next scene
read -r PIP_A PIP_B < <($PY - "$TAKE/scenes.txt" "$T0" <<'PY'
import sys
l = [x.split(" ", 1) for x in open(sys.argv[1]) if x.strip()]
t0 = float(sys.argv[2])
for i, (t, c) in enumerate(l[:-1]):
    if c.startswith("And a photo"):
        print(f"{float(t) - t0 + 2:.2f} {float(l[i + 1][0]) - t0:.2f}")
        break
else:
    print("0 0")
PY
)

# captions: drawtext for each scene, from its start to the next one
FILTER=$($PY - "$TAKE/scenes.txt" "$T0" "$FONTB" <<'PY'
import sys
lines = [l.rstrip("\n").split(" ", 1) for l in open(sys.argv[1]) if l.strip()]
t0 = float(sys.argv[2]); font = sys.argv[3]
out = []
for i, (t, cap) in enumerate(lines[:-1]):
    a = float(t) - t0
    b = float(lines[i + 1][0]) - t0
    cap = cap.replace("\\", "\\\\").replace(":", "\\:").replace("'", "\u2019").replace("%", "\\%").replace(",", "\\,")
    n = i + 1 if i + 1 < len(lines) - 1 else 0
    label = (f"{n}/{len(lines) - 2}  " if n else "") + cap
    out.append(f"drawtext=fontfile={font}:text='{label}':x=40:y=34:fontsize=34:fontcolor=white:enable='between(t,{a:.2f},{b:.2f})'")
print(",".join(out))
PY
)

PIPIN=(); PIPF="[b]null[c]"
if [ -n "$RECV" ]; then
  PIPIN=(-loop 1 -i "$RECV")
  PIPF="[2:v]scale=520:-2,pad=iw+8:ih+8+40:4:44:color=0x161b22,
        drawtext=fontfile=$FONT:text='received on the PC (~/Downloads/opal)':x=10:y=12:fontsize=20:fontcolor=0x8b949e[pip];
        [b][pip]overlay=x=1920-30-overlay_w-20:y=1030-overlay_h-60:enable='between(t,$PIP_A,$PIP_B)'[c]"
fi

ffmpeg -y -loglevel error \
  -ss "$SS_PH" -i "$TAKE/phone709.mp4" \
  -ss "$SS_TUI" -i "$TAKE/tui.mp4" \
  "${PIPIN[@]}" \
  -filter_complex "
    color=c=0x0d1117:s=1920x1080:r=30:d=$DUR[bg];
    [0:v]fps=30,scale=-2:930,setpts=PTS-STARTPTS[ph];
    [1:v]fps=30,scale=1430:-2,setpts=PTS-STARTPTS[tui];
    [bg][ph]overlay=x=30:y=100:eof_action=repeat[a];
    [a][tui]overlay=x=30+416+30:y=100+(930-overlay_h)/2:eof_action=repeat[b];
    $PIPF;
    [c]drawbox=x=0:y=0:w=1920:h=96:color=0x161b22:t=fill,
       drawtext=fontfile=$FONT:text='phone + ESP32-S3':x=30+208-text_w/2:y=1072-text_h:fontsize=20:fontcolor=0x8b949e,
       drawtext=fontfile=$FONT:text='PC + 2× ESP32-C6 (opal-tui)':x=476+715-text_w/2:y=1072-text_h:fontsize=20:fontcolor=0x8b949e,
       $FILTER[v]" \
  -map "[v]" -t "$DUR" -c:v libx264 -pix_fmt yuv420p -crf 20 -preset slow -movflags +faststart "$OUT"
echo "$OUT: $(ffprobe -v error -show_entries format=duration -of csv=p=0 "$OUT") s"
