#!/usr/bin/env python3
"""Tests of the browser switch (src/browser.c) on the desktop build.

The simulated browser is a folder: each file is a web process, named after
its pid, and its content is the memory of its JavaScript engine (see
platform_host.c). The tests look at the bytes, not at what blep says.

    python3 tests/test_browser.py ./blep-host
"""

import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from test_host import free_port, request, wait_port  # noqa: E402

SIGNATURE = bytes.fromhex(
    "488b45884885c00f8449010000837804000f843f010000488b4590"
    "4885c0743e837804007438807dc800c6459840752e488b4db84885c97413"
    "8b45cc3b4104730b48837db0000f84")
JUMPS = (31, 37)
STOCK = bytes((0x3e, 0x38))
CHANGED = bytes((0x06, 0x00))
SITE_403 = 0x12c39ce
SIZE = 0x1400000


class Console:
    """A blep with its own state folder and browser."""

    def __init__(self, binary, **env):
        self.binary = os.path.abspath(binary)
        self.tmp = tempfile.mkdtemp(prefix="blep-browser-")
        self.dir = os.path.join(self.tmp, "browser")
        self.log = os.path.join(self.tmp, "blep.log")
        os.mkdir(self.dir)
        self.state = os.path.join(self.tmp, "state")
        os.mkdir(self.state)
        self.env = env
        self.start()

    def start(self):
        env = dict(os.environ, TMPDIR=self.state, BLEP_BROWSER_DIR=self.dir)
        env.update(self.env)
        for attempt in range(3):   # another program can take the free port first
            self.port = free_port()
            with open(self.log, "ab") as out:
                self.proc = subprocess.Popen([self.binary, str(self.port)], stdout=out,
                                             stderr=subprocess.STDOUT, env=env)
            try:
                wait_port(self.port)
            except RuntimeError:
                if self.proc.poll() is None or attempt == 2:
                    raise
            else:
                return

    def stop(self):
        self.proc.terminate()
        self.proc.wait(timeout=5)

    def close(self):
        if self.proc.poll() is None:
            self.proc.kill()
            self.proc.wait(timeout=5)
        shutil.rmtree(self.tmp, ignore_errors=True)

    def api(self, method="GET", body=None, raw=None):
        data = raw if raw is not None else json.dumps(body) if body is not None else None
        status, _, out = request(self, method, "/api/browser", data,
                                 {"Content-Type": "application/json"} if data else {})
        return status, json.loads(out)

    def switch(self, on):
        status, res = self.api("POST", {"on": on})
        assert status == 200 and res["ok"] and res["on"] is on, (status, res)
        return res

    def process(self, pid, site=SITE_403, size=SIZE, late=False):
        """A web process; with late set, its engine is not there yet."""
        path = os.path.join(self.dir, str(pid))
        with open(path + ".new", "wb") as f:
            if not late:
                f.truncate(size)
                if site is not None:
                    f.seek(site)
                    f.write(SIGNATURE)
        os.replace(path + ".new", path)
        return path

    def jumps(self, pid, site=SITE_403):
        with open(os.path.join(self.dir, str(pid)), "rb") as f:
            f.seek(site)
            code = f.read(len(SIGNATURE))
        assert all(code[i] == SIGNATURE[i] for i in range(len(code)) if i not in JUMPS), code.hex()
        return bytes(code[i] for i in JUMPS)

    def wait_jumps(self, pid, want, site=SITE_403, timeout=5.0):
        end = time.time() + timeout
        while self.jumps(pid, site) != want:
            assert time.time() < end, (pid, self.jumps(pid, site).hex(), self.api()[1], self.text())
            time.sleep(0.01)

    def wait_state(self, want, timeout=5.0):
        end = time.time() + timeout
        while True:
            res = self.api()[1]
            if res["state"] == want:
                return res
            assert time.time() < end, (want, res, self.text())
            time.sleep(0.02)

    def wait_gone(self, path, timeout=5.0):
        end = time.time() + timeout
        while os.path.exists(path):
            assert time.time() < end, (path, self.text())
            time.sleep(0.02)

    def text(self):
        with open(self.log, errors="replace") as f:
            return f.read()


