#!/usr/bin/env python3
"""Minimal offline-charging UI for Infinix X662 (1080x2408 fb0, mtk-pmic-keys)."""
import fcntl, glob, mmap, os, select, struct, subprocess, sys, time

BL_PATH = "/sys/class/backlight/backlight/brightness"
BAT_DIR = "/sys/class/power_supply/mt6358-battery"
CHG_DIR = "/sys/class/power_supply/rt9471-5-0053"
WAKE_SECS = 5.0
LONG_PRESS_SECS = 1.5
WAKE_BRIGHTNESS = 320
KEY_POWER = 116
EV_KEY = 0x01

# 5x7 pixel font for digits, %, ., +, -, V, m, A, C, F, U, L, space
FONT = {
    "0": ["01110","10001","10011","10101","11001","10001","01110"],
    "1": ["00100","01100","00100","00100","00100","00100","01110"],
    "2": ["01110","10001","00001","00110","01000","10000","11111"],
    "3": ["11110","00001","00001","01110","00001","00001","11110"],
    "4": ["00010","00110","01010","10010","11111","00010","00010"],
    "5": ["11111","10000","11110","00001","00001","10001","01110"],
    "6": ["01110","10000","11110","10001","10001","10001","01110"],
    "7": ["11111","00001","00010","00100","01000","01000","01000"],
    "8": ["01110","10001","10001","01110","10001","10001","01110"],
    "9": ["01110","10001","10001","01111","00001","00010","01100"],
    "%": ["11001","11010","00100","00100","01011","10011","00000"],
    ".": ["00000","00000","00000","00000","00000","01100","01100"],
    "+": ["00000","00100","00100","11111","00100","00100","00000"],
    "-": ["00000","00000","00000","11111","00000","00000","00000"],
    "V": ["10001","10001","10001","10001","01010","01010","00100"],
    "C": ["01110","10001","10000","10000","10000","10001","01110"],
    "A": ["01110","10001","10001","11111","10001","10001","10001"],
    "m": ["00000","00000","11010","10101","10101","10001","10001"],
    "F": ["11111","10000","10000","11110","10000","10000","10000"],
    "U": ["10001","10001","10001","10001","10001","10001","01110"],
    "L": ["10000","10000","10000","10000","10000","10000","11111"],
    " ": ["00000","00000","00000","00000","00000","00000","00000"],
}

def read_str(p, default=""):
    try:
        return open(p).read().strip()
    except OSError:
        return default

def read_int(p, default=0):
    try:
        return int(read_str(p))
    except ValueError:
        return default

def set_bl(val):
    try:
        with open(BL_PATH, "w") as f:
            f.write(str(val))
    except OSError:
        pass

def find_pwrkey_ev():
    for d in sorted(glob.glob("/sys/class/input/event*")):
        if "pmic-keys" in read_str(f"{d}/device/name"):
            return f"/dev/input/{os.path.basename(d)}"
    return "/dev/input/event1"

