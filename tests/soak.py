#!/usr/bin/env python3
"""Soak test for blep-host: mixed requests from 8 threads for a while, then
checks that memory, open files and threads came back and every real
install finished.

Among the requests are installs through the fast relay (src/fast.c) of
generated packages, read as the console's installer was measured to read
(tools/testserver.py /gen/, BLEP_SIM_PATTERN): through connections that
drop and stall, by installers that pause, cancel and jump around, and two
at a time. For those the run also checks that the memory of the windows
came back (resident memory within 8 MiB of the start, nothing left in GET
/api/fast) and that it never held more than the windows may (216 MiB, and
24 MiB for everything else).

    python3 tests/soak.py ./blep-host 120
"""
import http.client, json, os, random, shutil, socket, subprocess, sys, tempfile, threading, time, urllib.parse

BIN, SECONDS = sys.argv[1], int(sys.argv[2])
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
tmp = tempfile.mkdtemp(prefix="blep-soak-")
pkgs = os.path.join(tmp, "pkgs"); os.mkdir(pkgs)
with open(os.path.join(pkgs, "small.pkg"), "wb") as f: f.write(b"\x7fCNT" + os.urandom(256 * 1024))
with open(os.path.join(pkgs, "page.html"), "wb") as f: f.write(b"<html>" * 100)

def free_port():
    s = socket.socket(); s.bind(("127.0.0.1", 0)); p = s.getsockname()[1]; s.close(); return p
FP, BP = free_port(), free_port()
env = dict(os.environ, TMPDIR=tmp, BLEP_DEBRID_API=f"http://127.0.0.1:{FP}/rd/rest/1.0",
           # the fast relay for links on this computer, windows from 48 MiB,
           # every byte of a generated package checked, no rate guard (a
           # loaded test machine is slower than its floor)
           BLEP_FAST_ALL="1", BLEP_FAST_MIN_SIZE=str(48 << 20), BLEP_SIM_VERIFY="1",
           BLEP_TEST_FAST_GUARD="0")
files = subprocess.Popen([sys.executable, "-I", f"{ROOT}/tools/testserver.py", "--dir", pkgs, "--port", str(FP), "--bind", "127.0.0.1"],
                         stderr=subprocess.DEVNULL, env=env)
blep = subprocess.Popen([BIN, str(BP)], stdout=open(os.path.join(tmp, "blep.log"), "wb"), stderr=subprocess.STDOUT, env=env)
time.sleep(1.0)

def req(method, path, body=None, headers=None, timeout=15):
    c = http.client.HTTPConnection("127.0.0.1", BP, timeout=timeout)
    c.request(method, path, body=body, headers=headers or {})
    r = c.getresponse(); d = r.read(); c.close(); return r.status, d

def sample():
    rss = int(subprocess.run(["ps", "-o", "rss=", "-p", str(blep.pid)], capture_output=True, text=True).stdout or 0)
    fds = len(subprocess.run(["lsof", "-p", str(blep.pid)], capture_output=True, text=True).stdout.splitlines()) - 1
    thr = len(subprocess.run(["ps", "-M", "-p", str(blep.pid)], capture_output=True, text=True).stdout.splitlines()) - 1
    return rss, fds, thr

F = f"http://127.0.0.1:{FP}"
n_counter = [0]
def link(name="small.pkg"):
    n_counter[0] += 1
    return f"{F}/f/{name}#n={n_counter[0]}"
actions = [
    lambda: req("GET", "/"), lambda: req("GET", "/api"), lambda: req("GET", "/api/jobs"),
    lambda: req("GET", "/blep.js"), lambda: req("GET", "/favicon.svg"), lambda: req("GET", "/api/openapi.json"),
    lambda: req("POST", "/api/install", f"{F}/f/nope.pkg"),
    lambda: req("POST", "/api/install", link("page.html")),
    lambda: req("POST", "/api/install", f"http://127.0.0.1:{free_port()}/x.pkg"),
    lambda: req("GET", "/api/install?as=image&url=" + urllib.parse.quote(f"{F}/f/nope.pkg", safe="")),
    lambda: req("GET", "/?uri=" + f"{F}/f/nope.pkg"),
    lambda: req("POST", "/api/install", os.urandom(random.randint(0, 3000))),
    lambda: req("POST", "/api/install", json.dumps({"urls": [f"{F}/f/nope.pkg"] * 20, "notify": True})),
    lambda: req("GET", "/api/debrid"),
    lambda: req("POST", "/api/install", "http://hoster.test/gone"),
    lambda: req("POST", "/api/install", link()),   # a real install: fills and recycles job slots
]
def raw():
    with socket.create_connection(("127.0.0.1", BP), timeout=5) as s:
        s.sendall((f"{F}/f/nope.pkg\n").encode()); s.shutdown(socket.SHUT_WR)
        while s.recv(4096): pass
def slow():   # a client that sends half a request and waits
    s = socket.create_connection(("127.0.0.1", BP), timeout=30)
    s.sendall(b"GET /api HTTP/1.1\r\nHost: x\r\n"); time.sleep(random.uniform(1, 12)); s.close()
actions += [raw, slow]

# ---- installs through the fast relay -----------------------------------------
MiB = 1 << 20
fast_counts = {"done": 0, "cancelled": 0, "bad": []}
def hoster(size, behaviours=""):
    """A hoster link the fake debrid service turns into a generated package."""
    n_counter[0] += 1
    path = f"tag/s{n_counter[0]}/{behaviours}/gen/{size}/game.pkg".replace("//", "/")
    return f"http://hoster.test/dl/16/http/{FP}/{path}"
