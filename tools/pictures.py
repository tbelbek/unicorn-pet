#!/usr/bin/env python3
"""The spelling game's pictures: Higgsfield sprite sheets (4x4 icons on white, each in a thin black frame) ->
fw/data/pictures.bin, one 48x48 picture per word of tools/spell_words.tsv, in the header's order (shortest first).

    uv run --with pillow --with numpy python tools/pictures.py SHEET_DIR [FIX_DIR ...] [--preview out.png]

Each directory holds sheet_NNN.png and the words.tsv the sheets were drawn from (said, WORD, prompt): sheet n
row r column c is row 16 n + 4 r + c of that words.tsv (cells past its end are padding). A later directory's
picture of a word replaces an earlier one, so a few redrawn words go in a small fix directory. Every word of
tools/spell_words.tsv needs a picture; words only in a words.tsv are ignored. Each cell: the frame is cut away,
the white around the icon becomes transparent (flood fill from the edge, so white inside the icon stays), the
icon is cropped, fitted to 48x48 and reduced to 15 colours.

Pack "UPP1": u16 pictures, u16 side (48), then u32 offset per picture; each picture is 15 RGB565 colours (index
1..15; 0 is transparent) and a run-length stream of bytes (run - 1) << 4 | index, row after row, side x side
pixels in all. core/render.cpp draws it (spell_picture); the emulator gets the same file.
"""
import struct, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SIDE, GRID = 48, 4


def words(path=ROOT / "tools/spell_words.tsv"):
    rows = [l.split("\t") for l in Path(path).read_text(encoding="utf-8").splitlines() if l.strip()]
    return [r[1] for r in rows]           # said, WORD, picture prompt


