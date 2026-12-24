#!/usr/bin/env python3
"""Tests for the fast relay (src/fast.c, src/window.c), run against the
desktop build and tools/testserver.py.

The simulated console (src/platform_host.c) reads packages the way the
console's installer was measured to (BLEP_SIM_PATTERN) and checks every
byte of the test server's /gen/ files, whose words hold their own offsets.
The test server's log says what blep asked for, when, and over how many
connections.

    python3 tests/test_fast.py ./blep-host [--sanitizer] [name ...]

With names, only the tests whose names contain one of them run. With
--sanitizer the checks of resident memory are left out (the sanitizers
keep freed memory).
"""

import base64
import http.client
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import runner  # noqa: E402
from test_tls import Certs, NAME, TOKEN, free_port, wait_port   # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MiB = 1024 * 1024
GiB = 1024 * MiB
SANITIZER = "--sanitizer" in sys.argv
SLOTS = 12                      # WIN_SLOTS and WIN_WORKERS of src/window.h
WORKERS = 12
PLAIN = 2                       # FAST_PLAIN_MAX
HS_MAX = 3                      # WIN_HS_MAX


class Env:
    def __init__(self, binary):
        self.binary = os.path.abspath(binary)
        self.tmp = tempfile.mkdtemp(prefix="blep-fast-")
        self.procs = []
        self.count = 0
        self.tags = 0
        self.certs = Certs(os.path.join(self.tmp, "certs"))
        self.log = os.path.join(self.tmp, "requests.jsonl")
        self.plain = free_port()
        self.tls = free_port()          # handshakes take 60 ms longer here
        empty = os.path.join(self.tmp, "pkgs")
        os.mkdir(empty)
        good = f"{self.certs.path('good.pem')},{self.certs.path('good.key')}"
        self.spawn([sys.executable, "-I",
                    os.path.join(ROOT, "tools", "testserver.py"),
                    "--dir", empty, "--port", str(self.plain),
                    "--bind", "127.0.0.1", "--log", self.log,
                    "--tls", f"{self.tls},{good},hsdelay=60"], "files", {})
        wait_port(self.plain)
        wait_port(self.tls)
        self.hosts = f"{NAME}=127.0.0.1,hoster.test=127.0.0.1"

    def spawn(self, argv, name, env):
        out = open(os.path.join(self.tmp, f"{name}.log"), "ab")
        p = subprocess.Popen(argv, stdout=out, stderr=subprocess.STDOUT,
                             env=dict(os.environ, **env))
        self.procs.append(p)
        return p

    def tag(self):
        self.tags += 1
        return f"tag/t{self.tags}"

    def gen(self, size, behaviours="", tls=True, tag=None, name="game.pkg"):
        """The address of a generated package, and its tag in the log."""
        tag = tag or self.tag()
        path = f"{tag}/{behaviours.strip('/')}/gen/{size}/{name}".replace("//", "/")
        base = (f"https://{NAME}:{self.tls}" if tls else
                f"http://127.0.0.1:{self.plain}")
        return f"{base}/{path}", tag

    def hoster(self, size, behaviours="", tls=True, chunks=16, tag=None):
        """A hoster link the fake debrid service turns into gen()'s."""
        tag = tag or self.tag()
        path = f"{tag}/{behaviours.strip('/')}/gen/{size}/game.pkg".replace("//", "/")
        scheme, port = ("https", self.tls) if tls else ("http", self.plain)
        return f"http://hoster.test/dl/{chunks}/{scheme}/{port}/{path}", tag

    def blep(self, pattern="ps5", token=True, min_size=64 * MiB, **extra):
        self.count += 1
        state = os.path.join(self.tmp, f"state-{self.count}")
        os.mkdir(state)
        if token:
            with open(os.path.join(state, "debrid"), "w") as f:
                f.write(f"real-debrid\n{TOKEN}\ntester\npremium\n")
        env = {"TMPDIR": state, "BLEP_TEST_HOSTS": self.hosts,
               "BLEP_DEBRID_API": f"http://127.0.0.1:{self.plain}/rd/rest/1.0",
               "BLEP_TEST_CA": self.certs.path("roots.pem"),
               "BLEP_FAST_ALL": "1", "BLEP_FAST_MIN_SIZE": str(min_size),
               "BLEP_TEST_FAST_GUARD": "0", "BLEP_SIM_VERIFY": "1",
               "BLEP_SIM_PATTERN": pattern}
        for k, v in extra.items():
            if v is None:
                env.pop(k, None)
            else:
                env[k] = str(v)
        port = free_port()
        name = f"blep-{self.count}"
        proc = self.spawn([self.binary, str(port)], name, env)
        wait_port(port)
        return Blep(self, proc, port, os.path.join(self.tmp, name + ".log"))

    def requests(self, tag=None, fast=None):
        """What the test server logged: every request, or those for one
        tag; fast=True only blep's own client (HTTP/1.1), False only the
        stand-in for the console's library (HTTP/1.0)."""
        if not os.path.exists(self.log):
            return []
        with open(self.log) as f:
            entries = [json.loads(line) for line in f]
        out = []
        for e in entries:
            if "method" not in e or (tag and f"/{tag}/" not in e["path"]):
                continue
            if fast is not None and (e["http"] == "HTTP/1.1") != fast:
                continue
            out.append(e)
        return out

    def stats(self, reset=False):
        conn = http.client.HTTPConnection("127.0.0.1", self.plain, timeout=10)
        conn.request("GET", "/stats/reset" if reset else "/stats")
        data = conn.getresponse().read()
        conn.close()
        return json.loads(data)

    def close(self):
        for p in self.procs:
            if p.poll() is None:
                p.terminate()
                try:
                    p.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    p.kill()
        shutil.rmtree(self.tmp, ignore_errors=True)


