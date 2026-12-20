#!/usr/bin/env python3
"""Draw the YP3 "no SD card" notice (apps/bitmaps/mono/yp3_nocard.bmp).

The Korean font lives on the card, so the notice is drawn here into a 1-bit
bitmap that is built into the firmware. Text: Galmuri11 (BDF, from the
Galmuri release). Standard library only.

usage: nocard_bitmap.py GALMURI11.bdf OUT.bmp [PREVIEW.png SYSFONT.bdf]
The preview is the whole 128x160 screen at 3x, with the English line drawn
in the system font, as init() lays it out (keep the Y values in step with
apps/main.c, YP3_NOCARD_*).
"""
import struct
import sys
import zlib

W = 128                 # bitmap width = LCD width
H = 120                 # bitmap height; drawn at y = 8 on the 160-line LCD
SCREEN_H = 160
BITMAP_Y = 8            # apps/main.c YP3_NOCARD_Y
TEXT_Y = 148            # apps/main.c YP3_NOCARD_TEXT_Y (English line)
LINES = [               # (top y in the bitmap, text)
    (44, "SD 카드를"),
    (60, "넣어 주세요"),
    (86, "카드를 넣고 버튼을"),
    (102, "누르면 다시 켜집니다"),
]


def load_bdf(path):
    glyphs, asc = {}, 0
    with open(path, encoding="latin-1") as f:
        lines = iter(f.read().splitlines())
    for line in lines:
        if line.startswith("FONT_ASCENT"):
            asc = int(line.split()[1])
        elif line.startswith("STARTCHAR"):
            g = {}
            for line in lines:
                k = line.split()
                if not k:
                    continue
                if k[0] == "ENCODING":
                    g["enc"] = int(k[1])
                elif k[0] == "DWIDTH":
                    g["dw"] = int(k[1])
                elif k[0] == "BBX":
                    g["bbx"] = tuple(map(int, k[1:5]))
                elif k[0] == "BITMAP":
                    rows = []
                    for line in lines:
                        if line.startswith("ENDCHAR"):
                            break
                        rows.append(int(line, 16) if line else 0)
                    g["rows"] = rows
                    break
            glyphs[g["enc"]] = g
    return glyphs, asc


def text_width(font, text):
    glyphs, _ = font
    return sum(glyphs[ord(c)]["dw"] for c in text)


def draw_text(px, font, x, y_top, text):
    glyphs, asc = font
    base = y_top + asc
    for ch in text:
        g = glyphs.get(ord(ch))
        if g is None:
            sys.exit(f"no glyph for {ch!r}")
        w, h, ox, oy = g["bbx"]
        nbits = ((w + 7) // 8) * 8
        for r, bits in enumerate(g["rows"]):
            for c in range(w):
                if bits >> (nbits - 1 - c) & 1:
                    X, Y = x + ox + c, base - oy - h + r
                    if not (0 <= X < len(px[0]) and 0 <= Y < len(px)):
                        sys.exit(f"{text!r} does not fit")
                    px[Y][X] = 1
        x += g["dw"]


def draw_card(px):
    """An SD card outline, 28x36, top right corner cut, with contacts."""
    cw, ch, cut = 28, 36, 8
    x0, y0 = (W - cw) // 2, 2
    def dot(x, y):
        px[y0 + y][x0 + x] = 1
    for t in range(2):                      # 2-pixel outline
        for x in range(t, cw - cut):
            dot(x, t)                       # top edge, up to the cut
        for x in range(t, cw - t):
            dot(x, ch - 1 - t)              # bottom
        for y in range(t, ch - t):
            dot(t, y)                       # left
        for y in range(cut, ch - t):
            dot(cw - 1 - t, y)              # right, below the cut
        for i in range(cut + 1):            # the cut, a 45 degree edge
            x, y = cw - cut - 1 + i, i
            if x - t >= 0 and y + t < ch and x < cw:
                dot(min(x, cw - 1), min(y + t, ch - 1))
                dot(max(x - t, 0), y)
    for k in range(4):                      # contacts
        cx = 6 + k * 5
        for y in range(5, 12):
            dot(cx, y)
            dot(cx + 1, y)


def write_bmp(path, px):
    """24-bit BMP, black (set) on white, bottom-up rows."""
    h, w = len(px), len(px[0])
    row_bytes = (w * 3 + 3) & ~3
    data = bytearray()
    for y in range(h - 1, -1, -1):
        row = bytearray()
        for x in range(w):
            row += b"\0\0\0" if px[y][x] else b"\xff\xff\xff"
        row += b"\0" * (row_bytes - len(row))
        data += row
    header = struct.pack("<2sIHHI", b"BM", 54 + len(data), 0, 0, 54)
    info = struct.pack("<IiiHHIIiiII", 40, w, h, 1, 24, 0, len(data),
                       2835, 2835, 0, 0)
    with open(path, "wb") as f:
        f.write(header + info + data)


def write_png(path, img):
    h, w = len(img), len(img[0])
    raw = b"".join(b"\0" + bytes(c for p in row for c in p) for row in img)
    def chunk(t, d):
        return (struct.pack(">I", len(d)) + t + d
                + struct.pack(">I", zlib.crc32(t + d)))
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n"
                + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
                + chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b""))


def main():
    if len(sys.argv) not in (3, 5):
        sys.exit(__doc__)
    font = load_bdf(sys.argv[1])
    px = [[0] * W for _ in range(H)]
    draw_card(px)
    for y, text in LINES:
        draw_text(px, font, (W - text_width(font, text)) // 2, y, text)
    write_bmp(sys.argv[2], px)
    print(f"{sys.argv[2]}: {W}x{H}, {W * ((H + 7) // 8)} bytes in firmware")

    if len(sys.argv) == 5:
        scale = 3
        screen = [[0] * W for _ in range(SCREEN_H)]
        for y in range(H):
            screen[BITMAP_Y + y] = px[y][:]
        sysfont = load_bdf(sys.argv[4])
        english = "No SD card (-5)"     # rc as sd_init() returns it
        draw_text(screen, sysfont, (W - text_width(sysfont, english)) // 2,
                  TEXT_Y, english)
        fg, bg = (255, 255, 255), (0, 0, 0)
        img = [[fg if screen[y // scale][x // scale] else bg
                for x in range(W * scale)] for y in range(SCREEN_H * scale)]
        write_png(sys.argv[3], img)
        print(f"{sys.argv[3]}: preview")


if __name__ == "__main__":
    main()