def test_off_by_default(c):
    c.process(100)
    time.sleep(0.5)
    status, res = c.api()
    assert status == 200 and res == {
        "ok": True, "needed": True, "on": False, "state": "off", "engine": None,
        "changed": 0, "unsupported": 0, "failed": 0}, res
    assert c.jumps(100) == STOCK
    assert not os.path.exists(os.path.join(c.state, "browser"))
    features = json.loads(request(c, "GET", "/api")[2])["features"]
    assert "browser-fix" in features, features
    spec = json.loads(request(c, "GET", "/api/openapi.json")[2])
    assert set(spec["paths"]["/api/browser"]) >= {"get", "post"}


def test_on_and_off(c):
    c.process(100)
    c.switch(True)
    c.wait_jumps(100, CHANGED)
    res = c.wait_state("active")
    assert res["changed"] == 1 and res["engine"] == "4.03, 4.50, 4.51", res
    # Exactly the two bytes: everything else is as it was.
    with open(os.path.join(c.dir, "100"), "rb") as f:
        data = f.read()
    want = bytearray(SIZE)
    want[SITE_403:SITE_403 + len(SIGNATURE)] = SIGNATURE
    want[SITE_403 + JUMPS[0]], want[SITE_403 + JUMPS[1]] = CHANGED
    assert data == bytes(want)
    # A process that starts later, first without its engine.
    os.unlink(os.path.join(c.dir, "100"))
    c.process(101, late=True)
    c.wait_state("waiting")
    c.process(100)
    c.wait_jumps(100, CHANGED)
    time.sleep(0.2)
    c.process(101)
    c.wait_jumps(101, CHANGED)
    c.switch(False)
    c.wait_jumps(100, STOCK)
    c.wait_jumps(101, STOCK)
    assert c.wait_state("off")["on"] is False
    c.process(102)
    time.sleep(0.3)
    assert c.jumps(102) == STOCK


def test_setting_is_kept(c):
    path = os.path.join(c.state, "browser")
    c.switch(True)
    with open(path) as f:
        assert f.read() == "on\n"
    c.stop()
    c.process(100)
    c.start()
    c.wait_jumps(100, CHANGED)
    assert c.api()[1]["on"] is True
    c.switch(False)
    assert not os.path.exists(path)
    c.wait_jumps(100, STOCK)
    c.stop()
    c.start()
    time.sleep(0.3)
    assert c.api()[1]["on"] is False and c.jumps(100) == STOCK


def test_damaged_setting_is_off(c):
    c.stop()
    for text in ("", "o", "off\n", "\0\0\0\0", "ON\n", "x" * 5000):
        with open(os.path.join(c.state, "browser"), "w") as f:
            f.write(text)
        c.start()
        assert c.api()[1]["on"] is False, text[:10]
        c.stop()
    c.start()


def test_setting_that_cannot_be_saved(c):
    os.mkdir(os.path.join(c.state, "browser"))   # a file cannot replace it
    c.process(100)
    status, res = c.api("POST", {"on": True})
    assert status == 409 and res["code"] == "browser" and "save" in res["error"], (status, res)
    time.sleep(0.2)
    assert c.api()[1]["on"] is False and c.jumps(100) == STOCK
    os.rmdir(os.path.join(c.state, "browser"))
    c.switch(True)
    c.wait_jumps(100, CHANGED)


def test_off_that_cannot_be_saved(c):
    c.process(100)
    c.switch(True)
    c.wait_jumps(100, CHANGED)
    path = os.path.join(c.state, "browser")
    os.unlink(path)
    os.mkdir(path)   # unlink() refuses a folder
    status, res = c.api("POST", {"on": False})
    assert status == 409 and res["code"] == "browser" and "save" in res["error"], (status, res)
    assert c.api()[1]["on"] is True
    c.wait_jumps(100, CHANGED)
    os.rmdir(path)
    c.switch(False)
    c.wait_jumps(100, STOCK)