class Blep:
    def __init__(self, env, proc, port, log):
        self.env, self.proc, self.port, self.log_path = env, proc, port, log

    def request(self, method, path, body=None, headers=None, timeout=60):
        conn = http.client.HTTPConnection("127.0.0.1", self.port,
                                          timeout=timeout)
        conn.request(method, path, body=body, headers=headers or {})
        res = conn.getresponse()
        data = res.read()
        conn.close()
        return res.status, dict(res.getheaders()), data

    def api(self, method, path, body=None):
        status, _, data = self.request(method, path, body)
        return status, json.loads(data) if data else None

    def install(self, link, **options):
        status, res = self.api("POST", "/api/install",
                               json.dumps(dict(url=link, **options)))
        assert status == 200 and res["ok"], res
        return res["ids"][0]

    def job(self, job_id):
        return self.api("GET", f"/api/jobs/{job_id}")[1]

    def wait_job(self, job_id, timeout=120, each=None):
        """Waits for the job to end; each(job) is called while it runs."""
        end = time.time() + timeout
        while time.time() < end:
            job = self.job(job_id)
            if job["state"] in ("done", "failed", "handed"):
                return job
            if each:
                each(job)
            time.sleep(0.1)
        raise AssertionError(f"job {job_id} did not finish: {job}\n"
                             + self.log()[-3000:])

    def done(self, job_id, timeout=120, each=None):
        job = self.wait_job(job_id, timeout, each)
        assert job["state"] == "done", (job, self.log()[-3000:])
        return job

    def fast(self):
        return self.api("GET", "/api/fast")[1]["fast"]

    def log(self):
        with open(self.log_path, errors="replace") as f:
            return f.read()

    def wait_log(self, text, timeout=60, count=1):
        """Waits for count lines with text; returns the time it was seen."""
        end = time.time() + timeout
        while time.time() < end:
            if self.log().count(text) >= count:
                return time.time()
            time.sleep(0.05)
        raise AssertionError(f"{text!r} not in the log:\n" + self.log()[-3000:])

    def wait_idle(self, timeout=30):
        """Waits until the fast relay holds nothing; returns its state."""
        end = time.time() + timeout
        while True:
            fast = self.fast()
            if not fast["windows"] and not fast["mapped"] and not fast["workers"]:
                return fast
            assert time.time() < end, fast
            time.sleep(0.2)

    def rss(self):
        out = subprocess.run(["ps", "-o", "rss=", "-p", str(self.proc.pid)],
                             capture_output=True, text=True).stdout
        return int(out or 0) * 1024

    def relay_path(self, link):
        code = base64.urlsafe_b64encode(link.encode()).decode().rstrip("=")
        return f"/relay/{code}/package.pkg"

    def stop(self):
        self.proc.terminate()
        try:
            self.proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            self.proc.kill()

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.stop()


def gen_bytes(start, n):
    """What a /gen/ file holds at start, the slow and obvious way."""
    first = start & ~7
    words = b"".join(o.to_bytes(8, "little")
                     for o in range(first, start + n + 8, 8))
    if first == 0:
        words = b"\x7fCNT\0\0\0\0" + words[8:]
    return words[start - first:start - first + n]


def span(e):
    """(first, last) of a logged request's Range."""
    first, last = e["range"].split("=")[1].split("-")
    return int(first), int(last)


def blocks(env, tag):
    """The window's block requests for a tag: over a MiB, by blep's client."""
    return [e for e in env.requests(tag, fast=True)
            if e["range"] and e["status"] == 206 and
            span(e)[1] - span(e)[0] >= MiB]


def brought_once(grid, size):
    """The blocks of a grid bring size bytes, each block once. (The requests
    of the simulated installer reach blep in order. When two change places,
    blep rightly asks for blocks again: tests/unit/test_window.c has that.)"""
    what = [(span(e), e["sent"], e.get("note")) for e in grid]
    assert len({span(e) for e in grid}) == len(grid), what
    assert all(e["sent"] == span(e)[1] - span(e)[0] + 1 for e in grid), what
    assert sum(e["sent"] for e in grid) == size, what


# ---- the window --------------------------------------------------------------

def test_ps5_package_through_the_window(env):
    """A Real-Debrid link of 1 GiB, read as a PS5 package is: over TLS,
    byte for byte, on at most 12 + 2 connections, 3 handshakes at once."""
    size = GiB
    link, tag = env.hoster(size)
    env.stats(reset=True)
    with env.blep() as b:
        idle = b.rss()
        seen = {"fast": set(), "mapped": 0, "slots": 0}

        def each(job):
            seen["fast"].add(job.get("fast"))
            fast = b.fast()
            seen["mapped"] = max(seen["mapped"], fast["mapped"])
            for l in fast["links"]:
                seen["slots"] = max(seen["slots"],
                                    l.get("window", {}).get("in_use", 0))

        start = time.time()
        job_id = b.install(link)
        first = b.job(job_id)
        assert first["route"] == "relay" and "(fast: window)" in b.log(), first
        assert first.get("debrid") is True, first
        job = b.done(job_id, each=each)
        took = time.time() - start
        assert job["total"] == size and job["done"] == size, job
        # (the field names what served the last large request: the file's
        # last 11 MiB, read before the body, were answered plain)
        assert "window" in seen["fast"] and seen["fast"] <= {"window", "plain"}, seen
        # RAM: K blocks of half an 18 MiB request, never more. (How many of
        # them were in use is a look at one moment, and those can be missed.)
        assert seen["mapped"] == SLOTS * 9 * MiB, seen
        assert SLOTS - 2 <= seen["slots"] <= SLOTS, seen
        fast = b.wait_idle()
        assert fast["links"] == [], fast     # forgotten with the job
        assert fast["handshakes_peak"] <= HS_MAX, fast
        log = b.log()
        assert "(fast: window)" in log and "ended (the job ended)" in log, log[-2000:]
        assert "blocks of 9216 KiB, W=12 K=12 (108 MiB)" in log, log[-2000:]
        if not SANITIZER:
            time.sleep(0.5)
            assert b.rss() - idle < 8 * MiB, (b.rss(), idle)

    stats = env.stats()
    assert stats["open_max"] <= WORKERS + PLAIN + 1, stats   # + this request
    # (no limit for the handshakes that the server counts: it may still be
    # finishing any number that blep's side has left. blep's own gate is
    # checked above, and against its transport in test_fast_threads.c)
    ours = env.requests(tag, fast=True)
    # the first 64 KiB were fetched once (the probe); the installer's four
    # reads of them came from memory
    assert [e["range"] for e in ours].count("bytes=0-65535") == 1, ours[:8]
    assert not [e for e in ours if e["range"] == "bytes=0-3"], ours[:8]
    # the block near the end: once for three reads
    tail = size - 11 * MiB
    assert [span(e) for e in ours if e["range"]].count((tail, tail + 65535)) == 1
    # every block is half an 18 MiB request, on the installer's grid
    asked = blocks(env, tag)
    grid = [e for e in asked if span(e) != (tail, size - 1)]
    assert len(grid) >= size // (9 * MiB), len(grid)
    for e in grid:
        first, last = span(e)
        assert first % (9 * MiB) == 0 and last - first + 1 <= 9 * MiB, e
    brought_once(grid, size)
    print(f"     1 GiB over TLS through the window in {took:.1f} s "
          f"({size / took / 1e6:.0f} MB/s), {len(grid)} blocks, most "
          f"connections at once {stats['open_max']}, handshakes at once "
          f"{stats['hs_max']}")