def fast_install(pattern, size, behaviours=""):
    st, d = req("POST", "/api/install", json.dumps({"url": hoster(size, behaviours), "name": "sim:" + pattern}))
    return json.loads(d)["ids"][0]
def fast_wait(job_id, pattern):
    end = time.time() + 240
    while time.time() < end:
        st, d = req("GET", f"/api/jobs/{job_id}")
        if st == 404:
            return   # dropped from the list of 32: it had finished
        job = json.loads(d)
        if job["state"] in ("done", "failed", "handed"):
            if pattern.startswith("cancel") and job["state"] == "failed":
                fast_counts["cancelled"] += 1
            elif job["state"] == "done" and job["done"] == job["total"]:
                fast_counts["done"] += 1
            else:
                fast_counts["bad"].append(job)
            return
        time.sleep(0.5)
    fast_counts["bad"].append({"id": job_id, "pattern": pattern, "state": "never finished"})
def fast_one(pattern, size, behaviours=""):
    return lambda: fast_wait(fast_install(pattern, size, behaviours), pattern)
def fast_pair():
    ids = [fast_install("ps5", 96 * MiB, "rate/16384"), fast_install("ps4", 96 * MiB, "rate/16384")]
    for job_id in ids:
        fast_wait(job_id, "ps5")
fast_actions = [
    fast_one("ps5", 128 * MiB, "drop/4"),
    fast_one("ps4", 128 * MiB, "drop/5"),
    fast_one("ps5", 96 * MiB, "stall/3/2000000"),
    fast_one("pause:12:40", 128 * MiB, "rate/16384"),
    fast_one("cancel:30:3", 256 * MiB, "rate/8192"),
    fast_one("seek", 320 * MiB),
    fast_one("slow:16384", 96 * MiB),
    fast_pair,
]
actions += [lambda: random.choice(fast_actions)()]   # one request in 19

# one debrid token for the debrid actions
req("POST", "/api/debrid", json.dumps({"token": "goodtoken123"}))
counts = {"ok": 0, "err": 0}
errors = []
stop = 0
def worker():
    while time.time() < stop:
        try:
            random.choice(actions)(); counts["ok"] += 1
        except Exception as e:
            counts["err"] += 1
            errors.append(repr(e))
# A short run of the same mix first: a process that has just started holds
# almost nothing, and what its allocator and its threads' stacks keep after
# the first requests is not a leak. Memory is compared with the state after
# that.
WARM = min(20, SECONDS)
stop = time.time() + WARM
warm = [threading.Thread(target=worker) for _ in range(8)]
for t in warm: t.start()
for t in warm: t.join()
time.sleep(20)   # windows end 15 s after their last request at the latest
print("warm-up: %d requests, %d failed" % (counts["ok"], counts["err"]), flush=True)
stop = time.time() + SECONDS
threads = [threading.Thread(target=worker) for _ in range(8)]
start = sample(); print("start  rss_kb=%d fds=%d threads=%d" % start, flush=True)
peak = [start[0]]
def watch_rss():   # the most memory held, sampled twice a second
    while time.time() < stop + 5:
        out = subprocess.run(["ps", "-o", "rss=", "-p", str(blep.pid)], capture_output=True, text=True).stdout
        peak[0] = max(peak[0], int(out or 0))
        time.sleep(0.5)
threading.Thread(target=watch_rss, daemon=True).start()
for t in threads: t.start()
samples = []
while any(t.is_alive() for t in threads):
    time.sleep(15); s = sample(); samples.append(s); print("during rss_kb=%d fds=%d threads=%d" % s, flush=True)
for t in threads: t.join()
time.sleep(20)   # let slow clients time out and jobs settle
end = sample(); print("after  rss_kb=%d fds=%d threads=%d" % end)
st, d = req("GET", "/api/jobs"); jobs = json.loads(d)["jobs"]
print("requests ok=%d err=%d; alive=%s; /api/jobs=%d entries; status=%d" % (counts["ok"], counts["err"], blep.poll() is None, len(jobs), st))
# (an install the simulated user cancelled ends as failed: that is its end)
states = sorted(set(j["state"] for j in jobs if not (j["name"].startswith("sim:cancel") and j["state"] == "failed")))
print("job states:", states)
fast = json.loads(req("GET", "/api/fast")[1])["fast"]
print("fast installs: done=%d cancelled=%d bad=%d; left in /api/fast: %s" % (
    fast_counts["done"], fast_counts["cancelled"], len(fast_counts["bad"]), json.dumps(fast)))
for bad in fast_counts["bad"][:5]: print("bad:", bad)
for e in errors[:5]: print("error:", e)
print("rss: start %d MiB, peak %d MiB, after %d MiB" % (start[0] // 1024, peak[0] // 1024, end[0] // 1024))
blep.terminate(); files.terminate()
# Pass: no request failed, blep still answers, every real install finished,
# and open files and threads are back where they started; every install
# through the fast relay was exact, nothing of the windows is left, and
# the memory came back and was never more than the windows may hold.
ok = (counts["err"] == 0 and st == 200 and states == ["done"] and
      end[1] <= start[1] + 2 and end[2] <= start[2] + 1 and
      not fast_counts["bad"] and fast_counts["done"] > 0 and
      fast["windows"] == 0 and fast["mapped"] == 0 and fast["workers"] == 0 and
      fast["links"] == [] and
      end[0] <= start[0] + 8 * 1024 and peak[0] <= start[0] + (216 + 24) * 1024)
print("PASS" if ok else "FAIL")
shutil.rmtree(tmp, ignore_errors=True)
sys.exit(0 if ok else 1)
