#!/usr/bin/env python3
"""Tests of the tile in the Media tab (src/tile.c) on the desktop build.

A folder stands for the console's /user/app (see platform_host.c). The tests
look at the files in it, not only at what blep says.

    python3 tests/test_tile.py ./blep-host
"""

import json
import os
import re
import shutil
import stat
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from test_host import free_port, request, wait_port  # noqa: E402

ICON = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "web", "tile.png")


class Console:
    def __init__(self, binary, **env):
        self.tmp = tempfile.mkdtemp(prefix="blep-tile-")
        self.apps = os.path.join(self.tmp, "app")
        self.sys = os.path.join(self.apps, "BLEP00001", "sce_sys")
        self.log = os.path.join(self.tmp, "blep.log")
        os.mkdir(self.apps)
        self.env = dict(os.environ, TMPDIR=self.tmp, BLEP_APP_DIR=self.apps)
        self.env.update(env)
        for attempt in range(3):   # another program can take the free port first
            self.port = free_port()
            with open(self.log, "ab") as out:
                self.proc = subprocess.Popen([os.path.abspath(binary), str(self.port)],
                                             stdout=out, stderr=subprocess.STDOUT, env=self.env,
                                             umask=0o077)
            try:
                wait_port(self.port)
                return
            except RuntimeError:
                if self.proc.poll() is None or attempt == 2:
                    raise

    def close(self):
        self.proc.kill()
        self.proc.wait(timeout=5)
        shutil.rmtree(self.tmp, ignore_errors=True)

    def tile(self, method="GET"):
        status, _, body = request(self, method, "/api/tile")
        return status, json.loads(body)

    def param(self):
        with open(os.path.join(self.sys, "param.json")) as f:
            return json.load(f)

    def registered(self):
        with open(self.log) as f:
            return f.read().count("app BLEP00001 registered")


def test_added_on_request_only(binary):
    c = Console(binary)
    try:
        assert c.tile() == (200, {"ok": True, "added": False})
        assert os.listdir(c.apps) == []
        assert c.tile("POST") == (200, {"ok": True, "added": True})
        assert c.tile() == (200, {"ok": True, "added": True})
        param = c.param()
        assert param["titleId"] == "BLEP00001" and param["applicationCategoryType"] == 65536
        assert param["deeplinkUri"] == f"http://127.0.0.1:{c.port}/"
        assert param["localizedParameters"]["en-US"]["titleName"] == "blep"
        with open(ICON, "rb") as want, open(os.path.join(c.sys, "icon0.png"), "rb") as got:
            assert want.read() == got.read()
        # the home screen reads them as another user, whatever blep's umask
        for path, mode in ((c.sys, 0o755), (os.path.dirname(c.sys), 0o755),
                           (os.path.join(c.sys, "param.json"), 0o644),
                           (os.path.join(c.sys, "icon0.png"), 0o644)):
            assert stat.S_IMODE(os.stat(path).st_mode) == mode, path
        assert c.registered() == 1
    finally:
        c.close()


def test_again_and_an_older_one(binary):
    c = Console(binary)
    try:
        c.tile("POST")
        # deleted on the home screen, but its files stayed
        assert c.tile("POST") == (200, {"ok": True, "added": True})
        assert c.registered() == 2
        for name in ("param.json", "icon0.png"):
            path = os.path.join(c.sys, name)
            with open(path, "rb") as f:
                good = f.read()
            for other in (good[:-1], good + b"x", b"y" + good[1:], b""):
                with open(path, "wb") as f:
                    f.write(other)
                assert c.tile()[1]["added"] is False, (name, len(other))
                assert c.tile("POST")[1]["added"] is True
                with open(path, "rb") as f:
                    assert f.read() == good
        shutil.rmtree(os.path.dirname(c.sys))
        assert c.tile()[1]["added"] is False
    finally:
        c.close()


def test_refused_leaves_nothing(binary):
    c = Console(binary, BLEP_APP_REFUSED="80A30001")
    try:
        status, res = c.tile("POST")
        assert status == 409 and res["code"] == "tile" and "0x80A30001" in res["error"], res
        assert os.listdir(c.apps) == []
        # an older one that is there stays
        os.makedirs(c.sys)
        with open(os.path.join(c.sys, "param.json"), "w") as f:
            f.write("{}")
        assert c.tile("POST")[0] == 409
        assert os.path.exists(os.path.join(c.sys, "param.json"))
    finally:
        c.close()


def test_no_place_for_it(binary):
    c = Console(binary, BLEP_APP_DIR="/nonexistent")
    try:
        status, res = c.tile("POST")
        assert status == 409 and res["code"] == "tile" and "written" in res["error"], res
        assert c.tile() == (200, {"ok": True, "added": False})
    finally:
        c.close()


def test_the_api_names_it(binary):
    c = Console(binary)
    try:
        info = json.loads(request(c, "GET", "/api")[2])
        assert "media-tile" in info["features"]
        assert info["address"] is None or \
            re.fullmatch(rf"http://\d+\.\d+\.\d+\.\d+:{c.port}", info["address"]), info
        assert "127.0.0.1" not in (info["address"] or "")
        assert request(c, "DELETE", "/api/tile")[0] == 405
        with open(os.path.join(os.path.dirname(ICON), "..", "docs", "openapi.json")) as f:
            spec = json.load(f)["components"]["schemas"]
        assert set(info["features"]) <= set(spec["Info"]["properties"]["features"]["items"]["enum"])
        assert "tile" in spec["Code"]["enum"]
    finally:
        c.close()


TESTS = [v for k, v in list(globals().items()) if k.startswith("test_")]


def main():
    if len(sys.argv) != 2:
        print(__doc__)
        return 2
    failed = 0
    for test in TESTS:
        start = time.time()
        try:
            test(sys.argv[1])
        except Exception as e:   # report every test, then fail at the end
            failed += 1
            print(f"FAIL {test.__name__}: {type(e).__name__}: {e}")
        else:
            print(f"ok   {test.__name__} ({time.time() - start:.1f}s)")
    print(f"{len(TESTS) - failed}/{len(TESTS)} passed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
