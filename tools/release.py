#!/usr/bin/env python3
"""Writes payloads.json and icons.json: blep as a source for Payload Manager.

    make release                         # build release/blep_v<version>.elf and run this
    python3 tools/release.py <elf> <version> <YYYY-MM-DD>
    python3 tools/release.py --check <version>
    python3 tools/release.py --notes <elf> <version>    # the text of the release
    python3 tools/release.py --compare <elf> <elf>      # the same but for the build ID?
    python3 tools/release.py --download                 # get what payloads.json names, and check it

The files follow Payload Manager's CUSTOM_REPOSITORIES.md. The ELF itself is not
in the repository: it is the one file of the GitHub release v<version>. While the
next version is being made, payloads.json still names the last one that is out;
.github/workflows/release.yml writes it when a release is published.
"""

import base64
import datetime
import hashlib
import json
import os
import re
import struct
import sys
import urllib.request

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
REPO = "https://github.com/kemalsanli/blep"
ICON_MAX = 12288                 # characters of a data URI, Payload Manager's limit


def path(name):
    return os.path.join(ROOT, name)


def catalog(version, date, checksum):
    name = f"blep_v{version}.elf"
    return {
        "name": "blep",
        "icons_url": "icons.json",
        "payloads": [{
            "id": "blep",
            "name": "blep",
            "filename": name,
            "url": f"{REPO}/releases/download/v{version}/{name}",
            "source": f"{REPO}/releases",
            "description": "Installs PKG files from a link: from your phone, your file server or the TV. "
                           "Web page on port 2537. Needs kstuff for fake packages.",
            "last_update": date,
            "version": f"v{version}",
            "category": "Utilities & Tools",
            "checksum": checksum,
            "author": "Kemal Sanlı",
            "icon_key": "blep",
        }],
    }


def icons():
    with open(path("web/blep.svg"), "rb") as f:
        uri = "data:image/svg+xml;base64," + base64.b64encode(f.read()).decode()
    if len(uri) > ICON_MAX:
        sys.exit(f"error: the icon has {len(uri)} characters, {ICON_MAX} are allowed")
    return {"icons": {"blep": uri}}


def write(name, value):
    with open(path(name), "w", encoding="utf-8") as f:
        json.dump(value, f, indent=2, ensure_ascii=False)
        f.write("\n")


def changelog():
    """[(version, date, text)], the newest first."""
    with open(path("CHANGELOG.md"), encoding="utf-8") as f:
        parts = re.split(r"^## (\S+) \((\d{4}-\d\d-\d\d)\)\n", f.read(), flags=re.M)
    return [(parts[n], parts[n + 1], parts[n + 2].strip()) for n in range(1, len(parts), 3)]


def number(version):
    return [int(n) for n in version.split(".")]


def notes(elf, version):
    """The release's text: its part of CHANGELOG.md, and how to get it."""
    text = next((t for v, _, t in changelog() if v == version), None)
    if text is None:
        sys.exit(f"error: CHANGELOG.md does not have {version}")

    def absolute(m):
        where = f"{REPO}/blob/v{version}/{m.group(1)}"
        return f"]({where.replace('/README.md', '#readme', 1) if m.group(1) == 'README.md' else where})"
    text = re.sub(r"\]\((?!https?:|#)([^)]+)\)", absolute, text)
    name = f"blep_v{version}.elf"
    return f"""{text}

**Install:** in Payload Manager add the source
`https://raw.githubusercontent.com/kemalsanli/blep/main/payloads.json`,
or send `{name}` to the ELF loader on port 9021.

SHA-256 of {name}: `{hashlib.sha256(elf).hexdigest()}`
"""