def open_fb():
    w, h = map(int, read_str("/sys/class/graphics/fb0/virtual_size", "1080,2408").split(","))
    bpp = read_int("/sys/class/graphics/fb0/bits_per_pixel", 32)
    stride = read_int("/sys/class/graphics/fb0/stride", w * (bpp // 8))
    fd = os.open("/dev/fb0", os.O_RDWR)
    mm = mmap.mmap(fd, stride * h, mmap.MAP_SHARED, mmap.PROT_WRITE | mmap.PROT_READ)
    return fd, mm, w, h, bpp // 8, stride

def fill_rect(buf, stride, bpp_b, x0, y0, x1, y1, bgra):
    px = bgra if bpp_b == 4 else bgra[:bpp_b]
    row = px * max(0, x1 - x0)
    off0 = x0 * bpp_b
    for y in range(max(0, y0), y1):
        base = y * stride + off0
        buf[base:base + len(row)] = row

def draw_text(buf, stride, bpp_b, text, cx, y0, scale, fg):
    cw = 6 * scale
    total = len(text) * cw - scale
    x = cx - total // 2
    for ch in text:
        g = FONT.get(ch, FONT[" "])
        for ry, line in enumerate(g):
            for rx, bit in enumerate(line):
                if bit == "1":
                    fill_rect(buf, stride, bpp_b,
                              x + rx * scale, y0 + ry * scale,
                              x + (rx + 1) * scale, y0 + (ry + 1) * scale, fg)
        x += cw

def render_screen(mm, w, h, bpp_b, stride):
    cap = max(0, min(100, read_int(f"{BAT_DIR}/capacity", 0)))
    mv = read_int(f"{BAT_DIR}/voltage_now", 0) // 1000
    ma = read_int(f"{BAT_DIR}/current_now", 0) // 1000
    tc = read_int(f"{BAT_DIR}/temp", 0) / 10.0
    st = read_str(f"{BAT_DIR}/status", "Unknown")

    buf = bytearray(stride * h)
    # Battery outline centered
    bw, bh = 360, 580
    bx0, by0 = (w - bw) // 2, h // 2 - 360
    bx1, by1 = bx0 + bw, by0 + bh
    white = bytes([0xe0, 0xe0, 0xe0, 0xff])
    dark = bytes([0x22, 0x22, 0x22, 0xff])
    fill_col = bytes([0x40, 0xd0, 0x40, 0xff]) if cap >= 20 else bytes([0x20, 0x40, 0xe8, 0xff])
    # Terminal nub
    fill_rect(buf, stride, bpp_b, w // 2 - 70, by0 - 34, w // 2 + 70, by0, white)
    # Frame
    t = 16
    fill_rect(buf, stride, bpp_b, bx0, by0, bx1, by1, white)
    fill_rect(buf, stride, bpp_b, bx0 + t, by0 + t, bx1 - t, by1 - t, dark)
    # Charge level fill
    pad = 28
    ih = (by1 - by0) - 2 * pad
    fh = int(ih * cap / 100)
    if fh > 0:
        fill_rect(buf, stride, bpp_b, bx0 + pad, by1 - pad - fh, bx1 - pad, by1 - pad, fill_col)
    # Text
    pct_txt = "FULL" if st == "Full" else f"{cap}%"
    draw_text(buf, stride, bpp_b, pct_txt, w // 2, by1 + 70, 16, white)
    info1 = f"{mv/1000:.2f}V  {ma:+d}mA"
    info2 = f"{tc:.1f}C"
    draw_text(buf, stride, bpp_b, info1, w // 2, by1 + 230, 7, bytes([0xb0, 0xb0, 0xb0, 0xff]))
    draw_text(buf, stride, bpp_b, info2, w // 2, by1 + 310, 7, bytes([0x90, 0xb0, 0xd0, 0xff]))
    mm.seek(0)
    mm.write(buf)

def main():
    dry = len(sys.argv) > 1 and sys.argv[1] == "--dry-run"
    if dry:
        cap = read_int(f"{BAT_DIR}/capacity", -1)
        mv = read_int(f"{BAT_DIR}/voltage_now", 0) // 1000
        ma = read_int(f"{BAT_DIR}/current_now", 0) // 1000
        tc = read_int(f"{BAT_DIR}/temp", 0) / 10.0
        print(f"dry-run ok: cap={cap}% v={mv}mV i={ma}mA t={tc}C pwrkey={find_pwrkey_ev()}")
        return
    ev_path = find_pwrkey_ev()
    ev_fd = os.open(ev_path, os.O_RDONLY | os.O_NONBLOCK)
    fb_fd, mm, w, h, bpp_b, stride = open_fb()
    ev_fmt = "QQHHi"
    ev_sz = struct.calcsize(ev_fmt)
    screen_on = True
    wake_until = time.monotonic() + WAKE_SECS
    last_draw = 0.0
    pwr_down_at = None
    unplugged_at = None
    set_bl(WAKE_BRIGHTNESS)

    while True:
        now = time.monotonic()
        online = read_int(f"{CHG_DIR}/online", 1)
        if online == 0:
            if unplugged_at is None:
                unplugged_at = now
            elif now - unplugged_at >= 3.0:
                set_bl(0)
                subprocess.run(["systemctl", "poweroff"])
                return
        else:
            unplugged_at = None

        if screen_on and (now - last_draw >= 1.0):
            render_screen(mm, w, h, bpp_b, stride)
            last_draw = now

        if screen_on and now >= wake_until and pwr_down_at is None:
            set_bl(0)
            screen_on = False

        if pwr_down_at is not None and (now - pwr_down_at >= LONG_PRESS_SECS):
            set_bl(512)
            subprocess.run(["systemctl", "isolate", "graphical.target"])
            return

        r, _, _ = select.select([ev_fd], [], [], 0.2)
        if r:
            try:
                data = os.read(ev_fd, ev_sz * 16)
            except BlockingIOError:
                continue
            for off in range(0, len(data) - (len(data) % ev_sz), ev_sz):
                _, _, etype, code, val = struct.unpack_from(ev_fmt, data, off)
                if etype == EV_KEY and code == KEY_POWER:
                    if val == 1:
                        pwr_down_at = time.monotonic()
                        if not screen_on:
                            render_screen(mm, w, h, bpp_b, stride)
                            last_draw = time.monotonic()
                            set_bl(WAKE_BRIGHTNESS)
                            screen_on = True
                        wake_until = time.monotonic() + WAKE_SECS
                    elif val == 0:
                        pwr_down_at = None
                        wake_until = time.monotonic() + WAKE_SECS

if __name__ == "__main__":
    main()
