#!/usr/bin/env python3
"""Tests of tools/release.py: what .github/workflows/release.yml relies on.

    python3 tests/test_release.py
"""

import contextlib
import hashlib
import io
import json
import os
import shutil
import struct
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "tools"))
import release  # noqa: E402

LOG = """# Changes

## 0.13.0 (2027-01-05)

New. See [the API](docs/API.md#jobs), [status](README.md#status), [there](https://example.com/a).

## 0.12.0 (2026-12-24)

Old.
"""


def elf(build_id, code=b"code", notes=1):
    """A small ELF file with `notes` build IDs."""
    note = struct.pack("<III", 4, len(build_id), 3) + b"GNU\0" + build_id
    head = b"\x7fELF\x02\x01\x01" + bytes(9) + struct.pack("<HHIQQQIHHHHHH", 3, 62, 1, 0, 0, 64, 0, 64, 0, 0, 64, notes, 0)
    start = 64 + 64 * notes
    table = b"".join(struct.pack("<IIQQQQIIQQ", 0, 7, 0, 0, start + n * len(note), len(note), 0, 0, 4, 0)
                     for n in range(notes))
    return head + table + note * notes + code


def stops(fn, *args):
    try:
        fn(*args)
    except SystemExit as e:
        return str(e.code)
    raise AssertionError(f"{fn.__name__} did not stop")


def test_compare():
    a, b = elf(b"a" * 16), elf(b"b" * 16)
    assert a != b and release.without_build_id(a) == release.without_build_id(b)
    assert release.without_build_id(a) != release.without_build_id(elf(b"a" * 16, b"c0de"))
    assert len(release.without_build_id(a)) == len(a)
    assert "build ID" in stops(release.without_build_id, elf(b"", notes=0))
    assert "build ID" in stops(release.without_build_id, elf(b"a" * 16, notes=2))
    assert "ELF" in stops(release.without_build_id, b"<html>" + bytes(100))


def test_notes():
    text = release.notes(b"file", "0.13.0")
    base = release.REPO + "/blob/v0.13.0/"
    for part in (f"]({base}docs/API.md#jobs)", f"]({base}README.md#status)", "](https://example.com/a)",
                 "blep_v0.13.0.elf", hashlib.sha256(b"file").hexdigest()):
        assert part in text, (part, text)
    assert "Old." not in text and "Old." in release.notes(b"file", "0.12.0")
    assert "0.14.0" in stops(release.notes, b"file", "0.14.0")


def said(fn, *args):
    out = io.StringIO()
    with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
        rc = fn(*args)
    return rc, out.getvalue()


def put(version, date):
    with open(release.path("payloads.json"), "w", encoding="utf-8") as f:
        json.dump(release.catalog(version, date, "0" * 64), f)


def test_the_last_one_out_may_be_older():
    put("0.12.0", "2026-12-24")
    for version in ("0.12.0", "0.13.0"):
        rc, text = said(release.check, version)
        assert rc == 0 and "out is 0.12.0" in text, (version, rc, text)
    put("0.13.0", "2027-01-05")
    assert said(release.check, "0.13.0")[0] == 0
    assert said(release.check, "0.12.0")[0] == 1            # newer than the source
    put("0.12.0", "2026-12-25")
    assert said(release.check, "0.13.0")[0] == 1            # another date than in CHANGELOG.md
    put("0.11.0", "2026-12-20")
    assert said(release.check, "0.13.0")[0] == 1            # not in CHANGELOG.md
    put("0.12.0", "2026-12-24")
    assert said(release.check, "0.14.0")[0] == 1            # the source's own version is not in it


def main():
    failed = 0
    tests = [(name, fn) for name, fn in globals().items() if name.startswith("test_")]
    real = release.ROOT
    for name, fn in tests:
        release.ROOT = tempfile.mkdtemp(prefix="blep-release-")
        try:
            with open(os.path.join(release.ROOT, "CHANGELOG.md"), "w", encoding="utf-8") as f:
                f.write(LOG)
            shutil.copy(os.path.join(real, "icons.json"), release.ROOT)
            shutil.copytree(os.path.join(real, "web"), os.path.join(release.ROOT, "web"))
            fn()
            print("ok  ", name)
        except (Exception, SystemExit) as e:  # noqa: BLE001
            failed += 1
            print("FAIL", name, type(e).__name__, e)
        finally:
            shutil.rmtree(release.ROOT, ignore_errors=True)
    print(f"{len(tests) - failed}/{len(tests)} passed")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
