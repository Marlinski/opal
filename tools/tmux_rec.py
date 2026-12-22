#!/usr/bin/env python3
"""Record a tmux pane to a video, without filming the desktop.

    tmux_rec.py record SESSION OUT.jsonl      sample the pane (with colours) every 100 ms until Ctrl-C/SIGTERM
    tmux_rec.py render IN.jsonl OUT.mp4 [--fps 20] [--font PATH] [--size 16]

`record` stores each distinct screen with its host time (time.time()), so the video can be lined up with
another recording (the phone's) afterwards. `render` draws the screens with a monospace font and pipes
raw frames to ffmpeg (libx264). Needs Pillow and ffmpeg.
"""
import json
import re
import signal
import subprocess
import sys
import time

BG = (16, 18, 24)
FG = (208, 212, 220)
# xterm 16-colour palette, tuned a little for a dark background
BASE16 = [
    (16, 18, 24), (224, 82, 82), (98, 200, 110), (225, 190, 80), (80, 140, 230), (200, 110, 210),
    (70, 190, 200), (200, 204, 212), (110, 115, 128), (255, 120, 120), (140, 230, 150), (255, 220, 120),
    (130, 180, 255), (230, 150, 240), (120, 220, 230), (245, 246, 250),
]


def record(session, out):
    stop = []
    signal.signal(signal.SIGTERM, lambda *a: stop.append(1))
    signal.signal(signal.SIGINT, lambda *a: stop.append(1))
    last = None
    with open(out, "w") as f:
        while not stop:
            t = time.time()
            r = subprocess.run(["tmux", "capture-pane", "-e", "-p", "-t", session], capture_output=True, text=True)
            if r.returncode != 0:
                break
            if r.stdout != last:
                last = r.stdout
                f.write(json.dumps({"t": t, "screen": r.stdout}) + "\n")
                f.flush()
            time.sleep(max(0.0, 0.1 - (time.time() - t)))


