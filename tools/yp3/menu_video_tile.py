"""Add an 11th 32x32 tile (video) to the ten-tile menu-32.bmp (run once; it
was run on 2026-12-20): the rounded background
copied from the green play tile, recoloured red, with a white film strip."""
import struct, sys, zlib
src, out, preview = sys.argv[1], sys.argv[2], sys.argv[3]
d = bytearray(open(src, 'rb').read())
off = struct.unpack('<I', d[10:14])[0]; w, h = struct.unpack('<ii', d[18:26])
assert (w, h) == (32, 320)
rb = 96
def get(t, x, y):
    o = off + (h - 1 - (t*32 + y))*rb + x*3; b, g, r = d[o:o+3]; return (r, g, b)
tile = [[None]*32 for _ in range(32)]
for y in range(32):
    ref = get(2, 16 if y in (0, 31) else 6, y)[1]
    t = y/31
    base = (int(232 - 40*t), int(104 - 52*t), int(96 - 50*t))
    for x in range(32):
        g = get(2, x, y)[1]
        edge = x < 6 or x > 25 or y < 4 or y > 27
        f = min(1.0, g/ref) if edge else 1.0
        tile[y][x] = tuple(int(c*f) for c in base)
W = (238, 240, 237); S = (120, 30, 28)
def rect(x0, y0, x1, y1, c):
    for y in range(y0, y1+1):
        for x in range(x0, x1+1): tile[y][x] = c
rect(6, 9, 26, 24, S)            # shadow
rect(5, 8, 25, 23, W)            # film strip
for x in range(7, 25, 4):        # sprocket holes
    rect(x, 9, x+1, 10, tile[5][16]); rect(x, 21, x+1, 22, tile[5][16])
rect(7, 12, 23, 19, (60, 60, 70))  # frame
for i in range(6):               # play triangle
    for y in range(13+i//2, 19-i//2):
        tile[y][13+i] = W
# write a new 32x352 bmp
nh = h + 32
rows = [bytes(d[off + (h-1-y)*rb: off + (h-1-y)*rb + rb]) for y in range(h)]
for y in range(32):
    rows.append(b''.join(bytes((c[2], c[1], c[0])) for c in tile[y]))
pix = b''.join(rows[::-1])
hdr = b'BM' + struct.pack('<IHHI', 54 + len(pix), 0, 0, 54) + struct.pack('<IiiHHIIiiII', 40, 32, nh, 1, 24, 0, len(pix), 2835, 2835, 0, 0)
open(out, 'wb').write(hdr + pix)
# preview: 11 tiles side by side, x3
sc = 3; n = 11; PW = n*(32*sc+6); PH = 32*sc
img = [[(60, 60, 60)]*PW for _ in range(PH)]
def tp(t, x, y): return get(t, x, y) if t < 10 else tile[y][x]
for t in range(n):
    for y in range(PH):
        for x in range(32*sc): img[y][t*(32*sc+6)+x] = tp(t, x//sc, y//sc)
raw = b''.join(b'\0' + bytes(c for p in r for c in p) for r in img)
def ch(k, v): return struct.pack('>I', len(v)) + k + v + struct.pack('>I', zlib.crc32(k+v))
open(preview, 'wb').write(b'\x89PNG\r\n\x1a\n' + ch(b'IHDR', struct.pack('>IIBBBBB', PW, PH, 8, 2, 0, 0, 0)) + ch(b'IDAT', zlib.compress(raw)) + ch(b'IEND', b''))
