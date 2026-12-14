"""Generates the three 1-bit padlock frames used by PadlockAnimation.cpp as Adafruit-GFX bitmaps (MSB first, rows padded to bytes). Usage: python3 tools/gen_padlock_bitmaps.py"""
W, H = 58, 73
R, r = 13, 7            # shackle outer / inner radius
CX = 22                 # shackle centre over the body
BODY_Y, BODY_W, BODY_H, BODY_RAD = 39, 45, 34, 4
KEY_CY, KEY_R, SLOT_W, SLOT_H = 52, 4, 3, 10
LIFT = 6
CY_RAISED = R
CY_CLOSED = CY_RAISED + LIFT
SHORT_END = BODY_Y - LIFT - 1   # last row of a leg that left the body

def blank(): return [[0]*W for _ in range(H)]
def inside(dx, dy, rad): return dx*dx + dy*dy <= rad*rad + rad

def arch(img, cx, cy):
    for y in range(cy - R, cy + 1):
        for x in range(cx - R, cx + R + 1):
            if inside(x-cx, y-cy, R) and not inside(x-cx, y-cy, r) and 0 <= x < W and 0 <= y < H:
                img[y][x] = 1

def leg(img, x0, y0, y1):
    for y in range(y0, y1 + 1):
        for x in range(x0, x0 + (R - r - 1) + 1):
            img[y][x] = 1

def body(img):
    x1, y1 = BODY_W - 1, BODY_Y + BODY_H - 1
    for y in range(BODY_Y, y1 + 1):
        for x in range(0, x1 + 1):
            # rounded corners
            cxr = BODY_RAD if x < BODY_RAD else (x1 - BODY_RAD if x > x1 - BODY_RAD else x)
            cyr = BODY_Y + BODY_RAD if y < BODY_Y + BODY_RAD else (y1 - BODY_RAD if y > y1 - BODY_RAD else y)
            if inside(x - cxr, y - cyr, BODY_RAD):
                img[y][x] = 1
    for y in range(KEY_CY - KEY_R, KEY_CY + KEY_R + 1):
        for x in range(CX - KEY_R, CX + KEY_R + 1):
            if inside(x-CX, y-KEY_CY, KEY_R): img[y][x] = 0
    for y in range(KEY_CY, KEY_CY + SLOT_H):
        for x in range(CX - SLOT_W//2, CX - SLOT_W//2 + SLOT_W): img[y][x] = 0

LEFT_LEG = CX - R          # x of the left leg
RIGHT_LEG = CX + r + 1     # x of the right leg

def closed():
    img = blank(); arch(img, CX, CY_CLOSED)
    leg(img, LEFT_LEG, CY_CLOSED, BODY_Y - 1); leg(img, RIGHT_LEG, CY_CLOSED, BODY_Y - 1)
    body(img); return img

def lifted():
    img = blank(); arch(img, CX, CY_RAISED)
    leg(img, LEFT_LEG, CY_RAISED, SHORT_END); leg(img, RIGHT_LEG, CY_RAISED, BODY_Y - 1)
    body(img); return img

def swung():
    img = blank(); ncx = RIGHT_LEG + R
    arch(img, ncx, CY_RAISED)
    leg(img, RIGHT_LEG, CY_RAISED, BODY_Y - 1); leg(img, ncx + r + 1, CY_RAISED, SHORT_END)
    body(img); return img

def pack(img):
    out = []
    for row in img:
        for b in range(0, W, 8):
            v = 0
            for i in range(8):
                x = b + i
                v = (v << 1) | (row[x] if x < W else 0)
            out.append(v)
    return out

def c_array(name, img):
    data = pack(img); bw = (W + 7) // 8
    lines = [f"constexpr uint8_t {name}[] = {{"]
    for y in range(H):
        lines.append("    " + ", ".join(f"0x{v:02X}" for v in data[y*bw:(y+1)*bw]) + ",")
    lines.append("};")
    return "\n".join(lines)

if __name__ == "__main__":
    import sys
    frames = [("PADLOCK_CLOSED", closed()), ("PADLOCK_LIFTED", lifted()), ("PADLOCK_OPEN", swung())]
    if len(sys.argv) > 1 and sys.argv[1] == "art":
        for n, f in frames:
            print(n); [print("".join("#" if p else "." for p in row)) for row in f]
    else:
        print("\n\n".join(c_array(n, f) for n, f in frames))