def without_build_id(elf):
    """The file with its build ID zeroed: that is a hash over things that are
    not in the file any more, such as the compiler's version."""
    if elf[:6] != b"\x7fELF\x02\x01":
        sys.exit("error: not a 64-bit ELF file")
    table, = struct.unpack_from("<Q", elf, 40)
    size, count = struct.unpack_from("<HH", elf, 58)
    out, found = bytearray(elf), 0
    for n in range(count):
        kind, _, _, start, length = struct.unpack_from("<IQQQQ", elf, table + n * size + 4)
        note = elf[start:start + length]
        if kind == 7 and note[4:8] == struct.pack("<I", length - 16) and note[8:16] == b"\x03\0\0\0GNU\0":
            out[start + 16:start + length] = bytes(length - 16)
            found += 1
    if found != 1:
        sys.exit("error: there is no build ID, or more than one")
    return bytes(out)


def download():
    """Does what Payload Manager does with payloads.json."""
    with open(path("payloads.json"), encoding="utf-8") as f:
        item = json.load(f)["payloads"][0]
    with urllib.request.urlopen(item["url"], timeout=60) as r:
        found = hashlib.sha256(r.read()).hexdigest()
    good = found == item["checksum"]
    print(f'{item["url"]}: ' + ("as in payloads.json" if good else f"error: sha256 {found}, not {item['checksum']}"))
    return int(not good)


def check(version):
    """What is in the repository fits together; the ELF is not needed."""
    with open(path("payloads.json"), encoding="utf-8") as f:
        have = json.load(f)
    with open(path("icons.json"), encoding="utf-8") as f:
        pictures = json.load(f)
    item = have["payloads"][0]
    wrong = []
    if not re.fullmatch(r"[0-9a-f]{64}", item["checksum"]):
        wrong.append("payloads.json: the checksum is not a sha256")
    out = item["version"][1:]
    versions = {v: date for v, date, _ in changelog()}
    if out not in versions or number(out) > number(version):
        wrong.append(f"payloads.json names {out}, which is not in CHANGELOG.md or newer than {version}")
    elif have != catalog(out, versions[out], item["checksum"]):
        wrong.append(f"payloads.json is not that of {out}, or not of its date in CHANGELOG.md: run make release")
    if pictures != icons():
        wrong.append("icons.json is not web/blep.svg: run make release")
    if version not in versions:
        wrong.append(f"CHANGELOG.md does not have {version}")
    for line in wrong:
        print("error: " + line, file=sys.stderr)
    if not wrong:
        print(f"release files: {version}, fine; out is {out}")
    return 1 if wrong else 0


def main():
    if len(sys.argv) == 3 and sys.argv[1] == "--check":
        return check(sys.argv[2])
    if sys.argv[1:] == ["--download"]:
        return download()
    if len(sys.argv) == 4 and sys.argv[1] == "--notes":
        with open(sys.argv[2], "rb") as f:
            print(notes(f.read(), sys.argv[3]), end="")
        return 0
    if len(sys.argv) == 4 and sys.argv[1] == "--compare":
        files = []
        for name in sys.argv[2:]:
            with open(name, "rb") as f:
                files.append(without_build_id(f.read()))
        print("the same but for the build ID" if files[0] == files[1] else "error: the two files differ")
        return int(files[0] != files[1])
    if len(sys.argv) != 4:
        print(__doc__)
        return 2
    elf, version, date = sys.argv[1:]
    datetime.date.fromisoformat(date)
    with open(elf, "rb") as f:
        data = f.read()
    if data[:4] != b"\x7fELF" or version.encode() not in data:
        sys.exit(f"error: {elf} is not blep {version}")
    checksum = hashlib.sha256(data).hexdigest()
    with open(path("payloads.json"), encoding="utf-8") as f:
        out = json.load(f)["payloads"][0]["version"][1:]
    if number(out) > number(version):
        sys.exit(f"error: payloads.json names {out} already, which is newer than {version}")
    write("payloads.json", catalog(version, date, checksum))
    write("icons.json", icons())
    print(f"{elf}\n  {len(data)} bytes, sha256 {checksum}\npayloads.json, icons.json: v{version}, {date}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
