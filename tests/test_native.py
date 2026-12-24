#!/usr/bin/env python3
"""What the user does in the console's own Downloads list shows in blep: a
download that is paused there, goes on, or is cancelled. The simulated
installer says what the real one said on 2026-12-24 (firmware 4.03): "paused",
"transferring", and "none" with nothing else once it was cancelled.

    python3 tests/test_native.py ./blep-host
"""

import os
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from test_library import Setup, free_port, request, wait_port  # noqa: E402

MIB = 1 << 20


class Native(Setup):
    def __init__(self, binary, **env):
        super().__init__(binary, BLEP_SIM_VERIFY="1", **env)
        self.server_port = free_port()
        self.server = subprocess.Popen(
            [sys.executable, "-I", os.path.join(HERE, "..", "tools", "testserver.py"), "--dir", self.apps, "--port",
             str(self.server_port), "--bind", "127.0.0.1"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        wait_port(self.server_port)

    def close(self):
        self.server.kill()
        self.server.wait(timeout=5)
        super().close()

    def link(self, tag, size=48 * MIB):
        return f"http://127.0.0.1:{self.server_port}/rate/8192/tag/{tag}/gen/{size}/game.pkg"

    def install(self, pattern, route, tag="a", size=48 * MIB):
        status, d = self.call("POST", "/api/install", {"url": self.link(tag, size), "name": "sim:" + pattern, "route": route})
        assert status == 200, d
        return d["ids"][0], d

    def job(self, jid):
        return self.call("GET", f"/api/jobs/{jid}")[1]

    def until(self, jid, what, timeout=30):
        end = time.time() + timeout
        while time.time() < end:
            job = self.job(jid)
            if what(job):
                return job
            time.sleep(0.1)
        raise AssertionError((job, self.text()[-1500:]))

    def text(self):
        with open(os.path.join(self.tmp, "blep.log"), encoding="utf-8", errors="replace") as f:
            return f.read()


def test_paused_and_on_again(s):
    for route in ("direct", "relay"):
        jid, _ = s.install("hold:5:8", route, route)
        job = s.until(jid, lambda j: j.get("paused"))
        assert (job["state"], job["system"], job["error"], job["message"]) == ("downloading", "paused", None, ""), job
        assert 8 * MIB <= job["done"] < 48 * MIB, job
        if route == "relay":            # nobody asks for bytes: blep holds no connection for it
            time.sleep(3)
            fast = s.call("GET", "/api/fast")[1]["fast"]
            assert fast["connections"] == 0 and s.job(jid)["paused"] is True, fast
        same, d = s.install("hold:5:8", route, route)
        assert same == jid and d["results"][0]["duplicate"] is True, d
        job = s.until(jid, lambda j: "paused" not in j)
        assert job["state"] == "downloading" and job["system"] == "transferring", job
        job = s.until(jid, lambda j: j["state"] in ("done", "failed", "handed"))
        assert job["state"] == "done" and "paused" not in job and "cancelled" not in job, job


def test_cancelled_under_downloads(s):
    for route in ("direct", "relay"):
        jid, _ = s.install("cancel:8:1", route, route, 400 * MIB)
        s.until(jid, lambda j: j["done"] >= 8 * MIB)
        since = time.time()
        job = s.until(jid, lambda j: j["state"] not in ("starting", "downloading"))
        assert time.time() - since < 8, "it takes too long to notice"
        assert job["state"] == "failed" and job["cancelled"] is True and job["error"] is None, job
        assert job["message"] == "cancelled on the console" and "paused" not in job, job
        # the same link is a new install, and not "on its way already"
        again, d = s.install("cancel:8:1", route, route, 400 * MIB)
        assert again != jid and "duplicate" not in d["results"][0], d
        s.until(again, lambda j: j["state"] == "failed")
    assert "install failed" not in s.text()     # the user knows
    for _ in range(20):                         # the line comes right after the state
        log = request(s, "GET", "/api/log", None, {})[2].decode()
        if f"job {again} cancelled" in log:
            return
        time.sleep(0.1)
    raise AssertionError(log)


def test_the_end_that_is_read_first_is_not_the_end(s):
    """The installer looks at the last 11 MiB before it starts at the beginning."""
    for n in range(3):
        jid, _ = s.install("ps5", "relay", str(n))
        job = s.until(jid, lambda j: j["done"] or j["system"])
        end = time.time() + 1.5
        while time.time() < end:
            assert job["done"] <= 24 * MIB and job["total"] == 48 * MIB, job
            time.sleep(0.02)
            job = s.job(jid)
        assert s.until(jid, lambda j: j["state"] == "done")["done"] == 48 * MIB


def test_an_installer_that_says_nothing(s):
    """Then the relay's bytes are the progress."""
    jid, _ = s.install("mute", "relay")
    seen = []
    while not seen or seen[-1]["state"] in ("queued", "starting", "downloading"):
        seen.append(s.job(jid))
        time.sleep(0.1)
    done = [j["done"] for j in seen]
    assert done == sorted(done) and len(set(done)) >= 8 and done[-1] == 48 * MIB, done
    assert "sim: the install is complete" in s.text()
    assert seen[-1]["state"] == "handed" and seen[-1]["message"].startswith("delivered"), seen[-1]


def test_cancelled_at_a_small_one(s):
    """The rest could have come meanwhile, but half a minute later no such title is on the console."""
    jobs = [s.install("cancel:8:1", route, route, 24 * MIB)[0] for route in ("direct", "relay")]
    for jid in jobs:
        job = s.until(jid, lambda j: j["state"] not in ("queued", "starting", "downloading"), 50)
        assert job["state"] == "failed" and job["message"] == "cancelled on the console", job
        assert job["cancelled"] is True and job["error"] is None, job
    assert s.call("GET", "/api/fast")[1]["fast"]["mapped"] == 0


def test_cancelled_again_with_the_title_there(s):
    """Of an update, or a package that was there before, nobody can tell: blep says no more than it knows."""
    os.mkdir(os.path.join(s.apps, "HOST00001"))
    jid, _ = s.install("cancel:8:1", "direct", size=24 * MIB)
    job = s.until(jid, lambda j: j["state"] not in ("queued", "starting", "downloading"), 90)
    assert job["state"] == "handed" and "any more" in job["message"] and "cancelled" not in job, job


def test_an_end_that_nobody_saw_is_no_cancel(s):
    """The installer says "none" for a cancel, and also some time after an install."""
    jobs = [s.install("silent", route, route)[0] for route in ("direct", "relay")]
    for n, (size, slow) in enumerate(((64, 14), (80, 16), (96, 20))):       # and the last part comes at 110 MB/s
        status, d = s.call("POST", "/api/install", {
            "url": f"http://127.0.0.1:{s.server_port}/rate/4096/ramp/{slow}/57000/tag/{n}/gen/{size * MIB}/fast.pkg",
            "name": "sim:silent", "route": "direct"})
        assert status == 200, d
        jobs.append(d["ids"][0])
    for jid in jobs[:2]:
        s.until(jid, lambda j: j["done"] >= 8 * MIB)
    end = time.time() + 30
    while s.text().count("sim: the install is complete") < len(jobs) and time.time() < end:
        time.sleep(0.1)
    assert s.text().count("sim: the install is complete") == len(jobs), s.text()[-1500:]
    for n in range(1, len(jobs) + 1):           # they are on the console now
        os.mkdir(os.path.join(s.apps, f"HOST{n:05d}"))
    for _ in range(340):                        # longer than blep waits before it asks for the title
        for jid in jobs:
            job = s.job(jid)
            assert job["state"] in ("downloading", "installing", "done") and "cancelled" not in job, job
        time.sleep(0.1)


def test_a_later_install_of_the_same_package(s):
    """What happens to the second install does not change how the first one ended."""
    os.mkdir(os.path.join(s.apps, "HOST00001"))
    first, _ = s.install("silent", "direct", "a", 64 * MIB)
    job = s.until(first, lambda j: j["state"] in ("handed", "failed", "done"), 90)
    assert job["state"] == "handed", job
    second, _ = s.install("cancel:200:1", "direct", "b", 600 * MIB)     # longer than blep's 10 seconds between
    end = time.time() + 40                                              # two questions about an end it did not see
    while s.job(second)["state"] != "failed" and time.time() < end:
        job = s.job(first)
        assert job["state"] == "handed" and "cancelled" not in job, job
        time.sleep(0.1)
    assert s.job(second)["message"] == "cancelled on the console", s.job(second)
    time.sleep(1)
    job = s.job(first)
    assert job["state"] == "handed" and "cancelled" not in job, job


test_a_later_install_of_the_same_package.env = {"BLEP_SIM_SAME_ID": "1"}


def test_cancelled_while_another_is_handed_over(s):
    """blep reads the next package's name, from a server that is very slow. It notices when it is back."""
    jid, _ = s.install("cancel:8:1", "direct", size=400 * MIB)
    s.until(jid, lambda j: j["done"] >= 8 * MIB)
    status, d = s.call("POST", "/api/install", {
        "url": f"http://127.0.0.1:{s.server_port}/rate/1/gen/{MIB}/next.pkg", "route": "direct"})
    assert status == 200, d
    job = s.until(jid, lambda j: j["state"] not in ("starting", "downloading"), 60)
    assert job["state"] == "failed" and job["message"] == "cancelled on the console", job
    assert "no name in the package" in s.text(), s.text()[-1500:]


def test_cancelled_with_blep_while_paused(s):
    jid, _ = s.install("hold:60:8", "relay")
    s.until(jid, lambda j: j.get("paused"))
    assert s.call("POST", "/api/cancel", {"id": jid}) == (200, {"ok": True})
    job = s.job(jid)
    assert (job["state"], job["message"], job["cancelled"]) == ("failed", "cancelled", True) and "paused" not in job, job
    time.sleep(4)
    assert s.job(jid)["message"] == "cancelled" and "install failed" not in s.text()
    assert s.call("GET", "/api/fast")[1]["fast"]["mapped"] == 0


def main():
    failed = ran = 0
    for name, fn in list(globals().items()):
        if not name.startswith("test_") or (len(sys.argv) > 2 and sys.argv[2] not in name):
            continue
        ran += 1
        s = Native(sys.argv[1], **getattr(fn, "env", {}))
        try:
            fn(s)
            print("ok  ", name)
        except Exception as e:  # noqa: BLE001
            failed += 1
            print("FAIL", name, type(e).__name__, e)
        finally:
            s.close()
    print(f"{ran - failed}/{ran} passed")
    sys.exit(1 if failed or not ran else 0)


if __name__ == "__main__":
    main()
