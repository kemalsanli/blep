#!/usr/bin/env python3
"""Tests of what blep knows about a package's title on the desktop build: its
own name and picture (src/title.c), and whether the console still has it.

    python3 tests/test_titles.py ./blep-host
"""

import json
import os
import shutil
import struct
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from test_host import Env, api, free_port, request, wait_job, wait_port  # noqa: E402


class Console(Env):
    """An Env whose console has a folder for each installed title."""

    def __init__(self, binary):
        super().__init__(binary)
        self.apps = os.path.join(self.tmp, "app")
        os.mkdir(self.apps)
        self.procs.pop().kill()
        self.port = free_port()
        self.blep = self.spawn([self.binary, str(self.port)], "blep", {"BLEP_APP_DIR": self.apps})
        wait_port(self.port)

    def install(self, name="game.pkg"):
        """Installs a package; the title's folder appears with it."""
        status, res = api(self, "POST", "/api/install", self.url("f", name))
        assert status == 200 and res["ok"], res
        job = wait_job(self, res["ids"][0])
        assert job["state"] == "done", job
        folder = os.path.join(self.apps, job["content_id"][7:16])
        os.mkdir(folder)
        return res["ids"][0], folder


PNG = b"\x89PNG\r\n\x1a\n" + bytes(range(256)) * 300


def sfo(**values):
    """A param.sfo, as in a PS4 package."""
    keys = data = table = b""
    for key, value in sorted(values.items()):
        value = value.encode() + b"\0"
        table += struct.pack("<HHIII", len(keys), 0x0204, len(value), len(value), len(data))
        keys += key.encode() + b"\0"
        data += value
    start = 20 + len(table)
    return b"\0PSF" + struct.pack("<IIII", 0x101, start, start + len(keys), len(values)) + table + keys + data


def package(content_id, *entries, ps5=0, flags=0, size=1 << 20):
    """A package with a table of (id, bytes); ps5: how far into the file."""
    table, body, at = b"", b"", 0x4000
    for number, data in entries:
        table += struct.pack(">6I8x", number, 0, flags, 0, at + len(body), len(data))
        body += data + bytes(-len(data) % 16)
    head = b"\x7fCNT" + bytes(12) + struct.pack(">I4xI", len(entries), 0x2000)
    head = head.ljust(0x40, b"\0") + content_id.encode()
    cnt = (head.ljust(0x2000, b"\0") + table).ljust(at, b"\0") + body
    if ps5:
        cnt = (b"\x7fFIH".ljust(0x58, b"\0") + struct.pack("<Q", ps5)).ljust(ps5, b"\0") + cnt
    return cnt.ljust(size, b"\0")


def param(**names):
    names = {k.replace("_", "-"): {"titleName": v} for k, v in names.items()}
    return json.dumps({"ageLevel": {"default": 0}, "localizedParameters":
                       dict(names, defaultLanguage=next(iter(names)))}, indent=2).encode()


def sent(env, data, name="game1.pkg", **more):
    """Installs a package made of data; returns its job and what the installer got."""
    with open(os.path.join(env.pkg_dir, name), "wb") as f:
        f.write(data)
    body = dict({"url": env.url("f", name)}, **more)
    status, res = api(env, "POST", "/api/install", json.dumps(body), {"Content-Type": "application/json"})
    assert status == 200 and res["ok"], res
    return wait_job(env, res["ids"][0])


def test_name_and_picture_of_a_ps5_package(env):
    cid = "EP0001-PPSA00001_00-0000000000000001"
    job = sent(env, package(cid, (0x2000, param(en_US="Space \"Puzzle\" II\u2122 \U0001f697", de_DE="x")), (0x1200, PNG),
                            ps5=0x90000, size=1 << 21))
    assert job["name"] == "Space \"Puzzle\" II\u2122 \U0001f697" and job["state"] == "done", job
    assert job["cover"] == f"/cover/{cid}.png" and job["icon"] == ""
    status, headers, body = request(env, "GET", job["cover"])
    assert status == 200 and headers["Content-Type"] == "image/png" and body == PNG
    with open(os.path.join(env.tmp, "blep.log")) as f:
        assert f"http://127.0.0.1:{env.port}/cover/{cid}.png" in f.read(), "the installer gets the picture"