def test_off_answers_when_it_is_done(c):
    """The answer to off comes when the pages are as shipped, so that a blep
    that is replaced right after it leaves nothing behind."""
    for k in range(20):
        c.process(100)
        c.switch(True)
        c.wait_jumps(100, CHANGED)
        res = c.switch(False)
        assert c.jumps(100) == STOCK and res["state"] == "off", res


def test_off_that_does_not_reach_a_page(c):
    path = c.process(100)
    c.switch(True)
    c.wait_jumps(100, CHANGED)
    os.chmod(path, 0o444)
    if os.access(path, os.W_OK):
        return   # root writes anyway
    res = c.switch(False)
    assert res["state"] == "restoring" and c.jumps(100) == CHANGED, res
    time.sleep(1.5)
    assert c.api()[1]["state"] == "restoring"
    # A blep that ends now must find the page again, so off is not saved yet.
    setting = os.path.join(c.state, "browser")
    assert os.path.exists(setting)
    os.chmod(path, 0o644)
    c.wait_state("off")
    assert c.jumps(100) == STOCK
    c.wait_gone(setting)
    # ... and one that ends is no longer waited for.
    c.switch(True)
    c.wait_jumps(100, CHANGED)
    os.chmod(path, 0o444)
    assert c.switch(False)["state"] == "restoring"
    # On again while that is so: what was still to be saved is forgotten.
    assert c.switch(True)["on"]
    os.chmod(path, 0o644)
    time.sleep(1.2)
    assert os.path.exists(setting) and c.jumps(100) == CHANGED
    os.chmod(path, 0o444)
    assert c.switch(False)["state"] == "restoring"
    os.unlink(path)
    c.wait_state("off")
    c.wait_gone(setting)


def test_a_blep_that_ends_while_it_puts_back(c):
    path = c.process(100)
    c.switch(True)
    c.wait_jumps(100, CHANGED)
    os.chmod(path, 0o444)
    if os.access(path, os.W_OK):
        return
    assert c.switch(False)["state"] == "restoring"
    c.proc.kill()
    c.proc.wait()
    os.chmod(path, 0o644)
    c.start()
    assert c.wait_state("active")["on"]
    assert c.switch(False)["state"] == "off"
    assert c.jumps(100) == STOCK
    assert not os.path.exists(os.path.join(c.state, "browser"))


def test_a_new_blep_takes_over(c):
    """What a new version finds: pages that the old one changed."""
    c.process(100)
    c.switch(True)
    c.wait_jumps(100, CHANGED)
    c.proc.kill()
    c.proc.wait()
    c.start()
    res = c.wait_state("active")
    assert res["on"] and res["changed"] == 0, res
    assert c.switch(False)["state"] == "off"
    assert c.jumps(100) == STOCK


def test_bad_requests(c):
    for raw in ("", "{}", "on", '{"on":1}', '{"on":"true"}', '{"on":null}', '{"off":true}', "[]"):
        status, res = c.api("POST", raw=raw)
        assert status == 400 and res["code"] == "bad_request", (raw, status, res)
    assert c.api()[1]["on"] is False
    status, _, _ = request(c, "PUT", "/api/browser", "{}")
    assert status == 405


def test_unknown_engine(c):
    # One that has the code elsewhere is found by a search ...
    c.process(100, site=0x345678)
    c.switch(True)
    c.wait_jumps(100, CHANGED, site=0x345678)
    assert c.wait_state("active")["engine"] == "found by search"
    c.switch(False)
    c.wait_jumps(100, STOCK, site=0x345678)
    os.unlink(os.path.join(c.dir, "100"))
    # ... and one that does not have it is left alone.
    path = c.process(101, site=None)
    c.switch(True)
    res = c.wait_state("unsupported", timeout=15)
    assert res["unsupported"] == 1 and res["changed"] == 1, res
    with open(path, "rb") as f:
        assert not f.read().strip(b"\0")


