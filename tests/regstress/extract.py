#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Extract register tables from a Raspberry Pi datasheet PDF into JSON.

    extract.py DATASHEET.pdf OUTPUT.json
"""

import json
import re
import sys

import pdfplumber

HEADING = re.compile(
    r"^([A-Z][A-Za-z0-9_]*): ([A-Z0-9_].*?)(?: Registers?)?,?$")
OFFSET = re.compile(r"^Offsets?\s*:? (0x.+)$")
BITS = re.compile(r"^\d+(:\d+)?$")
TYPES = {"RW", "RO", "WO", "WC", "SC", "RF", "WF", "RWF", "SAC", "-"}


def main(pdf, out):
    regs, cur = [], None
    with pdfplumber.open(pdf) as doc:
        for number, page in enumerate(doc.pages, 1):
            items = [(x["top"], x["text"]) for x in page.extract_text_lines()]
            items += [(t.bbox[1], t.extract()) for t in page.find_tables()]
            for _, item in sorted(items, key=lambda i: i[0]):
                if isinstance(item, str):
                    if m := OFFSET.match(item):
                        if cur:
                            cur["offsets"] = m[1]
                    elif m := HEADING.match(item):
                        cur = {"block": m[1], "name": m[2], "page": number,
                               "offsets": None, "fields": []}
                        regs.append(cur)
                    continue
                if not cur:
                    continue
                for row in item:
                    cells = [c for c in row if c is not None]
                    if (len(cells) >= 3 and BITS.match(cells[0] or "")
                            and cells[-2] in TYPES):
                        cur["fields"].append([cells[0], cells[-2], cells[-1]])
    regs = [r for r in regs if r["offsets"] and r["fields"]]
    with open(out, "w") as f:
        json.dump(regs, f, indent=1)
    print(f"{out}: {len(regs)} register descriptions")


if __name__ == "__main__":
    main(*sys.argv[1:])
