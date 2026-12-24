#!/usr/bin/env python3
"""Tests of the journal (src/journal.c) on the desktop build: what is written
down, what is not, how large it gets, and what a crash leaves behind.

    python3 tests/test_journal.py ./blep-host
"""

import json
import os
import re
import signal
import sys
import time
import urllib.parse

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from test_host import request  # noqa: E402
from test_library import Setup  # noqa: E402
from test_titles import package, param  # noqa: E402

LINE = re.compile(r"\d{4}-\d\d-\d\d \d\d:\d\d:\d\d \S.*")
MAX = 64 * 1024


def path(s):
    return next(os.path.join(d, "log") for d, _, files in os.walk(s.tmp) if "log" in files)


def text(s):
    status, head, body = request(s, "GET", "/api/log")
    assert status == 200 and head["Content-Type"].startswith("text/plain"), (status, head)
    lines = body.decode().splitlines()
    assert all(LINE.fullmatch(line) for line in lines), lines
    return [line[20:] for line in lines]


def install(s, name, **more):
    return s.call("POST", "/api/install", {"url": s.base + "/" + name, **more})


def wait(s, job, *states):
    end = time.time() + 20
    while time.time() < end:
        got = s.call("GET", f"/api/jobs/{job}")[1]
        if got["state"] in states:
            time.sleep(0.7)     # written by the next look at the jobs
            return got
        time.sleep(0.05)
    raise AssertionError(got)


def test_an_install_takes_two_lines(s):
    s.pages["/a%20game.pkg"] = package("EP0001-CUSA00001_00-0000000000000001", (0x2000, param(en_US="Astro")),
                                       ps5=0x90000)
    s.pages["/a%20game.pkg?key=SECRET"] = s.pages["/a%20game.pkg"]
    status, d = install(s, "a%20game.pkg?key=SECRET")
    assert d["ok"], d
    wait(s, d["ids"][0], "done")
    lines = text(s)
    assert len(lines) == 3 and lines[0].startswith("blep 0.") and "started, firmware" in lines[0], lines
    assert re.fullmatch(r"job 1: Astro, 0\.\d\d GB from 127\.0\.0\.1:\d+, through blep", lines[1]), lines
    assert lines[2] == "job 1 installed", lines


def test_no_keys_in_it(s):
    s.pages["/x.pkg"] = b"no package" * 9000
    for url in (s.base + "/x.pkg?token=SECRET", s.base + "/SECRET/missing.pkg",
                s.base.replace("//", "//user:SECRET@") + "/x.pkg"):
        s.call("POST", "/api/install", {"url": url})
    s.call("POST", "/api/debrid", {"service": "real-debrid", "token": "SECRET SECRET"})
    lines = text(s)
    assert len(lines) > 2 and not any("SECRET" in line for line in lines), lines
    assert any(line.startswith("refused a link to 127.0.0.1:") for line in lines), lines


def test_the_same_again_is_one_line(s):
    for _ in range(30):
        install(s, "missing.pkg")
    lines = text(s)
    assert len(lines) == 3 and "HTTP 404" in lines[1] and lines[2] == "(the same 29 more times)", lines
    assert text(s) == lines, "reading it adds nothing"


def test_it_never_gets_large(s):
    with open(path(s), "a") as f:
        for n in range(2000):
            f.write(f"2026-01-01 00:00:00 filler {n} " + "x" * 20 + "\n")
    s.start()
    assert os.path.getsize(path(s)) <= MAX, os.path.getsize(path(s))
    lines = text(s)
    assert "started" in lines[-1] and lines[-3].startswith("filler 1999"), lines[-3:]
    assert lines[0].startswith("filler") and 300 < len(lines) < 1000, len(lines)
    for n in range(1500):
        install(s, "missing.pkg") if n % 2 else s.call("POST", "/api/install", {"url": "http://127.0.0.1:1/x.pkg"})
        if n % 100 == 0:
            assert os.path.getsize(path(s)) <= MAX
    assert os.path.getsize(path(s)) <= MAX and len(text(s)) > 100