def test_memory_that_cannot_be_written(c):
    path = c.process(100)
    os.chmod(path, 0o444)
    if os.access(path, os.W_OK):
        return   # root writes anyway
    c.switch(True)
    c.wait_state("failed", timeout=15)
    assert c.jumps(100) == STOCK
    # The next process is not affected.
    c.process(101)
    c.wait_jumps(101, CHANGED)


def test_not_needed(c):
    c.stop()
    c.env["BLEP_BROWSER_NEEDED"] = "0"
    with open(os.path.join(c.state, "browser"), "w") as f:
        f.write("on\n")    # from before a firmware update
    c.process(100)
    c.start()
    res = c.api()[1]
    assert res["needed"] is False and res["on"] is False and res["state"] == "not-needed", res
    status, res = c.api("POST", {"on": True})
    assert status == 409 and "does not need" in res["error"], (status, res)
    time.sleep(0.3)
    assert c.jumps(100) == STOCK
    c.switch(False)
    del c.env["BLEP_BROWSER_NEEDED"]


def test_switching_quickly_from_many_clients(c):
    for pid in range(100, 110):
        c.process(pid)
    errors = []

    def toggle(n):
        try:
            for k in range(40):
                on = bool((n + k) % 2)
                status, res = c.api("POST", {"on": on})
                assert status == 200 and res["ok"] and res["on"] is on, (status, res)
                assert on or res["state"] == "off", res
        except Exception as e:   # reported below
            errors.append(e)

    threads = [threading.Thread(target=toggle, args=(n,)) for n in range(6)]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    assert not errors, errors
    for on, want in ((True, CHANGED), (False, STOCK), (True, CHANGED)):
        c.switch(on)
        for pid in range(100, 110):
            c.wait_jumps(pid, want)
        assert os.path.exists(os.path.join(c.state, "browser")) is on


def test_processes_come_and_go(c):
    c.switch(True)
    for pid in range(200, 260):
        c.process(pid)
        if pid % 3 == 0:
            time.sleep(0.03)
        old = os.path.join(c.dir, str(pid - 5))
        if os.path.exists(old):
            os.unlink(old)
    for pid in range(255, 260):
        c.wait_jumps(pid, CHANGED)
    # A pid that is used again by a new process.
    c.process(259)
    c.wait_jumps(259, CHANGED)


def test_quiet_while_off(c):
    """Off costs nothing: the thread waits instead of looking around."""
    c.switch(True)
    c.switch(False)
    time.sleep(0.5)

    def cpu():
        out = subprocess.run(["ps", "-o", "time=", "-p", str(c.proc.pid)], capture_output=True, text=True).stdout
        m = re.match(r"\s*(?:(\d+)-)?(?:(\d+):)?(\d+):(\d+(?:\.\d+)?)", out)
        return int(m.group(3)) * 60 + float(m.group(4))

    before = cpu()
    time.sleep(2)
    assert cpu() - before < 0.1


def test_page_has_the_switch(c):
    html = request(c, "GET", "/")[2].decode()
    assert 'id="browserswitch"' in html and "/api/browser" in html
    # ES5 only: the console's own browser runs this script.
    part = html[html.index("function browserTools"):html.index('/* The "Send from other devices" panel. */')]
    assert not re.search(r"=>|\blet\b|\bconst\b|`|\?\.|\?\?", part), part


TESTS = [v for k, v in list(globals().items()) if k.startswith("test_")]


def main():
    if len(sys.argv) != 2:
        print(__doc__)
        return 2
    failed = 0
    for test in TESTS:
        c = Console(sys.argv[1])
        start = time.time()
        try:
            test(c)
            assert c.proc.poll() is None, f"blep ended with {c.proc.returncode}"
        except Exception as e:   # report every test, then fail at the end
            failed += 1
            print(f"FAIL {test.__name__}: {type(e).__name__}: {e}")
            print(c.text()[-1500:])
        else:
            print(f"ok   {test.__name__} ({time.time() - start:.1f}s)")
        finally:
            c.close()
    print(f"{len(TESTS) - failed}/{len(TESTS)} passed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