def test_ps4_package_and_its_grid(env):
    """A PS4 package: an irregular first request, then 16 MiB requests from
    byte 7340032. The blocks are 8 MiB and lie on that grid."""
    size = 300 * MiB + 4321
    link, tag = env.hoster(size)
    with env.blep(pattern="ps4") as b:
        job_id = b.install(link)
        b.done(job_id)
        log = b.log()
        assert "blocks of 8192 KiB, W=12 K=12 (96 MiB)" in log, log[-2000:]
        assert "from byte 7340032," in log, log[-2000:]
    ours = env.requests(tag, fast=True)
    spans = [span(e) for e in ours if e["range"]]
    assert (65536, 7340031) in spans, spans[:6]    # plain, as it was asked
    grid = [e for e in blocks(env, tag) if span(e)[0] >= 7340032]
    for e in grid:
        first, last = span(e)
        assert (first - 7340032) % (8 * MiB) == 0, e
        assert last - first + 1 <= 8 * MiB, e
    brought_once(grid, size - 7340032)


def test_the_window_is_several_times_faster_than_plain(env):
    """With every connection held to 4 MiB/s by the server, as a long line
    holds a connection, 12 connections must beat the 2 of plain."""
    size, rate = 256 * MiB, 4096
    times = {}
    for mode in ("plain", "window"):
        link, tag = env.hoster(size, f"rate/{rate}")
        # a link whose size is under the limit for a window is plain
        limit = 64 * MiB if mode == "window" else 1024 * GiB
        with env.blep(min_size=limit) as b:
            b.done(b.install(link, route="relay"), timeout=180)
            log = b.log()
            assert f"(fast: {mode})" in log
            # the grid alone, by the installer's clock: the last 11 MiB and
            # the wait for "done" take the same time in both modes
            times[mode] = float(log.split("sim: the install is complete, ")[1]
                                .split(" s\n")[0].split()[-1])
            if mode == "window":
                b.wait_idle()
                end = [l for l in b.log().splitlines() if "ended (" in l][-1]
                steady = end.split(": ", 2)[2].split(",")[0]
    speed = {m: size / t / MiB for m, t in times.items()}
    print(f"     256 MiB at {rate // 1024} MiB/s per connection: plain "
          f"{times['plain']:.1f} s ({speed['plain']:.1f} MiB/s), window "
          f"{times['window']:.1f} s ({speed['window']:.1f} MiB/s), "
          f"{times['plain'] / times['window']:.1f} times faster; the "
          f"window itself: {steady}")
    assert times["plain"] > 3 * times["window"], times


def test_never_ahead_by_more_than_the_window(env):
    """An installer that reads at 32 MiB/s from a server that could send
    everything at once: blep never asks for a byte beyond what the
    installer has read plus K blocks."""
    size, rate = 400 * MiB, 32 * 1024
    link, tag = env.hoster(size)
    with env.blep(pattern=f"slow:{rate}") as b:
        most = {"mapped": 0}

        def each(job):
            most["mapped"] = max(most["mapped"], b.fast()["mapped"])

        job_id = b.install(link)
        b.done(job_id, each=each)
        assert most["mapped"] <= SLOTS * 9 * MiB, most
        assert most["mapped"] >= (SLOTS - 2) * 9 * MiB, most   # and it filled
    grid = sorted((e for e in blocks(env, tag)
                   if span(e)[1] != size - 1 or span(e)[0] % (9 * MiB) == 0),
                  key=lambda e: e["t0"])
    start = grid[0]["t0"]
    # the installer's clock starts between its request for the last 11 MiB
    # and the first block: the limit counts from the one, the least from the
    # other
    begun = min(e["t0"] for e in blocks(env, tag))
    window = SLOTS * 9 * MiB
    slack = 24 * MiB     # what two responses hold in socket buffers, and
                         # the clock's and the pace's coarseness
    worst = 0
    for e in grid:
        read_by_then = (e["t0"] - start) * rate * 1024
        ahead = span(e)[1] + 1 - read_by_then
        worst = max(worst, ahead)
        at_most = span(e)[1] + 1 - (e["t0"] - begun) * rate * 1024
        assert at_most <= window + slack, (e, at_most / MiB)
    # and it did use its window: some request was nearly that far ahead
    assert worst >= window - 9 * MiB, worst / MiB
    print(f"     furthest ahead of the installer: {worst / MiB:.0f} MiB "
          f"(window {window // MiB} MiB)")