def c256(n):
    if n < 16:
        return BASE16[n]
    if n < 232:
        n -= 16
        steps = [0, 95, 135, 175, 215, 255]
        return (steps[n // 36], steps[n // 6 % 6], steps[n % 6])
    v = 8 + 10 * (n - 232)
    return (v, v, v)


# glyphs no installed monospace font has, replaced by close ones
SUBST = str.maketrans({"\u25a3": "\u25a0"})

SGR = re.compile(r"\x1b\[([0-9;]*)m")


def parse(screen):
    """-> list of rows; each row a list of (char, fg, bg, bold)."""
    rows = []
    fg, bg, bold, rev = FG, None, False, False
    for line in screen.split("\n"):
        row = []
        pos = 0
        for m in SGR.finditer(line):
            for ch in line[pos:m.start()]:
                f, b = (bg or BG, fg) if rev else (fg, bg)
                row.append((ch, f, b, bold))
            pos = m.end()
            codes = [int(c) if c else 0 for c in m.group(1).split(";")] if m.group(1) else [0]
            i = 0
            while i < len(codes):
                c = codes[i]
                if c == 0:
                    fg, bg, bold, rev = FG, None, False, False
                elif c == 1:
                    bold = True
                elif c == 22:
                    bold = False
                elif c == 7:
                    rev = True
                elif c == 27:
                    rev = False
                elif 30 <= c <= 37:
                    fg = BASE16[c - 30]
                elif 90 <= c <= 97:
                    fg = BASE16[c - 90 + 8]
                elif c == 39:
                    fg = FG
                elif 40 <= c <= 47:
                    bg = BASE16[c - 40]
                elif 100 <= c <= 107:
                    bg = BASE16[c - 100 + 8]
                elif c == 49:
                    bg = None
                elif c in (38, 48) and i + 1 < len(codes):
                    if codes[i + 1] == 5 and i + 2 < len(codes):
                        col = c256(codes[i + 2])
                        i += 2
                    elif codes[i + 1] == 2 and i + 4 < len(codes):
                        col = tuple(codes[i + 2:i + 5])
                        i += 4
                    else:
                        col = FG
                    if c == 38:
                        fg = col
                    else:
                        bg = col
                i += 1
        for ch in line[pos:]:
            f, b = (bg or BG, fg) if rev else (fg, bg)
            row.append((ch, f, b, bold))
        rows.append(row)
    while rows and not rows[-1]:
        rows.pop()
    return rows


def render(inp, out, fps=20, font_path="/usr/share/fonts/TTF/JetBrainsMonoNLNerdFontMono-Regular.ttf", size=16):
    from PIL import Image, ImageDraw, ImageFont

    frames = [json.loads(l) for l in open(inp)]
    if not frames:
        sys.exit("no frames")
    reg = ImageFont.truetype(font_path, size)
    bld = ImageFont.truetype(font_path.replace("-Regular", "-Bold"), size)
    fb = ImageFont.truetype("/usr/share/fonts/noto/NotoSansMono-Regular.ttf", size)
    fbs = ImageFont.truetype("/usr/share/fonts/noto/NotoSansSymbols2-Regular.ttf", size) if __import__("os").path.exists(
        "/usr/share/fonts/noto/NotoSansSymbols2-Regular.ttf") else fb
    missing = bytes(reg.getmask("\U0010FFFD"))
    cache = {}

    def pick(c, bold):
        """Main font if it has the glyph, else Noto Sans Mono, else Noto Sans Symbols 2."""
        if c not in cache:
            f = reg
            if bytes(reg.getmask(c)) == missing:
                f = fb if bytes(fb.getmask(c)) != bytes(fb.getmask("\U0010FFFD")) else fbs
            cache[c] = f
        f = cache[c]
        return bld if (bold and f is reg) else f
    cw = round(reg.getlength("M"))
    asc, desc = reg.getmetrics()
    ch = asc + desc + 2
    cols = max(len(r) for f in frames[:5] for r in parse(f["screen"]))
    nrows = max(len(parse(f["screen"])) for f in frames[:5])
    pad = 14
    W = (cols * cw + 2 * pad + 1) // 2 * 2
    H = (nrows * ch + 2 * pad + 1) // 2 * 2
    ff = subprocess.Popen(
        ["ffmpeg", "-y", "-loglevel", "error", "-f", "rawvideo", "-pix_fmt", "rgb24", "-s", f"{W}x{H}", "-r", str(fps),
         "-i", "-", "-c:v", "libx264", "-pix_fmt", "yuv420p", "-crf", "18", "-movflags", "+faststart", out],
        stdin=subprocess.PIPE)
    t0 = frames[0]["t"]
    img = None
    n = 0
    for i, fr in enumerate(frames):
        img = Image.new("RGB", (W, H), BG)
        d = ImageDraw.Draw(img)
        for y, row in enumerate(parse(fr["screen"].translate(SUBST))):
            for x, (c, f, b, bold) in enumerate(row):
                px, py = pad + x * cw, pad + y * ch
                if b is not None:
                    d.rectangle([px, py, px + cw - 1, py + ch - 1], fill=b)
                if c != " ":
                    d.text((px, py + 1), c, font=pick(c, bold), fill=f)
        raw = img.tobytes()
        end = frames[i + 1]["t"] if i + 1 < len(frames) else fr["t"] + 2.0
        while t0 + n / fps < end:
            ff.stdin.write(raw)
            n += 1
    ff.stdin.close()
    ff.wait()
    meta = {"start": t0, "frames": n, "fps": fps, "width": W, "height": H}
    json.dump(meta, open(out + ".json", "w"))
    print(json.dumps(meta))


if __name__ == "__main__":
    a = sys.argv[1:]
    if len(a) >= 3 and a[0] == "record":
        record(a[1], a[2])
    elif len(a) >= 3 and a[0] == "render":
        kw = {}
        if "--fps" in a:
            kw["fps"] = int(a[a.index("--fps") + 1])
        if "--font" in a:
            kw["font_path"] = a[a.index("--font") + 1]
        if "--size" in a:
            kw["size"] = int(a[a.index("--size") + 1])
        render(a[1], a[2], **kw)
    else:
        sys.exit(__doc__)
