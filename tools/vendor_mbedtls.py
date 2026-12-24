#!/usr/bin/env python3
"""Vendors mbedTLS from a release tarball, or checks the vendored copy.

Only what blep's build needs is kept: library/*.c, library/*.h, include/ and
LICENSE. third_party/mbedtls/MANIFEST.json records the release, the
tarball's sha256 and the sha256 of every file kept, so the copy can be
compared with the release at any time. Nothing here downloads.

    python3 tools/vendor_mbedtls.py mbedtls-3.6.8.tar.bz2 <its sha256>
    python3 tools/vendor_mbedtls.py --check
"""

import hashlib
import json
import os
import re
import shutil
import sys
import tarfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEST = os.path.join(ROOT, "third_party", "mbedtls")
MANIFEST = os.path.join(DEST, "MANIFEST.json")
KEEP = re.compile(r"^(LICENSE|library/[^/]+\.[ch]|include/.+\.h)$")


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def check():
    with open(MANIFEST) as f:
        manifest = json.load(f)
    bad = [name for name, digest in manifest["files"].items()
           if not os.path.isfile(os.path.join(DEST, name)) or
           sha256(os.path.join(DEST, name)) != digest]
    extra = []
    for base, _, names in os.walk(DEST):
        for n in names:
            rel = os.path.relpath(os.path.join(base, n), DEST)
            if rel != "MANIFEST.json" and rel not in manifest["files"]:
                extra.append(rel)
    for name in bad:
        print(f"changed or missing: {name}")
    for name in extra:
        print(f"not in the manifest: {name}")
    if bad or extra:
        return 1
    print(f"mbedTLS {manifest['version']}: {len(manifest['files'])} files match the manifest")
    return 0


def vendor(tarball, expected):
    digest = sha256(tarball)
    if digest != expected.lower():
        print(f"sha256 of {tarball} is {digest}, expected {expected}")
        return 1
    files = {}
    if os.path.isdir(DEST):
        shutil.rmtree(DEST)
    with tarfile.open(tarball) as tar:
        top = None
        for member in tar:
            if not member.isfile():
                continue
            first, _, rel = member.name.partition("/")
            top = top or first
            if first != top or not KEEP.match(rel):
                continue
            out = os.path.join(DEST, rel)
            os.makedirs(os.path.dirname(out), exist_ok=True)
            with tar.extractfile(member) as src, open(out, "wb") as dst:
                shutil.copyfileobj(src, dst)
            files[rel] = sha256(out)
    version = re.sub(r"^mbedtls-", "", top or "")
    manifest = {
        "name": "mbedtls",
        "version": version,
        "source": ("https://github.com/Mbed-TLS/mbedtls/releases/download/"
                   f"mbedtls-{version}/mbedtls-{version}.tar.bz2"),
        "sha256": digest,
        "license": "Apache-2.0 OR GPL-2.0-or-later",
        "kept": "LICENSE, library/*.c, library/*.h, include/**/*.h",
        "files": dict(sorted(files.items())),
    }
    with open(MANIFEST, "w") as f:
        json.dump(manifest, f, indent=1)
        f.write("\n")
    print(f"vendored mbedTLS {version}: {len(files)} files")
    return 0


def main():
    if sys.argv[1:] == ["--check"]:
        return check()
    if len(sys.argv) != 3:
        print(__doc__)
        return 2
    return vendor(sys.argv[1], sys.argv[2])


if __name__ == "__main__":
    sys.exit(main())
