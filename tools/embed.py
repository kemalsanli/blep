#!/usr/bin/env python3
"""Write a file as a C byte array: embed.py INPUT NAME > OUTPUT.h"""

import sys


def main() -> None:
    path, name = sys.argv[1], sys.argv[2]
    data = open(path, "rb").read()
    out = [f"/* Generated from {path} by tools/embed.py; do not edit. */",
           "#include <stddef.h>",
           f"static const unsigned char {name}[] = {{"]
    for i in range(0, len(data), 16):
        out.append("  " + ", ".join(f"0x{b:02x}" for b in data[i:i + 16]) + ",")
    out.append("};")
    out.append(f"static const size_t {name}_size = {len(data)};")
    sys.stdout.write("\n".join(out) + "\n")


if __name__ == "__main__":
    main()