def test_pause_parks_the_window_and_resume_goes_on(env):
    """The installer stops reading for 36 s with its connections open:
    after K blocks nothing is asked for; 10 s after the last byte went
    into its sockets the memory goes, but for the blocks under its two
    responses; then the install completes."""
    size = 400 * MiB
    link, tag = env.hoster(size, "rate/16384")
    with env.blep(pattern="pause:36:72") as b:
        job_id = b.install(link)
        paused = b.wait_log("sim: the installer stops reading")
        while env.stats()["active"]:      # the window fills
            assert time.time() - paused < 9, env.stats()
            time.sleep(0.1)
        mapped_full = b.fast()["mapped"]
        # (the system may take a last piece into a socket's buffer seconds
        # after the installer stopped reading; the ten seconds count from
        # then)
        at = b.wait_log("parked (the installer does not read)", timeout=35)
        parked = b.fast()
        assert time.time() - paused < 35, time.time() - paused
        job = b.done(job_id)
        b.wait_idle()       # "done" is said before the window's last line
        log = b.log()
        fast_end = [l for l in log.splitlines() if "ended (" in l][-1]
        assert " 0 parks" not in fast_end, fast_end
        assert "runs again" in log, log[-2000:]
    # the window filled, then stood still: nothing beyond its 12 blocks was
    # asked for. (By place, not by time: a late piece in a socket's buffer
    # frees a block. The installer stopped within 72 + 18 MiB, and a socket
    # holds less than 16.)
    assert mapped_full <= SLOTS * 9 * MiB, mapped_full
    asked = max(span(e)[1] + 1 for e in blocks(env, tag)
                if e["t0"] <= at and span(e)[1] != size - 1)
    assert asked <= (72 + 18 + 2 * 16) * MiB + SLOTS * 9 * MiB, asked / MiB
    # parked: at most the two blocks under the hanging responses
    assert parked["mapped"] <= 2 * 9 * MiB, parked
    assert job["done"] == size, job


def test_pause_longer_than_the_send_timeout(env):
    """The pause outlasts the send timeout (4 s here, 60 s on the console;
    a send that got some bytes away waits that long once more): the
    responses end, the installer asks for the rest when it reads again,
    and the install completes."""
    size = 300 * MiB
    link, tag = env.hoster(size, "rate/16384")
    with env.blep(pattern="pause:36:72", BLEP_TEST_SEND_TIMEOUT=4) as b:
        job_id = b.install(link)
        paused = b.wait_log("sim: the installer stops reading")
        b.wait_log("relay: transfer stopped", timeout=35)
        assert 1.5 < time.time() - paused < 35, time.time() - paused
        # once the installer's responses have ended (one may have fitted
        # into the socket's buffer whole, the other ends up to two timeouts
        # later) and five seconds have passed, nothing is held: while the
        # installer still pauses
        while True:
            held = b.fast()
            if not held["mapped"] and not held["connections"]:
                break
            assert time.time() - paused < 35, held
            time.sleep(0.25)
        b.wait_log("asking for the rest", timeout=40)
        job = b.done(job_id)
        assert job["done"] == size, job


def test_cancel_stops_everything(env):
    """The installer closes its connections in the middle: a moment later no
    connection to the server is left, and the memory is back before the
    window ends."""
    size = GiB
    link, tag = env.hoster(size, "rate/2048")       # 4.5 s for a block
    with env.blep(pattern="cancel:100:9") as b:
        idle = b.rss()
        job_id = b.install(link)
        b.wait_log("fast: window")
        cancelled = b.wait_log("sim: the installer cancels")
        before = b.fast()
        while env.stats()["active"] or b.fast()["connections"]:
            assert time.time() - cancelled < 8, (env.stats(), b.fast())
            time.sleep(0.05)
        closed = time.time()
        while True:
            after = b.fast()
            if not after["mapped"] and not after["connections"]:
                break
            assert time.time() - cancelled < 9, after
            time.sleep(0.1)
        # given back while the window was still there, not with its end
        assert after["windows"] == 1, after
        if not SANITIZER:
            assert b.rss() - idle < 8 * MiB, (b.rss(), idle)
        job = b.wait_job(job_id, timeout=30)
        assert job["state"] == "failed" and "cancel" in job["message"], job
        assert b.wait_idle()["links"] == []
        assert before["mapped"] > 0 and before["workers"] == WORKERS, before
    late = [e for e in env.requests(tag) if e["t0"] > closed + 1.5]
    assert not late, late
    # all it ever asked for: what was read, what its two sockets held, and at
    # most the window beyond
    asked = sum(e["sent"] for e in blocks(env, tag))
    assert asked <= (100 + 2 * 10 + 11) * MiB + SLOTS * 9 * MiB, asked / MiB
    # the connections were shut down, they did not run out: of the blocks
    # beyond the installer's requests (these end below 126 MiB) some are cut
    beyond = [(span(e), e["sent"]) for e in blocks(env, tag)
              if span(e)[0] >= 126 * MiB and span(e)[1] != size - 1]
    assert [s for s, sent in beyond if sent < s[1] - s[0] + 1], beyond


def test_an_installer_that_jumps_ends_in_plain_mode(env):
    size = 400 * MiB
    link, tag = env.hoster(size)
    with env.blep(pattern="seek") as b:
        modes = set()

        def each(job):
            for l in b.fast()["links"]:
                modes.add(l["mode"])

        job_id = b.install(link)
        job = b.done(job_id, each=each)
        log = b.log()
        assert job["done"] == size, job
        assert "the installer jumped to byte" in log, log[-2000:]
        assert "now plain (the installer does not read in order)" in log, log[-2000:]
        assert "plain" in modes, modes


def test_connections_that_drop_and_stall(env):
    """Every fifth connection is cut in the middle, and one stops sending
    and stays open: the blocks are fetched again from the first missing
    byte and the install is exact."""
    size = 300 * MiB
    link, tag = env.hoster(size, "drop/5/stall/7/3000000")
    with env.blep() as b:
        job_id = b.install(link)
        job = b.done(job_id)
        assert job["done"] == size, job
        b.wait_idle()       # "done" is said before the window's last line
        log = b.log()
        end = [l for l in log.splitlines() if "ended (" in l][-1]
        # the silent connection was given up: by the stall timer, or
        # sooner because a request was waiting for its block
        assert " 0 retries" not in end, end
        assert " 1 stalls" in end or " 1 rescues" in end, end
        assert "(fast: window)" in log
    # nothing was fetched twice: a block cut after n bytes is asked for
    # again from byte n
    asked = blocks(env, tag)
    cut = [e for e in asked if e.get("note") == "cut"]
    assert cut, asked[:3]
    every = [span(e) for e in env.requests(tag, fast=True) if e["range"]]
    for e in cut:
        first, last = span(e)
        assert (first + e["sent"], last) in every, (e, every)
    stalled = [e for e in asked if e.get("note") == "stalled"]
    assert len(stalled) == 1 and stalled[0]["sent"] == 3000000, stalled
    # Nothing was fetched twice: all the server sent is the file, and its
    # last 11 MiB once more (read before the body). A connection blep shut
    # down itself (stalled, or slow under a waiting request) may have had
    # bytes on their way that never arrived: up to 2 MiB for each.
    total = sum(e["sent"] for e in asked)
    given_up = sum(int(end.split(f" {word}")[0].split()[-1])
                   for word in ("stalls", "rescues"))
    assert total <= size + 11 * MiB + given_up * 2 * MiB, (
        total - size - 11 * MiB, end,
        sorted((span(e), e["sent"], e.get("note")) for e in asked))