def test_name_and_picture_of_a_ps4_package(env):
    cid = "EP0001-CUSA00001_00-0000000000000001"
    job = sent(env, package(cid, (0x1000, sfo(TITLE="  A Game:\n Again ", CATEGORY="gd")), (0x1200, PNG)))
    assert job["name"] == "A Game:  Again" and job["cover"] == f"/cover/{cid}.png", job
    job = sent(env, package(cid, (0x1000, sfo(TITLE="A Game", CATEGORY="gp"))), "patch.pkg")
    assert job["name"] == "A Game (update)", job


def test_what_the_sender_says_stays(env):
    data = package("EP0001-CUSA00001_00-0000000000000001", (0x1000, sfo(TITLE="Inside")), (0x1200, PNG))
    assert sent(env, data, name="game1.pkg")["name"] == "Inside"
    with open(os.path.join(env.pkg_dir, "game1.pkg"), "wb") as f:
        f.write(data)
    for name, want in (("Mine", "Mine"), ("game1", "Inside"), ("GAME1.PKG", "Inside"), ("game", "game")):
        status, res = api(env, "POST", "/api/install", json.dumps({"url": env.url("f", "game1.pkg"), "name": name}),
                          {"Content-Type": "application/json"})
        assert wait_job(env, res["ids"][0])["name"] == want, name
    icon = env.url("f", "own.png")
    status, res = api(env, "POST", "/api/install", json.dumps({"url": env.url("f", "game1.pkg"), "icon": icon}),
                      {"Content-Type": "application/json"})
    job = wait_job(env, res["ids"][0])
    assert job["icon"] == icon and "cover" not in job and job["name"] == "Inside", job


def test_packages_without_a_name_install_as_before(env):
    cid = "EP0001-CUSA00001_00-0000000000000001"
    good = package(cid, (0x1000, sfo(TITLE="x")), (0x1200, PNG))
    broken = {
        "random": b"\x7fCNT" + os.urandom(200000),
        "zeros": b"\x7fCNT" + bytes(200000),
        "tiny": b"\x7fCNT",
        "encrypted": package(cid, (0x1000, sfo(TITLE="x")), (0x1200, PNG), flags=0x80000000),
        "no-picture": package(cid, (0x1200, b"GIF89a" + bytes(5000))),
        "cut": good[:0x4010],
        "far": b"\x7fFIH".ljust(0x58, b"\0") + struct.pack("<Q", 1 << 45) + bytes(5000),
        "loop": b"\x7fFIH".ljust(0x58, b"\0") + struct.pack("<Q", 0) + bytes(5000),
        "json": package(cid, (0x2000, b'{"localizedParameters": {"defaultLanguage": "en-US", "en-US": {"titleName": ')),
        "cut-in-an-escape": package(cid, (0x2000, b'{"localizedParameters": {"en-US": {"titleName": "' + b"A" * 90 + b"\\")),
        "cut-in-a-name": package(cid, (0x2000, b'{"localizedParameters": {"en-US": {"titleName": "' + b"A" * 90)),
        "cut-in-a-language": package(cid, (0x2000, b'{"localizedParameters": {"defaultLanguage": "en-\\x')),
        "deep": package(cid, (0x2000, b"[" * 50000)),
    }
    for name, data in broken.items():
        job = sent(env, data, f"{name}.pkg")
        assert job["state"] == "done" and job["name"] == f"{name}.pkg" and "cover" not in job, (name, job)


