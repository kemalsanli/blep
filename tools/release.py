#!/usr/bin/env python3
"""Writes payloads.json and icons.json: blep as a source for Payload Manager.

    make release                         # build release/blep_v<version>.elf and run this
    python3 tools/release.py <elf> <version> <YYYY-MM-DD>
    python3 tools/release.py --check <version>

The files follow Payload Manager's CUSTOM_REPOSITORIES.md. The ELF itself is not
in the repository: it is the one file of the GitHub release v<version>.
"""

import base64
import datetime
import hashlib
import json
import os
import re
import sys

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
    if have != catalog(version, item["last_update"], item["checksum"]):
        wrong.append(f"payloads.json is not that of {version}: run make release")
    if pictures != icons():
        wrong.append("icons.json is not web/blep.svg: run make release")
    with open(path("CHANGELOG.md"), encoding="utf-8") as f:
        if f"## {version} (" not in f.read():
            wrong.append(f"CHANGELOG.md does not have {version}")
    for line in wrong:
        print("error: " + line, file=sys.stderr)
    if not wrong:
        print(f"release files: {version}, fine")
    return 1 if wrong else 0


def main():
    if len(sys.argv) == 3 and sys.argv[1] == "--check":
        return check(sys.argv[2])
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
    write("payloads.json", catalog(version, date, checksum))
    write("icons.json", icons())
    print(f"{elf}\n  {len(data)} bytes, sha256 {checksum}\npayloads.json, icons.json: v{version}, {date}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