def cell_icon(img):
    """One grid cell (RGB) -> RGBA icon with a transparent background, cropped to the icon."""
    from PIL import Image
    import numpy as np
    a = np.asarray(img.convert("RGB")).astype(int)
    lum = a.mean(axis=2)
    dark = lum < 70
    h, w = dark.shape
    # the frame: rows/columns that are mostly dark near the cell's edges; cut inside them
    def inner(profile, n):
        lo, hi = 0, n
        for i in range(n // 4):
            if profile[i] > 0.5: lo = i + 1
        for i in range(n - 1, n - n // 4, -1):
            if profile[i] > 0.5: hi = i
        return lo, hi
    y0, y1 = inner(dark.mean(axis=1), h)
    x0, x1 = inner(dark.mean(axis=0), w)
    m = 4                                  # (anti-aliased frame edge)
    a, lum = a[y0 + m:y1 - m, x0 + m:x1 - m], lum[y0 + m:y1 - m, x0 + m:x1 - m]
    h, w = lum.shape
    # background: near-white pixels reached from the border
    white = (a.min(axis=2) > 225)
    bg = np.zeros_like(white)
    stack = [(y, x) for y in range(h) for x in (0, w - 1)] + [(y, x) for x in range(w) for y in (0, h - 1)]
    while stack:
        y, x = stack.pop()
        if 0 <= y < h and 0 <= x < w and white[y, x] and not bg[y, x]:
            bg[y, x] = True
            stack += [(y + 1, x), (y - 1, x), (y, x + 1), (y, x - 1)]
    ys, xs = np.nonzero(~bg)
    if len(ys) == 0: raise ValueError("empty cell")
    rgba = np.dstack([a, np.where(bg, 0, 255)]).astype("uint8")
    icon = Image.fromarray(rgba[ys.min():ys.max() + 1, xs.min():xs.max() + 1], "RGBA")
    return icon


def fit(icon):
    """Cropped icon -> SIDE x SIDE RGBA, centred, aspect kept, 2 px margin."""
    from PIL import Image
    s = (SIDE - 4) / max(icon.size)
    small = icon.resize((max(1, round(icon.width * s)), max(1, round(icon.height * s))), Image.LANCZOS)
    out = Image.new("RGBA", (SIDE, SIDE), (0, 0, 0, 0))
    out.paste(small, ((SIDE - small.width) // 2, (SIDE - small.height) // 2), small)
    return out


def encode(pic):
    """SIDE x SIDE RGBA -> (15 colours as RGB565, run-length bytes); alpha < 128 is transparent."""
    from PIL import Image
    import numpy as np
    a = np.asarray(pic)
    solid = a[:, :, 3] >= 128
    rgb = Image.fromarray(a[:, :, :3])
    q = rgb.quantize(colors=15, method=Image.Quantize.MEDIANCUT, dither=Image.Dither.NONE)
    pal = q.getpalette()[:45] + [0] * max(0, 45 - len(q.getpalette()))
    idx = np.asarray(q).astype(int) + 1
    idx[~solid] = 0
    colours = []
    for i in range(15):
        r, g, b = pal[3 * i:3 * i + 3]
        colours.append((r >> 3) << 11 | (g >> 2) << 5 | b >> 3)
    flat, out, i = idx.flatten(), bytearray(), 0
    while i < len(flat):
        j = i
        while j < len(flat) and j - i < 16 and flat[j] == flat[i]: j += 1
        out.append((j - i - 1) << 4 | flat[i])
        i = j
    return colours, bytes(out)


def decode(colours, rle):
    """The core's reading, for the self-check and the preview: -> list of SIDE*SIDE (index)."""
    px = []
    for b in rle: px += [b & 15] * ((b >> 4) + 1)
    assert len(px) == SIDE * SIDE, len(px)
    return px


def pack(pics):
    head = struct.pack("<4sHH", b"UPP1", len(pics), SIDE)
    body, offs = bytearray(), []
    base = len(head) + 4 * len(pics)
    for colours, rle in pics:
        offs.append(base + len(body))
        body += struct.pack("<15H", *colours) + rle
    return head + struct.pack(f"<{len(pics)}I", *offs) + bytes(body)


def main():
    from PIL import Image
    dirs = [Path(x) for x in sys.argv[1:] if not x.startswith("--") and sys.argv[sys.argv.index(x) - 1] not in ("--out", "--preview")]
    names = words()
    found = {}
    for d in dirs:
        listed = words(d / "words.tsv")
        k = 0
        for sh in sorted(d.glob("sheet_*.png")):
            img = Image.open(sh).convert("RGB")
            cw, ch = img.width / GRID, img.height / GRID
            for r in range(GRID):
                for c in range(GRID):
                    if k < len(listed):
                        found[listed[k]] = fit(cell_icon(img.crop((round(c * cw), round(r * ch), round((c + 1) * cw), round((r + 1) * ch)))))
                    k += 1
    missing = [w for w in names if w not in found]
    if missing: raise SystemExit(f"no picture for {len(missing)} words: {missing[:20]}")
    icons = [found[w] for w in names]
    # the toy's order: words sorted by length (stable), as tools/voice.py writes them
    order = sorted(range(len(names)), key=lambda i: len(names[i]))
    pics = [encode(icons[i]) for i in order]
    for colours, rle in pics: decode(colours, rle)
    data = pack(pics)
    out = Path(sys.argv[sys.argv.index("--out") + 1]) if "--out" in sys.argv else ROOT / "fw/data/pictures.bin"
    out.write_bytes(data)
    print(f"ok {out} {len(data) // 1024} KB, {len(pics)} pictures")
    if "--preview" in sys.argv:            # every picture as the toy will draw it, with its word
        from PIL import ImageDraw
        cols = 16
        sheet = Image.new("RGB", (cols * (SIDE * 2 + 8), ((len(pics) + cols - 1) // cols) * (SIDE * 2 + 22)), (0, 0, 0))
        d = ImageDraw.Draw(sheet)
        for k, (colours, rle) in enumerate(pics):
            px = decode(colours, rle)
            im = Image.new("RGB", (SIDE, SIDE))
            pal = [(0, 0, 0)] + [((c >> 11) << 3, ((c >> 5) & 63) << 2, (c & 31) << 3) for c in colours]
            im.putdata([pal[p] for p in px])
            x, y = (k % cols) * (SIDE * 2 + 8), (k // cols) * (SIDE * 2 + 22)
            sheet.paste(im.resize((SIDE * 2, SIDE * 2), Image.NEAREST), (x + 4, y))
            d.text((x + 4, y + SIDE * 2 + 4), names[order[k]], fill=(200, 200, 200))
        sheet.save(sys.argv[sys.argv.index("--preview") + 1])


if __name__ == "__main__":
    main()