def test_a_relayed_link_is_read_from_memory_first(env):
    """The relay's probe has the start of the file: it is not asked for twice."""
    cid = "EP0001-PPSA00001_00-0000000000000001"
    data = package(cid, (0x2000, param(en_US="Relayed")), (0x1200, PNG), ps5=0x90000, size=1 << 21)
    job = sent(env, data, "relayed.pkg", route="relay")
    assert job["name"] == "Relayed" and job["cover"] == f"/cover/{cid}.png", job
    ours = [r["range"] for r in env.requests() if "relayed.pkg" in r["path"] and (r["agent"] or "").startswith("blep/")]
    assert ours.count("bytes=0-65535") == 1, ours


def test_pictures_are_only_of_packages(env):
    for path in ("/cover/", "/cover/x.png", "/cover/../api.png", "/cover/%2e%2e.png", "/cover/" + "A" * 300 + ".png"):
        assert request(env, "GET", path)[0] in (400, 404), path
    assert request(env, "POST", "/cover/x.png")[0] == 405


def test_only_the_last_pictures_are_kept(env):
    ids = [f"EP0001-CUSA{n:05d}_00-0000000000000001" for n in range(10)]
    for n, cid in enumerate(ids):
        sent(env, package(cid, (0x1200, PNG + bytes([n]))), f"g{n}.pkg")
    found = [request(env, "GET", f"/cover/{cid}.png") for cid in ids]
    assert [status for status, _, _ in found] == [404] * 2 + [200] * 8
    assert all(body == PNG + bytes([n + 2]) for n, (_, _, body) in enumerate(found[2:]))


def job_of(env, job_id):
    return next(j for j in api(env, "GET", "/api/jobs")[1]["jobs"] if j["id"] == job_id)


def until(what, timeout=8):
    end = time.time() + timeout
    while time.time() < end:
        if what():
            return
        time.sleep(0.2)
    raise AssertionError("did not happen in time")


def test_a_deleted_title_is_not_installed(env):
    first, folder = env.install()
    second, _ = env.install()
    until(lambda: job_of(env, first).get("installed") is True)
    until(lambda: job_of(env, second).get("installed") is True)
    shutil.rmtree(folder)
    until(lambda: job_of(env, first).get("installed") is False)
    assert job_of(env, first)["state"] == "done", "the job itself stays as it was"
    assert job_of(env, second)["installed"] is True
    assert api(env, "GET", f"/api/jobs/{first}")[1]["installed"] is False


def test_installed_again(env):
    job, folder = env.install()
    until(lambda: job_of(env, job).get("installed") is True)
    os.rmdir(folder)
    until(lambda: job_of(env, job).get("installed") is False)
    os.mkdir(folder)
    until(lambda: job_of(env, job).get("installed") is True)


def test_not_listed_yet_is_not_deleted(env):
    """Right after an install the console may need a moment to list it."""
    job, folder = env.install()
    os.rmdir(folder)
    end = time.time() + 5
    while time.time() < end:
        assert job_of(env, job).get("installed") is not False
        time.sleep(0.5)


def test_only_finished_jobs_say_it(env):
    status, res = api(env, "POST", "/api/install", env.url("f"))
    assert status == 200 and res["ok"], res
    states = set()
    until(lambda: states.add(job_of(env, res["ids"][0])["state"]) or "done" in states)
    first = api(env, "GET", "/api/jobs")[1]["jobs"][0]
    assert first["state"] == "done" and "installed" not in first, first
    assert "installed" in api(env, "GET", "/api")[1]["features"]


def main():
    tests = [(n, f) for n, f in sorted(globals().items()) if n.startswith("test_") and callable(f)]
    passed = 0
    for name, func in tests:
        env = Console(sys.argv[1])
        start = time.time()
        try:
            func(env)
            passed += 1
            print(f"ok   {name} ({time.time() - start:.1f}s)")
        except Exception as e:  # noqa: BLE001
            print(f"FAIL {name}: {type(e).__name__}: {e}")
        finally:
            env.close()
    print(f"\n{passed}/{len(tests)} passed")
    return 0 if passed == len(tests) else 1


if __name__ == "__main__":
    sys.exit(main())