def test_a_server_that_refuses_connections(env):
    """The server serves 3 requests at once and answers 503 beyond: the
    window gives connections up until it fits, or leaves the link to
    plain; the install is exact either way."""
    size = 200 * MiB
    link, tag = env.hoster(size, "rate/8192/maxconn/3")
    with env.blep() as b:
        seen = []

        def each(job):
            for l in b.fast()["links"]:
                seen.append((l["mode"], l.get("window", {}).get("workers")))

        job_id = b.install(link)
        job = b.done(job_id, each=each, timeout=240)
        assert job["done"] == size, job
        b.wait_idle()       # "done" is said before the window's last line
        log = b.log()
        assert " 0 refused" not in [l for l in log.splitlines()
                                    if "ended (" in l][0], log[-2000:]
    assert seen and (seen[-1][0] == "plain" or seen[-1][1] <= 3), seen[-5:]
    refused = [e for e in env.requests(tag) if e["status"] == 503]
    assert refused, "the server never refused"


def test_storage_that_refuses_most_requests(env):
    """503 to 60 % of all requests, however few there are, for a large file
    through the relay: slower, and exact."""
    size = 300 * MiB
    for mode, least in (("window", 64 * MiB), ("plain", 1024 * GiB)):
        link, tag = env.hoster(size, "rate/16384/busy/60")
        with env.blep(min_size=least) as b:
            start = time.time()
            job = b.done(b.install(link, route="relay"), timeout=240)
            took = time.time() - start
            log = b.log()
            assert job["done"] == size and "wrong byte" not in log, (job, log[-2500:])
            assert f"(fast: {mode})" in log, log[-2500:]
        answers = [e["status"] for e in env.requests(tag)]
        assert answers.count(503) > len(answers) // 4, answers
        print(f"     {mode}: {took:.1f} s, {answers.count(503)} of "
              f"{len(answers)} requests refused")


def changed_ends_the_download(env, behaviour, words):
    """The server sends another file from some request on (every byte
    inverted). No byte of it may reach the installer by any way: not from
    a window, not plain, not after a redirect to the link, not through the
    legacy relay. The download fails, and says why."""
    size = 300 * MiB
    link, tag = env.hoster(size, behaviour, tls=False)
    with env.blep() as b:
        job_id = b.install(link)
        job = b.wait_job(job_id)
        log = b.log()
        # failed with blep's error, not because a wrong byte arrived
        assert job["state"] == "failed", job
        assert "HTTP 502" in job["message"], (job, log[-2500:])
        assert "wrong byte" not in log, log[-2500:]
        assert words in log, log[-2500:]
        assert "this download cannot go on" in log, log[-2500:]
        assert "-> 502 (" in log, log[-2500:]
        # neither handed back nor passed to the old relay
        assert "-> 302" not in log and "follows a redirect" not in log
        assert not [l for l in log.splitlines()
                    if l.startswith("[blep] relay GET bytes=") and
                    l.endswith("-> 206")], log[-2500:]
        end = time.time() + 30
        while b.wait_idle()["links"]:     # gone with the job, a moment later
            assert time.time() < end, b.fast()
            time.sleep(0.05)
    assert not [e for e in env.requests(tag, fast=False)
                if e["range"] and e["range"] != "bytes=0-3"]


def test_a_file_that_changes_ends_the_download(env):
    changed_ends_the_download(env, "flip/6", "the file changed on the server")


def test_validators_that_disappear_end_the_download(env):
    """The other file comes without ETag and Last-Modified: a validator
    the probe saw must stay."""
    changed_ends_the_download(env, "novalid/6", "is gone")


def test_an_answer_for_another_range_ends_the_download(env):
    changed_ends_the_download(env, "wrongrange/5", "another range than")


def test_a_changed_file_is_not_served_plain_either(env):
    """The same on the plain rung, for a link the installer could not
    fetch itself: the legacy relay must not finish it."""
    size = 60 * MiB
    link, tag = env.gen(size, "flip/2", tls=False)
    with env.blep() as b:
        job_id = b.install(link + "?sig=1")
        assert "(fast: plain)" in b.log()
        job = b.wait_job(job_id)
        log = b.log()
        assert job["state"] == "failed" and "HTTP 502" in job["message"], job
        assert "wrong byte" not in log and "-> 502 (" in log, log[-2500:]
        assert not [l for l in log.splitlines()
                    if l.startswith("[blep] relay GET bytes=") and
                    l.endswith("-> 206")], log[-2500:]


def test_the_ladder_window_plain_hand_back(env):
    """Test switches fail the rungs one after another: after 64 MiB the
    window's connections, after 64 MiB more the plain ones. The link is
    handed back and the installer completes it by itself."""
    size = 400 * MiB
    link, tag = env.hoster(size)
    with env.blep(BLEP_TEST_FAST_FAIL="window:64,plain:64") as b:
        fast = []

        def each(job):
            if job.get("fast") not in fast:
                fast.append(job.get("fast"))

        job_id = b.install(link)
        job = b.done(job_id, each=each)
        log = b.log()
        assert job["done"] == size, job
        steps = [log.index(text) for text in (
            "TEST SWITCHES ARE ON", "(fast: window)",
            "now plain for 10 minutes (the connections failed)",
            "now hand-back for 10 minutes (plain requests failed)",
            "-> 302 (handed back to the link)",
            "sim: a lane follows a redirect")]
        assert steps == sorted(steps), steps
        assert fast[0] == "window" and "plain" in fast and fast[-1] is None, fast
        # the legacy relay was never needed
        assert not [l for l in log.splitlines()
                    if l.startswith("[blep] relay GET") and "(" not in l], log[-2000:]


