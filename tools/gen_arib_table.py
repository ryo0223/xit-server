#!/usr/bin/env python3
"""Generate src/core/xit_arib_table.c (JIS X 0208 -> Unicode).

The ARIB STD-B24 "Kanji" set is JIS X 0208; the decoder in src/core/xit_arib.c
needs a row/cell -> Unicode table to turn it into UTF-8.  This script derives
that table from Python's standard `euc_jp` codec, which implements the standard
JIS X 0208-1997 mapping (0x2141 -> U+301C wave dash, 0x2142 -> U+2016,
0x215D -> U+2212).  It writes one uint16 per (row, cell) in row-major order:

    index = (jis_row - 0x21) * 94 + (jis_cell - 0x21)

0 means "not assigned in JIS X 0208".

Usage:
    python3 tools/gen_arib_table.py [--out src/core/xit_arib_table.c]

The standard library only; no network, no third-party packages.
"""
import argparse
import os

ROWS = 94
CELLS = 94
FIRST = 0x21


def build_rows():
    rows = []
    for row in range(FIRST, FIRST + ROWS):
        for cell in range(FIRST, FIRST + CELLS):
            pair = bytes([row + 0x80, cell + 0x80])
            try:
                text = pair.decode("euc_jp")
            except UnicodeDecodeError:
                rows.append(0)
                continue
            if len(text) != 1 or ord(text) > 0xFFFF:
                rows.append(0)
                continue
            rows.append(ord(text))
    return rows


def render(rows):
    mapped = sum(1 for value in rows if value)
    out = []
    out.append("/* xit_arib_table.c - JIS X 0208 -> Unicode, for the ARIB STD-B24 text")
    out.append(" * decoder (xit_arib.c).")
    out.append(" *")
    out.append(" * GENERATED, do not edit by hand. The table was produced from the")
    out.append(" * JIS X 0208 mapping of the Python 3 `euc_jp` codec (the standard")
    out.append(" * JIS X 0208-1997 mapping: 0x2141 -> U+301C, 0x2142 -> U+2016,")
    out.append(" * 0x215D -> U+2212), one uint16 per (row, cell):")
    out.append(" *")
    out.append(" *   index = (jis_row - 0x21) * 94 + (jis_cell - 0x21)")
    out.append(" *   jis_row/cell are the 0x21..0x7E JIS X 0208 row/cell numbers")
    out.append(" *   (add 0x80 to each byte of an EUC-JP pair).")
    out.append(" *")
    out.append(" * 0 means \"not assigned in JIS X 0208\". %d of the %d cells are"
               % (mapped, ROWS * CELLS))
    out.append(" * mapped. Regenerate with tools/gen_arib_table.py. */")
    out.append("")
    out.append("#include <stdint.h>")
    out.append("")
    out.append("const uint16_t xit_arib_jis0208[94u * 94u] = {")
    for start in range(0, len(rows), 16):
        chunk = ", ".join("0x%04X" % value for value in rows[start:start + 16])
        out.append("    " + chunk + ",")
    out.append("};")
    out.append("")
    return "\n".join(out)


def main():
    parser = argparse.ArgumentParser()
    here = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    parser.add_argument("--out", default=os.path.join(here, "src", "core",
                                                      "xit_arib_table.c"))
    args = parser.parse_args()
    rows = build_rows()
    text = render(rows)
    with open(args.out, "w", encoding="utf-8", newline="\n") as handle:
        handle.write(text)
    print("wrote %s (%d bytes, %d/%d mapped)"
          % (args.out, len(text), sum(1 for value in rows if value),
             len(rows)))


if __name__ == "__main__":
    main()
