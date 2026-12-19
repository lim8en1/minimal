#!/usr/bin/env python3
"""Generates plugins/client/logo/wordmark_art.hpp: the `wordmark` logo style.

The wordmark is `# minimal` plus a baseline cursor bar, set in the Iceland
typeface (Google Fonts, SIL Open Font License 1.1), slanted right and drawn in
Unicode braille (U+2800 block: 2x4 dots per cell) -- braille keeps the font's
thin strokes that half-block characters lose at these sizes. The font is not
part of the repository; pass the path to Iceland-Regular.ttf.

Each size records its rows (every row padded to one width), that width in
cells, and the cell column where the `#` ends: the plugin colours cells
[0, hash_end) apart from the rest.

Usage:
  generate_logo_wordmark.py FONT [--out PATH]

Needs Pillow.
"""
import argparse
import os
import sys

from PIL import Image, ImageDraw, ImageFont

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_OUT = os.path.join(ROOT, "plugins", "client", "logo", "wordmark_art.hpp")

# The look the art was approved at; changing any of these changes the logo.
TEXT = "# minimal"
HASH = "#"
ROWS = (8, 6, 4)     # braille rows per size, largest first: the plugin's order
SHEAR = 0.21         # x-shift per pixel of height: tops lean right (see shear())
THRESHOLD = 0.3      # a dot is set when its sub-pixel's mean coverage exceeds this
X_SCALE = 0.9        # horizontal squeeze after the cell aspect correction

# Rendering scale: large enough that the downsampling, not the rasterizer,
# decides every dot.
FONT_PX = 400
PAD_PX = 20
# The cursor bar after the text, in font-size units: gap, thickness, end.
BAR_GAP = 0.06
BAR_HEIGHT = 0.06
BAR_END = 0.42

# A terminal cell is about twice as tall as wide; a braille cell is 2x4 dots.
CELL_W_PX = 40
CELL_H_PX = 2 * CELL_W_PX
DOTS_X, DOTS_Y = 2, 4
# (dot row, dot column) -> bit, per the Unicode braille pattern numbering.
DOT_BITS = ((0, 0, 0x01), (1, 0, 0x02), (2, 0, 0x04), (0, 1, 0x08),
            (1, 1, 0x10), (2, 1, 0x20), (3, 0, 0x40), (3, 1, 0x80))
BRAILLE_BASE = 0x2800


def draw(font, text, with_bar):
    """`text` rendered white on black at the full-size origin."""
    ascent, descent = font.getmetrics()
    width = int(font.getlength(TEXT)) + FONT_PX
    img = Image.new("L", (width, ascent + descent + 2 * PAD_PX), 0)
    canvas = ImageDraw.Draw(img)
    canvas.text((PAD_PX, PAD_PX), text, font=font, fill=255)
    if with_bar:
        end = PAD_PX + font.getlength(TEXT)
        baseline = PAD_PX + ascent
        canvas.rectangle([end + FONT_PX * BAR_GAP, baseline - FONT_PX * BAR_HEIGHT,
                          end + FONT_PX * BAR_END, baseline], fill=255)
    return img


def shear(img):
    # AFFINE maps an OUTPUT pixel (x, y) to the input (x + SHEAR*y + c, y):
    # with c = -SHEAR*height the top row moves right by SHEAR*height and the
    # bottom row stays put -- a right lean, nothing cut off on the left.
    height = img.height
    offset = SHEAR * height
    return img.transform((img.width + int(offset), height), Image.AFFINE,
                         (1, SHEAR, -offset, 0, 1, 0), resample=Image.BILINEAR)


def dot_grid(img, box, rows):
    """The dot matrix of `img` cropped to `box`, scaled to `rows` braille rows."""
    img = img.crop(box)
    dot_w = CELL_W_PX / DOTS_X
    dot_h = CELL_H_PX / DOTS_Y
    dots_tall = rows * DOTS_Y
    scale = dots_tall * dot_h / img.height
    img = img.resize((max(1, int(img.width * scale * X_SCALE)), int(dots_tall * dot_h)),
                     Image.LANCZOS)
    dots_wide = int(img.width / dot_w) + 1
    pixels = img.load()
    grid = [[False] * dots_wide for _ in range(dots_tall)]
    for gy in range(dots_tall):
        for gx in range(dots_wide):
            total = count = 0
            for y in range(int(gy * dot_h), int((gy + 1) * dot_h)):
                for x in range(int(gx * dot_w), min(int((gx + 1) * dot_w), img.width)):
                    total += pixels[x, y]
                    count += 1
            grid[gy][gx] = bool(count) and total / (255 * count) > THRESHOLD
    return grid