def test_the_ladder_down_to_the_legacy_relay(env):
    """The same, with the hand-back switched off: the legacy relay
    finishes the package (it only reads http:// in the desktop build)."""
    size = 300 * MiB
    link, tag = env.hoster(size, tls=False)
    with env.blep(BLEP_TEST_FAST_FAIL="window:64,plain:64,handback") as b:
        job_id = b.install(link)
        job = b.done(job_id)
        log = b.log()
        assert job["done"] == size and "fast" not in job, job
        assert "now plain for 10 minutes" in log, log[-2000:]
        assert "now legacy for 10 minutes (plain requests failed)" in log, log[-2000:]
        assert "-> 302" not in log
    legacy = [e for e in env.requests(tag, fast=False)
              if e["range"] and span(e)[1] - span(e)[0] > MiB]
    assert legacy, "the legacy relay asked for nothing"


def test_a_link_sent_with_route_relay_is_never_handed_back(env):
    """The user asked for the relay (the installer may not be able to fetch
    the link itself): when window and plain fail, the legacy relay takes
    over, not the installer."""
    size = 200 * MiB
    link, tag = env.hoster(size, tls=False)
    with env.blep(BLEP_TEST_FAST_FAIL="window:32,plain:32") as b:
        job_id = b.install(link, route="relay")
        assert "(fast: window)" in b.log()
        job = b.done(job_id)
        log = b.log()
        assert job["done"] == size, job
        assert "now legacy for 10 minutes (plain requests failed)" in log, log[-2000:]
        assert "-> 302" not in log and "follows a redirect" not in log


