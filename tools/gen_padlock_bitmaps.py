"""Generates the 1-bit padlock frames of PadlockAnimation.cpp as Adafruit-GFX bitmaps (MSB first, rows padded to bytes).

Frame 0 is the closed padlock, the last one the open padlock of the unlocked screen. In between the shackle
lifts straight up, one row per frame. Its left leg is the long hinge leg and reaches into the body in every
frame; the short right end leaves the body and stands GAP rows above it in the open padlock.
The body tells the kind of firmware: a plain keyhole (release build), a "D" as keyhole (agent debug build), a
shield with a keyhole (secure boot and flash encryption active on the chip).
Usage: python3 tools/gen_padlock_bitmaps.py [art]
"""

W, H = 21, 24
BODY_X, BODY_Y, BODY_W, BODY_H = 0, 12, 18, 12

# Bodies, BODY_W x BODY_H; "#" is black.
BODIES = {
    "RELEASE": [
        "##################",
        "##################",
        "##################",
        "#######....#######",
        "#######....#######",
        "#######....#######",
        "#######....#######",
        "#######....#######",
        "#######....#######",
        "##################",
        "##################",
        "##################",
    ],
    "DEBUG": [
        "##################",
        "##################",
        "######.....#######",
        "######..##..######",
        "######..##..######",
        "######..##..######",
        "######..##..######",
        "######..##..######",
        "######..##..######",
        "######.....#######",
        "##################",
        "##################",
    ],
    "SECURE": [
        "##################",
        "##################",
        "########..########",
        "#######....#######",
        "#######....#######",
        "########..########",
        "########..########",
        ".#######..#######.",
        ".######....######.",
        "..##############..",
        "....##########....",
        "......######......",
    ],
}
SHACKLE_A, SHACKLE_B = 7, 7     # half axes of the shackle centre line ellipse, in px
SHACKLE_T = 3                   # stroke width of the shackle, in px
EDGE_OUT, EDGE_IN = 0.4, 0.5    # widening of the outer and the inner rim, in px
END_H = 3                       # rows above the centre row that thicken the right end
SHACKLE_CX = 9                  # shackle centre column
CLOSED_CY = 13                  # shackle centre row of the closed padlock
LIFT = 6                        # rows the shackle rises from closed to open
FRAME_COUNT = LIFT + 1          # closed plus one frame per lifted row
GAP = BODY_Y - 1 - (CLOSED_CY - LIFT)  # empty rows between the open right end and the body
assert CLOSED_CY - LIFT - SHACKLE_B >= 0, "the open shackle fits the frame"


def blank():
    return [[0] * W for _ in range(H)]


def fill(img, x0, y0, w, h, value):
    for y in range(max(y0, 0), min(y0 + h, H)):
        for x in range(max(x0, 0), min(x0 + w, W)):
            img[y][x] = value


def ellipse(dx, dy, a, b):
    """Below 1 inside the ellipse with half axes a and b, 1 on it, above 1 outside."""
    return (dx / a) ** 2 + (dy / b) ** 2


def shackle(img, cy):
    """Upper half ring with centre (SHACKLE_CX, cy), its right end thickened downward and its left leg
    extended down to the body."""
    a, b, cx = SHACKLE_A, SHACKLE_B, SHACKLE_CX
    inner_a, inner_b = a - SHACKLE_T + EDGE_IN, b - SHACKLE_T + EDGE_IN
    for y in range(cy + 1):
        for x in range(W):
            dx, dy = x - cx, y - cy
            if ellipse(dx, dy, a + EDGE_OUT, b + EDGE_OUT) > 1:
                continue
            if ellipse(dx, dy, inner_a, inner_b) < 1:
                continue
            img[y][x] = 1
    fill(img, cx + a - SHACKLE_T, cy - END_H, SHACKLE_T, END_H + 1, 1)
    fill(img, cx - a, cy + 1, SHACKLE_T, BODY_Y - cy - 1, 1)


def padlock(cy, body):
    img = blank()
    shackle(img, cy)
    assert len(body) == BODY_H and all(len(row) == BODY_W for row in body), "body size"
    for y, row in enumerate(body):
        for x, cell in enumerate(row):
            img[BODY_Y + y][BODY_X + x] = int(cell == "#")
    return img


def frames(body):
    result = [padlock(CLOSED_CY - i, body) for i in range(FRAME_COUNT)]
    assert all(result[i] != result[i + 1] for i in range(FRAME_COUNT - 1)), "neighbouring frames must differ"
    return result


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


def c_array(name, imgs):
    bw = (W + 7) // 8
    lines = [f"constexpr uint8_t {name}_FRAMES[PadlockAnimation::FRAME_COUNT][FRAME_BYTES] = {{"]
    for n, img in enumerate(imgs):
        data = pack(img)
        lines.append(f"    {{  // {n}")
        for y in range(H):
            lines.append("        " + ", ".join(f"0x{v:02X}" for v in data[y * bw:(y + 1) * bw]) + ",")
        lines.append("    },")
    lines.append("};")
    return "\n".join(lines)


if __name__ == "__main__":
    import sys
    for name, body in BODIES.items():
        imgs = frames(body)
        if len(sys.argv) > 1 and sys.argv[1] == "art":
            for n, img in enumerate(imgs):
                print(name, n)
                for row in img:
                    print("".join("#" if p else "." for p in row))
        else:
            print(c_array(name, imgs) + "\n")