def to_cells(grid, rows):
    """One list of cells per row: a braille character, or a space for no dots."""
    dots_wide = len(grid[0])

    def dot(y, x):
        return y < len(grid) and x < dots_wide and grid[y][x]

    out = []
    for row in range(rows):
        cells = []
        for col in range(0, dots_wide, DOTS_X):
            bits = sum(bit for dy, dx, bit in DOT_BITS if dot(row * DOTS_Y + dy, col + dx))
            cells.append(chr(BRAILLE_BASE + bits) if bits else " ")
        out.append(cells)
    return out


def render(font, rows):
    full = shear(draw(font, TEXT, with_bar=True))
    # The `#` alone, through the same transform and the SAME crop box, so its
    # cells line up with the full art's.
    hash_only = shear(draw(font, HASH, with_bar=False))
    box = full.getbbox()
    cells = to_cells(dot_grid(full, box, rows), rows)
    hash_cells = to_cells(dot_grid(hash_only, box, rows), rows)

    # Trailing blank columns trimmed across the whole block, every row then
    # padded to that one width.
    width = max((len(r) - next((i for i, c in enumerate(reversed(r)) if c != " "), len(r))
                 for r in cells), default=0)
    lines = ["".join(r[:width]).ljust(width) for r in cells]

    hash_end = 1 + max(i for r in hash_cells for i, c in enumerate(r) if c != " ")
    # The colour split is per cell, so no cell may hold dots of both the `#`
    # and the word: the column after the `#` must be blank in every row.
    if any(line[hash_end] != " " for line in lines):
        sys.exit(f"{rows} rows: the '#' touches the word at column {hash_end}")
    return lines, width, hash_end


def cpp_string(line):
    # Braille is outside the basic source character set: emit it as UTF-8
    # verbatim (the sources are UTF-8), escaping nothing else -- the art holds
    # only spaces and U+2800..U+28FF.
    assert all(c == " " or BRAILLE_BASE <= ord(c) <= BRAILLE_BASE + 0xFF for c in line)
    return f'"{line}"'


def header(font_name, sizes):
    out = [
        "#pragma once",
        "",
        "// GENERATED by scripts/generate_logo_wordmark.py -- do not edit by hand;",
        f"// rerun the script against {font_name} instead.",
        "//",
        "// The `wordmark` logo: `# minimal_` derived from the Iceland typeface",
        "// (Copyright (c) 2011, Cyreal, www.cyreal.org; SIL Open Font License 1.1,",
        "// https://openfontlicense.org), slanted and drawn in braille.",
        "",
        "#include <cstddef>",
        "#include <span>",
        "#include <string_view>",
        "",
        "namespace minimal::logo {",
        "",
        "struct WordmarkArt {",
        "    std::span<const std::string_view> rows;  // UTF-8, every row `width` cells",
        "    std::size_t width;                       // display columns",
        "    std::size_t hash_end;                    // cells [0, hash_end) are the '#'",
        "};",
        "",
        "// NOLINTBEGIN(readability-magic-numbers): measured from the generated art",
    ]
    for rows, (lines, _, _) in sizes.items():
        out.append(f"inline constexpr std::string_view kWordmark{rows}Rows[] = {{")
        out.extend(f"    {cpp_string(line)}," for line in lines)
        out.append("};")
        out.append("")
    out.append("// Largest first.")
    out.append("inline constexpr WordmarkArt kWordmarkSizes[] = {")
    for rows, (_, width, hash_end) in sizes.items():
        out.append(f"    {{kWordmark{rows}Rows, {width}, {hash_end}}},")
    out.append("};")
    out.append("// NOLINTEND(readability-magic-numbers)")
    out.append("")
    out.append("}  // namespace minimal::logo")
    return "\n".join(out) + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n", 1)[0])
    parser.add_argument("font", help="path to Iceland-Regular.ttf")
    parser.add_argument("--out", default=DEFAULT_OUT, help="header to write")
    args = parser.parse_args()

    font = ImageFont.truetype(args.font, FONT_PX)
    sizes = {rows: render(font, rows) for rows in ROWS}
    with open(args.out, "w", encoding="utf-8") as f:
        f.write(header(os.path.basename(args.font), sizes))
    for rows, (_, width, hash_end) in sizes.items():
        print(f"{rows} rows: {width} cols, '#' ends at {hash_end}")


if __name__ == "__main__":
    main()