def test_a_line_that_was_cut_off(s):
    """The console went off while the file was written."""
    for end in ("2026-12-23 20:1", "2026-12-23 20:13:58 job 1: Ast", "\0\0\0"):
        with open(path(s), "a") as f:
            f.write(end)
        s.start()
        with open(path(s)) as f:
            lines = f.read().split("\n")
        assert lines[-4] == end and "did not end by itself" in lines[-3] and "started" in lines[-2], lines[-5:]
        os.truncate(path(s), 0)


def test_a_crash_of_a_full_log(s):
    with open(path(s), "w") as f:
        f.write(("2026-01-01 00:00:00 " + "x" * 79 + "\n") * (MAX // 100))
    s.start()
    for n in range(900):
        s.call("POST", "/api/install", {"url": f"http://127.0.0.1:1/{n}.pkg" if n % 2 else s.base + "/missing.pkg"})
    s.proc.send_signal(signal.SIGSEGV)
    s.proc.wait(timeout=20)
    assert os.path.getsize(path(s)) <= MAX, os.path.getsize(path(s))
    with open(path(s)) as f:
        assert "blep crashed" in f.read().splitlines()[-1]


def test_a_run_that_was_cut_off(s):
    s.start()                      # it kills the one before
    lines = text(s)
    assert "did not end by itself" in lines[1] and "started" in lines[2], lines
    request(s, "POST", "/api/quit", None, {"X-Blep-Quit": "1"})
    s.proc.wait(timeout=5)
    s.start()
    lines = text(s)
    assert lines[3] == "blep ended: a newer version takes over" and "started" in lines[4] and len(lines) == 5, lines


def test_a_crash_of_blep(s):
    install(s, "missing.pkg")
    for sig in (signal.SIGSEGV, signal.SIGABRT):
        s.proc.send_signal(sig)
        assert s.proc.wait(timeout=20) == -sig
        s.start()
        lines = text(s)
        crash = [line for line in lines if "crashed" in line][-1]
        assert re.fullmatch(rf"blep crashed: signal {sig:02d} at main[+-]0x[0-9a-f]+, address 0x[0-9a-f]+", crash), lines
        assert "started" in lines[-1] and lines[-2] == crash, lines
    assert "HTTP 404" in lines[1], lines


def test_without_a_place_for_it(s):
    os.remove(path(s))
    folder = path_of_state(s)
    os.mkdir(os.path.join(folder, "log"))
    s.start()
    assert text(s) == [] and install(s, "missing.pkg")[0] == 400
    os.rmdir(os.path.join(folder, "log"))


def path_of_state(s):
    return next(d for d, _, files in os.walk(s.tmp) if any(f.endswith(".pid") for f in files))


def test_other_sites_cannot_read_it(s):
    for headers in ({"Origin": "http://evil.test"}, {"Sec-Fetch-Site": "cross-site"}, {"Host": "evil.test"}):
        status, head, body = request(s, "GET", "/api/log", None, headers)
        assert status == 403 and json.loads(body)["code"] == "own_page", (headers, status)
    assert "Access-Control-Allow-Origin" not in request(s, "GET", "/api/log")[1]
    assert urllib.parse.urlparse(s.base).hostname not in request(s, "GET", "/api")[2].decode().split("features")[1]


TESTS = [v for k, v in list(globals().items()) if k.startswith("test_")]


def main():
    args = sys.argv[1:]
    if not args:
        print(__doc__)
        return 2
    tests = [t for t in TESTS if len(args) < 2 or any(w in t.__name__ for w in args[1:])]
    failed = 0
    for test in tests:
        s = Setup(args[0], BLEP_DOWNLOAD_MS="0")
        try:
            test(s)
        except Exception as e:   # report every test, then fail at the end
            failed += 1
            print(f"FAIL {test.__name__}: {type(e).__name__}: {str(e)[:1200]}")
        else:
            print(f"ok   {test.__name__}")
        finally:
            s.close()
    print(f"{len(tests) - failed}/{len(tests)} passed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
