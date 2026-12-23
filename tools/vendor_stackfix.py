#!/usr/bin/env python3
"""Vendors stackfix from a checkout, or checks the vendored copy.

third_party/stackfix/MANIFEST.json records the version, the commit and the
sha256 of every file. Nothing here downloads.

    python3 tools/vendor_stackfix.py <checkout of ps5-captcha-research>
    python3 tools/vendor_stackfix.py --check
"""

import hashlib
import json
import os
import re
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEST = os.path.join(ROOT, "third_party", "stackfix")
MANIFEST = os.path.join(DEST, "MANIFEST.json")
FILES = {
    "LICENSE": "LICENSE",
    "stackfix.c": "stackfix/src/stackfix.c",
    "stackfix.h": "stackfix/src/stackfix.h",
    "stackfix_ps5.c": "stackfix/src/stackfix_ps5.c",
    "stackfix_ps5.h": "stackfix/src/stackfix_ps5.h",
}


def sha256(path):
    with open(path, "rb") as f:
        return hashlib.sha256(f.read()).hexdigest()


def check():
    with open(MANIFEST) as f:
        manifest = json.load(f)
    bad = [n for n, digest in manifest["files"].items()
           if not os.path.isfile(os.path.join(DEST, n)) or sha256(os.path.join(DEST, n)) != digest]
    extra = [n for n in os.listdir(DEST) if n != "MANIFEST.json" and n not in manifest["files"]]
    for name in bad:
        print(f"changed or missing: {name}")
    for name in extra:
        print(f"not in the manifest: {name}")
    if bad or extra:
        return 1
    print(f"stackfix {manifest['version']}: {len(manifest['files'])} files match the manifest")
    return 0


def vendor(checkout):
    def git(*args):
        return subprocess.run(["git", "-C", checkout, *args], check=True, capture_output=True, text=True).stdout.strip()

    if git("status", "--porcelain", "--", *FILES.values()):
        print("the checkout has changes that are not committed")
        return 1
    os.makedirs(DEST, exist_ok=True)
    for name, source in FILES.items():
        shutil.copyfile(os.path.join(checkout, source), os.path.join(DEST, name))
    with open(os.path.join(DEST, "stackfix.h")) as f:
        version = re.search(r'STACKFIX_VERSION "([^"]+)"', f.read()).group(1)
    manifest = {
        "name": "stackfix",
        "version": version,
        "source": "https://github.com/kemalsanli/ps5-captcha-research",
        "commit": git("rev-parse", "HEAD"),
        "license": "MIT",
        "files": {name: sha256(os.path.join(DEST, name)) for name in sorted(FILES)},
    }
    with open(MANIFEST, "w") as f:
        json.dump(manifest, f, indent=1)
        f.write("\n")
    return check()


if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit(__doc__.strip())
    sys.exit(check() if sys.argv[1] == "--check" else vendor(sys.argv[1]))
