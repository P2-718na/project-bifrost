#!/usr/bin/env python3
"""Generate a 32x32 4-bit (16-color, index 0 transparent) NDS banner BMP icon."""

import struct
import sys
from pathlib import Path
from PIL import Image


def build_nds_icon_bmp(src_path: Path, dst_path: Path) -> None:
    with Image.open(src_path) as im:
        im.seek(0)
        rgba = im.convert("RGBA")

    # Center-pad to square transparent canvas before resizing to 32x32
    side = max(rgba.width, rgba.height)
    square = Image.new("RGBA", (side, side), (0, 0, 0, 0))
    square.paste(rgba, ((side - rgba.width) // 2, (side - rgba.height) // 2))
    small = square.resize((32, 32), Image.LANCZOS)

    px = list(small.getdata())
    alpha_mask = [p[3] >= 128 for p in px]

    # Build palette index 0 = transparent black, 1..15 = quantized opaque colors
    palette_bgra = [(0, 0, 0, 0)]
    indices = [0] * (32 * 32)

    opaque_rgb = [
        (p[0], p[1], p[2]) for p, keep in zip(px, alpha_mask) if keep
    ]
    if opaque_rgb:
        # Quantize only opaque pixels into at most 15 colors
        opaque_img = Image.new("RGB", (len(opaque_rgb), 1))
        opaque_img.putdata(opaque_rgb)
        quant = opaque_img.quantize(colors=15, method=Image.MEDIANCUT)
        raw_pal = quant.getpalette()[: 15 * 3]
        used_colors = len(raw_pal) // 3
        for i in range(used_colors):
            r, g, b = raw_pal[i * 3 : i * 3 + 3]
            palette_bgra.append((b, g, r, 0))
        qdata = list(quant.getdata())
        qi = 0
        for idx, keep in enumerate(alpha_mask):
            if keep:
                indices[idx] = qdata[qi] + 1
                qi += 1

    while len(palette_bgra) < 16:
        palette_bgra.append((0, 0, 0, 0))

    # Pack bottom-up 4bpp pixel rows (32 rows * 16 bytes = 512 bytes)
    rows = bytearray()
    for y in range(31, -1, -1):
        row_off = y * 32
        for x in range(0, 32, 2):
            hi = indices[row_off + x] & 0x0F
            lo = indices[row_off + x + 1] & 0x0F
            rows.append((hi << 4) | lo)

    palette_bytes = b"".join(struct.pack("<BBBB", b, g, r, a) for b, g, r, a in palette_bgra)
    pixel_offset = 14 + 40 + len(palette_bytes)
    file_size = pixel_offset + len(rows)

    bmp_header = struct.pack("<2sIHHI", b"BM", file_size, 0, 0, pixel_offset)
    dib_header = struct.pack(
        "<IIIHHIIIIII",
        40,          # biSize (BITMAPINFOHEADER)
        32,          # biWidth
        32,          # biHeight (positive = bottom-up)
        1,           # biPlanes
        4,           # biBitCount
        0,           # biCompression (BI_RGB)
        len(rows),   # biSizeImage
        0,           # biXPelsPerMeter
        0,           # biYPelsPerMeter
        16,          # biClrUsed
        16,          # biClrImportant
    )

    dst_path.parent.mkdir(parents=True, exist_ok=True)
    dst_path.write_bytes(bmp_header + dib_header + palette_bytes + rows)
    opaque_count = sum(1 for k in alpha_mask if k)
    print(f"[+] Wrote {dst_path} ({file_size} bytes, {opaque_count}/1024 opaque px, 16-color 4bpp BMP)")


def main() -> int:
    if len(sys.argv) != 3:
        print(f"Usage: {sys.argv[0]} <input.gif> <output.bmp>", file=sys.stderr)
        return 1
    build_nds_icon_bmp(Path(sys.argv[1]), Path(sys.argv[2]))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
