"""Camera focus helper for the camera-focus bench branch (not for flight): reads the photos the flatsat streams over RTT every
2 s, saves each to logs/focus/, keeps logs/focus/latest.jpg current, and prints a sharpness score (variance of the
Laplacian on a 400-pixel-wide greyscale copy: higher is sharper; only compare scores taken of the same scene).

    .venv/bin/python PVDXosV2/scripts/focus_view.py [--serial 801051011]
    open PVDXosV2/logs/focus/view.html     # the latest photo, reloaded every second

The only session on the flatsat's probe while it runs. Ctrl+C to stop."""
import argparse, datetime, os, re, struct, subprocess, sys, tempfile, time

import pylink

ROOT = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
OUT = os.path.join(ROOT, "logs", "focus")
VIEW = """<!DOCTYPE html><html><head><title>focus</title><style>body{margin:0;background:#111;color:#ddd;font:14px
sans-serif}img{max-width:100vw;max-height:94vh;display:block;margin:auto}p{text-align:center}</style></head><body>
<img id="i"><p id="t"></p><script>setInterval(()=>{const s="latest.jpg?"+Date.now();const n=new Image();
n.onload=()=>{document.getElementById("i").src=s;document.getElementById("t").textContent=new Date().toLocaleTimeString()};
n.src=s},1000)</script></body></html>"""


def sharpness(jpg):
    """(variance of the Laplacian, mean brightness 0-255) of a greyscale copy 400 pixels wide, decoded by macOS sips."""
    with tempfile.TemporaryDirectory() as tmp:
        bmp = os.path.join(tmp, "f.bmp")
        r = subprocess.run(["sips", "-s", "format", "bmp", "--resampleWidth", "400", jpg, "--out", bmp],
                           capture_output=True)
        if r.returncode != 0 or not os.path.exists(bmp):
            return None
        data = open(bmp, "rb").read()
    offset, = struct.unpack_from("<I", data, 10)
    w, h = struct.unpack_from("<ii", data, 18)
    bpp, = struct.unpack_from("<H", data, 28)
    step = bpp // 8
    if step not in (3, 4):
        return None
    row_bytes = (w * step + 3) & ~3
    h = abs(h)
    grey = []
    for y in range(h):
        row = data[offset + y * row_bytes: offset + y * row_bytes + w * step]
        grey.append([(row[i] * 114 + row[i + 1] * 587 + row[i + 2] * 299) // 1000 for i in range(0, w * step, step)])
    total = total_sq = n = 0
    for y in range(1, h - 1):
        up, mid, down = grey[y - 1], grey[y], grey[y + 1]
        for x in range(1, w - 1):
            lap = up[x] + down[x] + mid[x - 1] + mid[x + 1] - 4 * mid[x]
            total += lap
            total_sq += lap * lap
            n += 1
    mean_lap = total / n
    brightness = sum(map(sum, grey)) / (w * h)
    return total_sq / n - mean_lap * mean_lap, brightness


ANSI = re.compile(r"\x1b\[[0-9;]*m")
PREFIX = re.compile(r"\[(DEBUG|INFO|WARNING|ERROR|FATAL)\|[^]]*\]: ")


def show(log):
    """Prints the flatsat's log lines, without colour codes, DEBUG lines and the IMG_BEGIN/IMG_END markers' prefixes."""
    for line in ANSI.sub("", log).replace("IMG_BEGIN", "").splitlines():
        if "DEBUG|" in line or not PREFIX.sub("", line).strip():
            continue
        print("  " + line.rstrip(), flush=True)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--serial", type=int, default=801051011, help="the flatsat's J-Link (default 801051011)")
    args = ap.parse_args()
    os.makedirs(OUT, exist_ok=True)
    with open(os.path.join(OUT, "view.html"), "w") as f:
        f.write(VIEW)

    jlink = pylink.JLink()
    jlink.open(serial_no=args.serial)
    jlink.set_tif(pylink.enums.JLinkInterfaces.SWD)
    jlink.connect("ATSAMD51P20A")  # Connecting doesn't halt or reset the core
    jlink.rtt_start()
    for _ in range(50):  # The control block takes a moment to find
        try:
            if jlink.rtt_get_num_up_buffers() >= 3:
                break
        except pylink.errors.JLinkRTTException:
            pass
        time.sleep(0.1)
    print(f"reading RTT from J-Link {args.serial}; photos go to {OUT} (open view.html)", flush=True)

    text, image, count, best = "", bytearray(), 0, None
    try:
        while True:
            # Channel 2 first: the firmware writes a photo's bytes there, then IMG_END on channel 1, so by the time
            # IMG_END is read every byte of that photo has been written to channel 2
            got = bytes(jlink.rtt_read(2, 16384))
            image += got
            log = bytes(jlink.rtt_read(1, 4096)).decode("ascii", errors="replace")
            text += log
            # IMG_BEGIN and IMG_END are logged without a newline, so look for the marker itself
            while True:
                m = re.search(r"IMG_END len=(\d+)(?=\D)", text)
                if not m:
                    break
                show(text[:m.start()])
                text = text[m.end():]
                length = int(m.group(1))
                while True:  # Drain what's left of the photo
                    more = bytes(jlink.rtt_read(2, 16384))
                    if not more:
                        break
                    image += more
                photo = bytes(image[-length:]) if len(image) >= length else b""
                image.clear()
                if not photo.startswith(b"\xff\xd8"):
                    print(f"  photo incomplete ({len(photo)} of {length} bytes), skipped", flush=True)
                    continue
                count += 1
                name = os.path.join(OUT, f"{datetime.datetime.now():%H-%M-%S}_{count:04d}.jpg")
                with open(name, "wb") as f:
                    f.write(photo)
                tmp = os.path.join(OUT, ".latest.jpg")
                with open(tmp, "wb") as f:
                    f.write(photo)
                os.replace(tmp, os.path.join(OUT, "latest.jpg"))
                score = sharpness(name)
                if score is None:
                    print(f"photo {count}: {length} bytes (couldn't decode)", flush=True)
                    continue
                best = score[0] if best is None else max(best, score[0])
                print(f"photo {count}: {length:6d} bytes  sharpness {score[0]:8.1f} (best {best:8.1f})  "
                      f"brightness {score[1]:5.1f}", flush=True)
            cut = text.rfind("\n")
            if cut >= 0:
                show(text[:cut + 1])
                text = text[cut + 1:]
            if not got and not log:
                time.sleep(0.01)
    except KeyboardInterrupt:
        pass
    finally:
        jlink.rtt_stop()
        jlink.close()


if __name__ == "__main__":
    sys.exit(main())
