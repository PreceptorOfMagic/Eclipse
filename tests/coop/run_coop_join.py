#!/usr/bin/env python3
"""Two streams of an encoder that knows nothing about co-op, joined by coop_join.c and decoded by FFmpeg, must show
exactly what each of them shows alone. The content moves fast across every edge, which is what a plain splice breaks."""
import os
import subprocess
import sys
import tempfile

BASE = "wpp=0:pools=1:frame-threads=1:bframes=0:ref=1:repeat-headers=1:log-level=error:"
FRAMES = 20
# name, layouts, width, height, pixel format, encoder options of each stream, expected exit code
CASES = [
    ("64x64 blocks, late pictures", ("rows", "columns"), 640, 384, "yuv420p", "ctu=64:crf=24", "ctu=64:crf=34", 0),
    ("32x32 blocks, 10 bit", ("rows", "columns"), 640, 352, "yuv420p10le", "ctu=32:max-tu-size=16:rect=1:amp=1:crf=24",
     "ctu=32:max-tu-size=16:rect=1:amp=1:crf=30", 0),
    ("16x16 blocks, other filters", ("rows", "columns"), 640, 368, "yuv420p", "ctu=16:crf=24:no-deblock=1",
     "ctu=16:crf=30:deblock=2,-3", 0),
    ("a height that ends inside a block, keyframes", ("columns",), 640, 360, "yuv420p", "crf=24:keyint=7",
     "crf=30:weightp=1", 0),
    ("motion prediction from the last picture on one PC only", ("rows", "columns"), 640, 384, "yuv420p", "crf=24",
     "crf=30:no-temporal-mvp=1", 0),
    ("different block sizes", ("rows",), 640, 384, "yuv420p", "ctu=64:crf=24", "ctu=32:crf=24", 3),
]


def ffmpeg(*args):
    subprocess.run(["ffmpeg", "-v", "error", "-y", *map(str, args)], check=True)


def pictures(path, pixel_format, size):
    raw = path + ".yuv"
    ffmpeg("-i", path, "-fps_mode", "passthrough", "-pix_fmt", pixel_format, raw)
    with open(raw, "rb") as f:
        data = f.read()
    os.remove(raw)
    return [data[i:i + size] for i in range(0, len(data), size)]


def planes(picture, width, height):
    y = width * height
    return (picture[:y], width), (picture[y:y + y // 4], width // 2), (picture[y + y // 4:], width // 2)


def joined(first, second, width, height, columns):
    out = b""
    for (a, stride), (b, _) in zip(planes(first, width, height), planes(second, width, height)):
        out += b"".join(a[i:i + stride] + b[i:i + stride] for i in range(0, len(a), stride)) if columns else a + b
    return out


def run(cli, folder, case):
    name, layouts, width, height, pixel_format, first, second, expected = case
    source = "testsrc2=s=1400x1400:r=30,noise=alls=8:allf=t"
    paths = []
    for i, (options, x, y) in enumerate(((first, "sin(t*9)", "sin(t*7)"), (second, "cos(t*8)", "cos(t*10)"))):
        paths.append(os.path.join(folder, f"{i}.hevc"))
        ffmpeg("-f", "lavfi", "-i", source, "-vf", ("hflip," if i else "") +
               f"crop={width}:{height}:x='(iw-ow)/2*(1+{x})':y='(ih-oh)/2*(1+{y})'", "-frames:v", FRAMES, "-c:v",
               "libx265", "-preset", "superfast", "-tune", "zerolatency", "-pix_fmt", pixel_format, "-x265-params",
               BASE + options, paths[i])
    sample = 2 if "10" in pixel_format else 1
    size = width * height * 3 // 2 * sample
    alone = [pictures(p, pixel_format, size) for p in paths] if expected == 0 else None
    good = True
    for layout in layouts:
        out, shown = os.path.join(folder, "joined.hevc"), os.path.join(folder, "map")
        result = subprocess.run([cli, layout, *paths, out, shown, "7", "5"], capture_output=True, text=True)
        if result.returncode != expected:
            print(f"FAIL {name}, {layout}: exit {result.returncode}, {result.stdout.strip()} {result.stderr[-2000:]}")
            good = False
            continue
        if expected != 0:
            print(f"ok   {name}, {layout}: refused, {result.stdout.strip()}")
            continue
        with open(shown) as f:
            wanted = [tuple(map(int, line.split())) for line in f]
        got = pictures(out, pixel_format, 2 * size)
        wrong = sum(picture != joined(alone[0][a], alone[1][b], width * sample, height, layout == "columns")
                    for picture, (a, b) in zip(got, wanted))
        passed = wrong == 0 and len(got) == len(wanted) and len(wanted) >= FRAMES
        print(f"{'ok  ' if passed else 'FAIL'} {name}, {layout}: {len(got)} of {len(wanted)} pictures, {wrong} differ")
        good = good and passed
    return good


def main():
    encoders = subprocess.run(["ffmpeg", "-hide_banner", "-encoders"], capture_output=True, text=True).stdout
    if "libx265" not in encoders:
        print("skipped: FFmpeg has no libx265")
        return 77
    good = True
    for case in CASES:
        with tempfile.TemporaryDirectory() as folder:
            good = run(sys.argv[1], folder, case) and good
    return 0 if good else 1


if __name__ == "__main__":
    sys.exit(main())