def test_two_installs_share_the_budget(env):
    """Two packages at once: both exact, each window with 6 slots and 6
    workers, at most 12 + 2 connections in all."""
    size = 300 * MiB
    links = [env.hoster(size, "rate/6144") for _ in range(2)]
    env.stats(reset=True)
    with env.blep() as b:
        shares, mapped = [], []

        def each(job):
            fast = b.fast()
            wins = [l["window"] for l in fast["links"] if "window" in l]
            if len(wins) == 2:
                shares.append([(w["slots"], w["workers"]) for w in wins])
            mapped.append(fast["mapped"])

        ids = [b.install(link) for link, _ in links]
        time.sleep(1.0)
        for job_id in ids:
            job = b.done(job_id, each=each, timeout=240)
            assert job["done"] == size and job["route"] == "relay", job
        assert shares and shares[len(shares) // 2] == [(6, 6), (6, 6)], shares[:5]
        assert max(mapped) <= 216 * MiB, max(mapped) / MiB
        assert b.wait_idle()["links"] == []
    stats = env.stats()
    assert stats["open_max"] <= WORKERS + PLAIN + 1, stats


def test_more_installs_than_windows(env):
    """Seven hoster links at once, the server holding every connection to
    2 MiB/s. Four get a window. The others stay with the installer, which
    is what they had without blep. Once every install is past its first
    requests, no window is slower than the installer alone (two
    connections, 4 MiB/s), and all windows together stay within their
    memory and their connections."""
    size, n, settle, seconds = 2000 * MiB, 7, 16, 14
    with env.blep() as b:
        ids = [b.install(env.hoster(size, "rate/2048", tls=False)[0])
               for _ in range(n)]
        start = time.time()
        most = {"reserved": 0, "connections": 0, "windows": 0}
        seen = {i: [] for i in ids}       # (when, how much) at every change
        while time.time() - start < settle + seconds:
            for i in ids if time.time() - start >= settle else ():
                done = b.job(i)["done"]
                if not seen[i] or seen[i][-1][1] != done:
                    seen[i].append((time.time(), done))
            fast = b.fast()
            fast.setdefault("reserved", fast["mapped"])
            for key in most:
                most[key] = max(most[key], fast[key])
            time.sleep(0.2)
        jobs = [b.job(i) for i in ids]
        # From one change to another: what a job says is up to 1.5 s old. (The
        # first look is no change.)
        rates = [(s[-1][1] - s[1][1]) / (s[-1][0] - s[1][0]) / MiB
                 for s in seen.values()]
        log = b.log()
        routes = [(j["route"], j.get("fast")) for j in jobs]
        assert routes.count(("relay", "window")) == 4, routes
        assert routes.count(("direct", None)) == 3, routes
        # the three that stayed direct get what the installer alone gets;
        # a window of 3 connections brings 6 MiB/s
        direct = [r for r, j in zip(rates, jobs) if j["route"] == "direct"]
        window = [r for r, j in zip(rates, jobs) if j["route"] == "relay"]
        assert min(direct) > 3.0 and min(window) > max(direct), rates
        assert most["windows"] == 4 and most["connections"] <= WORKERS, most
        assert most["reserved"] <= 216 * MiB, most
        assert "no plain connection free" not in log, "a request gave up"
        assert "-> 302" not in log, "a window's link was handed back"
        assert not [l for l in log.splitlines()
                    if l.startswith("[blep] relay GET") and
                    l.endswith("-> 206")], "the legacy relay was used"
        print(f"     7 installs at 2 MiB/s per connection, steady: "
              f"{', '.join('%.1f' % r for r in rates)} MiB/s; most memory "
              f"{most['reserved'] // MiB} MiB, connections "
              f"{most['connections']}")


def test_the_memory_of_all_windows_is_bounded(env):
    """Four installs that start 2.5 s apart, read slowly by the installer:
    each window is full when the next one starts. All together never hold
    more than 216 MiB (the first gives blocks up before the second maps
    its own)."""
    with env.blep() as b:
        most, hist, started = 0, [], 0
        start = time.time()
        while time.time() - start < 2.5 * 4 + 6:
            if started < 4 and time.time() - start >= 2.5 * started:
                b.install(env.hoster(600 * MiB, tls=False)[0],
                          name="sim:slow:1024")
                started += 1
            fast = b.fast()
            held = max(fast.get("reserved", 0), fast["mapped"])
            if held > most:
                most = held
                hist.append((round(time.time() - start, 1), held // MiB,
                             [(l["window"]["slots"], l["window"]["in_use"])
                              for l in fast["links"] if "window" in l]))
            time.sleep(0.03)
        assert most <= 216 * MiB, hist[-4:]
        assert most >= 100 * MiB, hist[-4:]        # and the windows did fill
        shares = [l["window"]["slots"] for l in b.fast()["links"]
                  if "window" in l]
        assert shares == [3, 3, 3, 3], shares
        print(f"     four windows started 2.5 s apart: most memory "
              f"{most / MiB:.0f} MiB (limit 216)")


def test_a_relayed_link_is_never_handed_back_whatever_is_forgotten(env):
    """A link sent with route relay falls to the plain rung. Requests for
    twenty other links then ask for its place in the table. It keeps its
    place and what the user asked for: when plain fails too it goes to the
    legacy relay, never back to the installer."""
    link, tag = env.gen(900 * MiB, tls=False)
    with env.blep(BLEP_TEST_FAST_FAIL="window:32,plain:48") as b:
        job_id = b.install(link, route="relay", name="sim:slow:8000")
        b.wait_log("now plain for 10 minutes", timeout=60)
        for i in range(20):
            other, _ = env.gen(100 * MiB, tls=False)
            status, _, body = b.request("GET", b.relay_path(other),
                                        headers={"Range": "bytes=0-3"})
            assert status == 206 and body == b"\x7fCNT", status
        links = b.fast()["links"]
        mine = [l for l in links if l["total"] == 900 * MiB]
        assert len(mine) == 1 and mine[0]["hand_back"] is False, links
        b.wait_log("now legacy for 10 minutes (plain requests failed)",
                   timeout=90)
        time.sleep(1.0)
        log = b.log()
        assert "-> 302" not in log and "follows a redirect" not in log
        assert b.job(job_id)["route"] == "relay"


def test_a_link_without_a_job_is_never_handed_back(env):
    """Nothing says that the installer could fetch a link no job knows:
    when the fast relay cannot serve it, the old relay does."""
    link, tag = env.gen(100 * MiB, tls=False)
    with env.blep(BLEP_TEST_FAST_FAIL="window:0,plain:0") as b:
        status, headers, body = b.request("GET", b.relay_path(link), headers={
            "Range": f"bytes={MiB}-{2 * MiB - 1}"})
        assert status == 206 and body == gen_bytes(MiB, MiB), status
        assert "-> 302" not in b.log()
        assert b.fast()["links"][0]["hand_back"] is False


def test_plain_bodies_that_break_hand_the_link_back(env):
    """The window has failed and the link is plain. The server answers
    every request and cuts every body in the middle. After three of those
    in a row plain has failed as well: the installer goes on by itself."""
    size = 100 * MiB
    link, tag = env.hoster(size, "drop/1", tls=False)
    with env.blep(BLEP_TEST_FAST_FAIL="window:0") as b:
        job_id = b.install(link)
        b.wait_log("now hand-back for 10 minutes (plain requests failed)",
                   timeout=60)
        job = b.done(job_id, timeout=240)
        assert job["done"] == size and "fast" not in job, job
        assert "sim: a lane follows a redirect" in b.log()


def test_plain_slower_than_direct_is_handed_back(env):
    """The plain rung has a rate guard too: over 30 s of waiting for the
    server each connection brought 1 MiB/s, less than half of what the
    installer alone gets (the guard's floor is 10 MB/s). The link goes
    back to the installer."""
    link, tag = env.hoster(400 * MiB, "rate/1024", tls=False)
    with env.blep(BLEP_TEST_FAST_FAIL="window:0",
                  BLEP_TEST_FAST_GUARD=10000000) as b:
        job_id = b.install(link)
        b.wait_log("now plain for 10 minutes", timeout=30)
        b.wait_log("now hand-back for 10 minutes (slower than the installer "
                   "alone)", timeout=60)
        b.wait_log("sim: a lane follows a redirect", timeout=40)
        assert b.job(job_id)["state"] == "downloading"


def test_a_file_of_an_impossible_size_is_not_taken(env):
    link, tag = env.gen(5 * 10 ** 12, tls=False)       # over 2^42
    with env.blep() as b:
        status, _, _ = b.request("GET", b.relay_path(link),
                                 headers={"Range": "bytes=0-99"})
        assert "the server reports an impossible size" in b.log(), b.log()
        assert b.fast()["links"] == [] and status in (206, 502), status


def test_a_link_with_a_query_is_plain_when_small(env):
    size = 40 * MiB + 17
    link, tag = env.gen(size, tls=True)
    link += "?sig=ok"
    with env.blep() as b:
        job_id = b.install(link)
        job = b.job(job_id)
        assert job["route"] == "relay" and job["fast"] == "plain", job
        job = b.done(job_id)
        assert job["done"] == size, job
        assert "(fast: plain)" in b.log()
    # every byte came over blep's own client; the old path only checked
    # (which reads http:// only in the desktop build, so not even that)
    assert not env.requests(tag, fast=False)
    ours = env.requests(tag, fast=True)
    assert all(e["tls"] for e in ours) and len(ours) >= 4, ours


def test_a_redirecting_link_gets_a_window_when_large(env):
    """A link that redirects to a target that expires (as a release asset
    does): the redirect is followed again and the install completes."""
    size = 200 * MiB
    target, tag = env.gen(size, "rate/8192", tls=False)
    link = target.replace(f":{env.plain}/", f":{env.plain}/expire/4/")
    with env.blep() as b:
        job_id = b.install(link)
        job = b.job(job_id)
        assert job["route"] == "relay" and "(fast: window)" in b.log(), job
        job = b.done(job_id)
        log = b.log()
        assert job["done"] == size, job
        assert "followed the redirect again" in log, log[-2500:]
        # servers that named no limit get the smaller window
        assert "W=6 K=6" in log, log[-2500:]
    expired = [e for e in env.requests() if e["status"] == 403 and
               f"/{tag}/" in e["path"]]
    assert expired, "the target never expired"


def test_a_relay_request_without_a_job(env):
    """blep was restarted, or the job is long over: the link is in the
    relay's address, and the relay looks at it when it is asked."""
    size = 80 * MiB
    link, tag = env.gen(size)
    with env.blep() as b:
        path = b.relay_path(link)
        status, headers, body = b.request("GET", path,
                                          headers={"Range": "bytes=1000-70000"})
        assert status == 206 and body == gen_bytes(1000, 69001), status
        assert headers["Content-Range"] == f"bytes 1000-70000/{size}", headers
        assert headers["Accept-Ranges"] == "bytes" and "Last-Modified" in headers
        # from memory: the first 64 KiB are kept
        status, _, body = b.request("GET", path, headers={"Range": "bytes=0-3"})
        assert status == 206 and body == b"\x7fCNT"
        # a long request starts a window
        first = 16 * MiB
        status, _, body = b.request("GET", path, headers={
            "Range": f"bytes={first}-{first + 18 * MiB - 1}"})
        assert status == 206 and len(body) == 18 * MiB
        assert body[:4096] == gen_bytes(first, 4096)
        assert body[-4096:] == gen_bytes(first + 18 * MiB - 4096, 4096)
        fast = b.fast()
        assert fast["windows"] == 1 and fast["links"][0]["mode"] == "window", fast
        # the link is looked at again while its window lives (here by a
        # refused install of it; on a console by two requests at once):
        # the window stays
        window = fast["links"][0]["window"]["id"]
        status, res = b.api("POST", "/api/install", json.dumps(
            {"url": link, "route": "relay", "name": "x" * 200}))
        assert b.fast()["links"][0]["window"]["id"] == window, b.fast()
        # HEAD and an impossible range are answered from what is known
        status, headers, body = b.request("HEAD", path)
        assert status == 200 and int(headers["Content-Length"]) == size
        status, headers, _ = b.request("GET", path, headers={
            "Range": f"bytes={size}-"})
        assert status == 416 and headers["Content-Range"] == f"bytes */{size}"
        # a suffix range, and the whole file's end
        status, _, body = b.request("GET", path, headers={"Range": "bytes=-100"})
        assert status == 206 and body == gen_bytes(size - 100, 100)
        # several ranges are not for the fast relay: the old path answers
        # (which reads http:// only in the desktop build)
        status, _, _ = b.request("GET", path, headers={
            "Range": "bytes=0-9,20-29"})
        assert status == 502, status
        log = b.log()
        assert "(window)" in log and "(memory)" in log and "(plain)" in log, log
        # nothing asks any more: the window ends by itself, memory and all
        idle = b.wait_idle(timeout=25)
        assert idle["windows"] == 0, idle
    assert not env.requests(tag, fast=False)


def test_a_whole_file_without_a_range(env):
    size = 3 * MiB + 5
    link, tag = env.gen(size)
    with env.blep() as b:
        status, headers, body = b.request("GET", b.relay_path(link))
        assert status == 200 and body == gen_bytes(0, size), (status, len(body))
        assert int(headers["Content-Length"]) == size


# ---- which links take the fast relay -----------------------------------------

def test_links_that_stay_on_their_route(env):
    big = 300 * MiB
    with env.blep(pattern="ps5") as b:
        # a small debrid file: direct, as before
        link, tag = env.hoster(20 * MiB)
        job = b.done(b.install(link))
        assert job["route"] == "direct" and "fast" not in job, job
        assert "(fast" not in b.log()
        # the service allows too few connections: direct
        link, tag = env.hoster(big, chunks=3)
        job = b.done(b.install(link))
        assert job["route"] == "direct" and "fast" not in job, job
        # asked to go direct: direct
        link, tag = env.hoster(big)
        job = b.done(b.install(link, route="direct"))
        assert job["route"] == "direct" and "fast" not in job, job
        # a plain link to a file server, no debrid: direct
        link, tag = env.gen(big, tls=False)
        job = b.done(b.install(link))
        assert job["route"] == "direct" and "fast" not in job, job
        assert b.fast()["links"] == []
        # the server names another size to the probe than to the check
        # (here: it has no ranges for blep's client): today's relay
    with env.blep(pattern="", BLEP_FAST_ALL=None) as b:
        # a server on the user's own network: not through the fast relay
        link, tag = env.hoster(big, tls=False)
        job = b.done(b.install(link))
        assert job["route"] == "direct" and "fast" not in job, job
        link, tag = env.gen(64 * MiB, tls=False)
        job = b.done(b.install(link + "?x=1"))
        assert job["route"] == "relay" and "fast" not in job, job
        assert "is on a private network" in b.log()
        # blep's own client only looked for the package's name
        own = [r["range"] for r in env.requests(tag, fast=True)]
        assert own == ["bytes=0-65535"], own
        assert b.fast()["links"] == []


def test_without_tls_no_link_takes_the_fast_relay(env):
    """blep's TLS library cannot be used (no randomness, on a console): an
    https link that must be relayed goes the old way, as before 0.7.0."""
    link, tag = env.gen(300 * MiB)
    with env.blep(BLEP_TEST_NO_TLS=1) as b:
        job = b.job(b.install(link + "?sig=ok"))
        assert job["route"] == "relay" and "fast" not in job, job
        assert "fast: probe rd.blep.test: no (" in b.log(), b.log()
    assert not env.requests(tag, fast=True)


def test_the_api_names_the_feature(env):
    with env.blep() as b:
        status, api = b.api("GET", "/api")
        made = re.search(r"^VERSION +:= (\S+)$", open(os.path.join(ROOT, "Makefile")).read(), re.M)[1]
        assert "fast-relay" in api["features"] and api["version"] == made, api
        fast = b.fast()
        assert fast == {"windows": 0, "workers": 0, "connections": 0,
                        "mapped": 0, "reserved": 0, "cached": 0,
                        "plain": 0, "handshakes": 0, "handshakes_peak": 0,
                        "links": []}, fast
        assert b.request("POST", "/api/fast")[0] == 405


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    if not args:
        print(__doc__)
        return 2
    env = Env(args[0])
    failed = 1
    try:
        failed = runner.run(runner.tests_in(globals(), args[1:]), lambda test: test(env))
    finally:
        if failed and os.environ.get("BLEP_TEST_KEEP"):
            print("kept:", env.tmp)
            for p in env.procs:
                p.terminate()
        else:
            env.close()
    return failed


if __name__ == "__main__":
    sys.exit(main())
