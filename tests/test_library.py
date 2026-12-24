#!/usr/bin/env python3
"""Tests of the library (src/library.c, src/listing.c) on the desktop build:
the listings that file servers make, the setting, who may read it, and what
happens when the file server misbehaves.

tests/listings holds answers recorded from real servers (their styles and
scripts cut out), and three written by hand in the form nginx and IIS use.

    python3 tests/test_library.py ./blep-host
"""

import http.server
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import urllib.parse

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from test_host import free_port, request, wait_port  # noqa: E402
from test_titles import PNG, package, param, sfo  # noqa: E402

SLOW = 20 if "asan" in " ".join(sys.argv) or "tsan" in " ".join(sys.argv) else 6   # seconds; a second on a computer that has nothing else to do
JSON = {"Content-Type": "application/json"}
LONG = "a-very-long-name-that-servers-cut-in-their-listing-because-it-does-not-fit-in-the-column-v1.02.pkg"
NAMES = sorted(["A & B <1> #2 100%.pkg", "Game One.pkg", "UPPER.PKG", LONG, "big.pkg",
                "it's 50% \"off\".pkg", "\u00c7ok g\u00fczel oyun.pkg"])


class Files(http.server.BaseHTTPRequestHandler):
    """The file server: what it answers is in pages, by path."""
    protocol_version = "HTTP/1.1"

    def do_GET(self):
        self.server.seen.append((self.path, dict(self.headers)))
        answer = self.server.pages.get(self.path)
        if callable(answer):
            return answer(self)
        if answer is None:
            return self.send(404, b"no")
        body, kind = answer if isinstance(answer, tuple) else (answer, None)
        body = body.encode() if isinstance(body, str) else body
        ranged = self.headers.get("Range")
        if ranged:
            first, last = (int(n) for n in ranged[6:].split("-"))
            part = body[first:last + 1]
            return self.send(206 if part else 416, part,
                             {"Content-Range": f"bytes {first}-{first + len(part) - 1}/{len(body)}"})
        kind = kind or ("application/json" if body[:1] in (b"[", b"{") else "text/html")
        self.send(200, body, {"Content-Type": kind})

    def send(self, status, body, headers=None):
        self.send_response(status)
        for name, value in (headers or {}).items():
            self.send_header(name, value)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *args):
        pass


class Setup:
    def __init__(self, binary, **env):
        self.binary = os.path.abspath(binary)
        self.tmp = tempfile.mkdtemp(prefix="blep-library-")
        self.apps = os.path.join(self.tmp, "app")
        os.mkdir(self.apps)
        self.env = dict(os.environ, TMPDIR=self.tmp, BLEP_APP_DIR=self.apps, BLEP_TEST_HOSTS="nas.test=127.0.0.1")
        self.env.update(env)
        self.files = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Files)
        self.files.daemon_threads = True
        self.files.handle_error = lambda *a: None   # blep left: it had enough
        self.files.pages, self.files.seen = {}, []
        self.pages, self.seen = self.files.pages, self.files.seen
        threading.Thread(target=self.files.serve_forever, daemon=True).start()
        self.base = f"http://127.0.0.1:{self.files.server_address[1]}"
        self.proc = None
        self.start()

    def start(self):
        if self.proc:
            self.proc.kill()
            self.proc.wait(timeout=5)
        self.port = free_port()
        with open(os.path.join(self.tmp, "blep.log"), "ab") as out:
            self.proc = subprocess.Popen([self.binary, str(self.port)], stdout=out, stderr=subprocess.STDOUT,
                                         env=self.env)
        wait_port(self.port, proc=self.proc, log=os.path.join(self.tmp, "blep.log"))

    def close(self):
        self.proc.kill()
        self.proc.wait(timeout=5)
        self.files.shutdown()
        self.files.server_close()
        shutil.rmtree(self.tmp, ignore_errors=True)

    def call(self, method, path, body=None, headers=None):
        status, head, data = request(self, method, path, None if body is None else json.dumps(body),
                                     dict(JSON, **(headers or {})))
        return status, json.loads(data)

    def set(self, url, name="", ok=True):
        status, d = self.call("POST", "/api/library", {"url": url, "name": name})
        assert d["ok"] is ok and (status == 200) is ok, (url, status, d)
        assert ok or d["code"] == "library", d
        return d

    def list(self, path=""):
        return self.call("GET", "/api/library/list?path=" + urllib.parse.quote(path, safe=""))


def listing(name):
    with open(os.path.join(HERE, "listings", name + ".txt"), encoding="utf-8", newline="") as f:
        return f.read()


# ---- what servers send -------------------------------------------------------

def test_recorded_listings(s):
    """Seven real servers and one folder with awkward names in it."""
    for name in ("python", "apache", "apache-fancy", "caddy", "caddy-html", "serve", "http-server"):
        s.pages["/"] = listing(name)
        d = s.set(s.base)
        assert (d["folders"], d["packages"]) == (2, 7), (name, d)
        status, d = s.list()
        assert status == 200 and not d["truncated"], (name, d)
        assert sorted(p["name"] for p in d["packages"]) == NAMES, (name, d)
        assert sorted(f["name"] for f in d["folders"]) == ["PS4 Games & more", "T\u00fcrk\u00e7e"], (name, d)
        for p in d["packages"]:
            assert p["url"].startswith(s.base + "/") and p["url"].isascii(), (name, p)
            assert urllib.parse.unquote(p["url"][len(s.base) + 1:]) == p["name"], (name, p)
            assert "title" not in p, (name, p)
        icons = {p["name"]: p["icon"] for p in d["packages"] if "icon" in p}
        assert icons == {"Game One.pkg": s.base + "/Game%20One.png"}, (name, icons)
        sizes = {p["name"]: p.get("size") for p in d["packages"]}
        if name in ("apache-fancy", "caddy", "caddy-html", "serve"):
            assert sizes["big.pkg"] == 3 << 30 and sizes["UPPER.PKG"] == 12, (name, sizes)
        else:
            assert set(sizes.values()) == {None}, (name, sizes)


def test_other_forms(s):
    for name, folders, packages in (
            ("nginx", ["PS4"], {"A & B [CUSA00001] v1.02.pkg": 10307921510,
                                "a-very-long-name-that-servers-cut-in-their-listing-v1.02.pkg": 1024}),
            ("nginx-json", ["PS4"], {"A & B [CUSA00001] v1.02.pkg": 10307921510}),
            ("iis", ["PS4"], {"one.pkg": None, "two.pkg": None}),
            ("table-with-sorting", ["PS4", "Rock & Roll"], {"abcd.pkg": int(9.6 * (1 << 30) + .5)})):
        s.pages["/games/"] = listing(name)
        s.set(s.base + "/games")
        d = s.list()[1]
        assert [f["name"] for f in d["folders"]] == folders, (name, d)
        assert {p["name"]: p.get("size") for p in d["packages"]} == packages, (name, d)


def test_the_json_that_the_docs_describe(s):
    s.pages["/games/blep.json"] = json.dumps({"other": [1, {"a": [None, True]}], "entries": [
        {"name": "one.pkg", "title": "The First", "icon": "art/one.webp", "size": 5},
        {"url": "/elsewhere/two.pkg?key=1#x", "title": "Two \u2122 \"q\"", "size": "1.5 GB"},
        {"url": f"http://127.0.0.1:1/three.pkg", "cover": "http://evil.test/x.png"},
        {"url": "http://evil.test/four.pkg"},
        {"name": "PS4", "dir": True}, {"name": "ps5.json", "title": "PS5", "dir": True},
        {"name": "readme.txt"}, {"name": ""}, {}, 7, {"size": -1, "name": "minus.pkg"},
        {"name": "../up.pkg"}, {"name": "a/b.pkg"}, {"name": "Sp #1.pkg", "url": "/files/42/download?x=1"},
        {"name": "plain", "url": "/files/43/download"},
        {"name": "One", "url": "/dl.pkg?id=1"}, {"name": "Two", "url": "/dl.pkg?id=2"}, {"url": "/dl.pkg?id=2"},
        {"name": "based.pkg", "base": "/srv"}]})
    s.pages["/games/ps5.json"] = '[{"name": "five.pkg"}]'
    s.set(s.base + "/games/blep.json")
    d = s.list()[1]
    assert d["folders"] == [{"name": "PS4", "path": "PS4/"},
                            {"name": "ps5.json", "path": "ps5.json", "title": "PS5"}], d
    assert d["packages"][:3] == [
        {"name": "one.pkg", "url": s.base + "/games/one.pkg", "size": 5, "icon": s.base + "/games/art/one.webp",
         "title": "The First"},
        {"name": "two.pkg", "url": s.base + "/elsewhere/two.pkg?key=1", "size": 3 << 29, "title": "Two \u2122 \"q\""},
        {"name": "three.pkg", "url": "http://127.0.0.1:1/three.pkg"}], d
    names = [p["name"] for p in d["packages"][3:]]
    assert names == ["minus.pkg", "../up.pkg", "a/b.pkg", "Sp #1.pkg", "One", "Two", "based.pkg"], names
    assert d["packages"][6]["url"] == s.base + "/files/42/download?x=1", d
    for p in d["packages"][4:6]:
        assert p["url"].count("/") == 4, ("a name is one name, not a way", p)
    d = s.list("ps5.json")[1]
    assert [p["url"] for p in d["packages"]] == [s.base + "/games/five.pkg"], d


def test_the_examples_in_the_docs(s):
    """Every list in LIBRARY.md and STANDARD.md is one that blep reads whole."""
    lists = []
    for name in ("LIBRARY.md", "STANDARD.md"):
        with open(os.path.join(HERE, "..", "docs", name), encoding="utf-8") as f:
            blocks = re.findall(r"```json\n(.*?)```", f.read(), re.S)
        lists += [b for b in map(json.loads, blocks) if "entries" in b]
    assert len(lists) == 2, lists
    for given in lists:
        s.pages["/games/"] = json.dumps(given)
        s.set(s.base + "/games/")
        d = s.list()[1]
        want = given["entries"]
        assert len(d["folders"]) == sum(1 for e in want if e.get("dir")), d
        assert len(d["packages"]) == sum(1 for e in want if not e.get("dir")), d
        assert sorted(x["title"] for x in d["folders"] + d["packages"] if "title" in x) == \
            sorted(e["title"] for e in want if "title" in e), d


def test_folders_below_and_nothing_else(s):
    s.pages["/a%20b/"] = ('<a href="..">up</a> <a href="/">root</a> <a href="./">here</a> <a href="/a%20b/">here</a>'
                          '<a href="x/">x</a> <a href="x/y/">deep</a> <a href="/a b/%7a/">z</a> <a href="//evil.test/q/">q</a>'
                          '<a href="javascript:alert(1)">j</a> <a href="data:,x.pkg">d</a> <a href="//evil.test/q.pkg">q</a>'
                          '<!-- <a href="c.pkg">c</a> --> <A\nclass=x  HREF = one.pkg >1</a>'
                          '<a href="x%2fy/">slash</a> <a href="?C=N;O=D">sort</a> <a href="#x.pkg">#</a>')
    s.pages["/a%20b/x/"] = '<a href="../">up</a> <a href="s/">s</a> <a href="in.pkg">i</a>'
    s.set(s.base + "/a b")
    d = s.list()[1]
    assert [(f["name"], f["path"]) for f in d["folders"]] == [("x", "x/"), ("z", "%7a/"), ("x/y", "x%2fy/")], d
    assert [p["name"] for p in d["packages"]] == ["one.pkg"], d
    d = s.list("x/")[1]
    assert d["path"] == "x/" and [f["path"] for f in d["folders"]] == ["x/s/"], d
    assert d["packages"][0]["url"] == s.base + "/a%20b/x/in.pkg", d


def test_folders_with_odd_names(s):
    s.pages["/"] = "<a href='q\"x/'>q</a><a href='%22%5C/'>b</a>"
    s.pages["/q%22x/"] = s.pages['/q"x/'] = "<a href='in/'>i</a>"
    s.pages['/q"x/in/'] = s.pages["/q%22x/in/"] = "<a href='a.pkg'>a</a>"
    s.set(s.base)
    path = s.list()[1]["folders"][0]["path"]
    path = s.list(path)[1]["folders"][0]["path"]
    assert [p["name"] for p in s.list(path)[1]["packages"]] == ["a.pkg"], path


def test_paths_that_lead_out_are_refused(s):
    s.pages["/games/"] = "<a href='a.pkg'>a</a>"
    s.set(s.base + "/games/")
    asked = len(s.seen)
    for path in ("../", "/", "//evil.test/", "a/../../", "%2e%2e/", "a/%2E./", "x", "a?b/", "a#b/", "a\\b/",
                 "http://evil.test/", "x" * 1600 + "/", "a//b/"):
        status, d = s.list(path)
        assert status == 400 and d["code"] == "library", (path, status, d)
    assert len(s.seen) == asked, s.seen[asked:]


def test_a_name_from_the_server_is_only_text(s):
    s.pages["/"] = '<a href="%22%3E%3Cscript%3Ex%0a%00%ff.pkg">x</a><a href="%ed%a0%80.pkg">y</a>'
    s.set(s.base)
    names = [p["name"] for p in s.list()[1]["packages"]]
    assert names[0].startswith('">' + "<script>x\n") and len(names) == 2, names


# ---- the setting ---------------------------------------------------------------

def test_the_setting_is_kept(s):
    assert s.call("GET", "/api/library") == (200, {"ok": True, "set": False})
    assert s.list() == (404, {"ok": False, "error": "no file server is set", "code": "library_unset"})
    s.pages["/games/"] = "<a href='a.pkg'>a</a>"
    d = s.set(f"  {s.base}/games?x=1#y ", "  My \"Games\" \u00e7 ")
    assert (d["url"], d["name"], d["tile"]) == (s.base + "/games/", "My \"Games\" \u00e7", False), d
    s.start()
    d = s.call("GET", "/api/library")[1]
    assert (d["set"], d["url"], d["name"]) == (True, s.base + "/games/", "My \"Games\" \u00e7"), d
    s.set(s.base + "/nothing", ok=False)
    assert s.call("GET", "/api/library")[1]["url"] == s.base + "/games/", "a refused address changes nothing"
    assert s.set("") == {"ok": True, "set": False}
    s.start()
    assert s.call("GET", "/api/library")[1] == {"ok": True, "set": False}
    assert s.set("") == {"ok": True, "set": False}, "removing nothing is fine"


def test_a_broken_setting_is_not_used(s):
    s.pages["/"] = "<a href='a.pkg'>a</a>"
    s.set(s.base, "x")
    found = [os.path.join(d, "library") for d, _, files in os.walk(s.tmp) if "library" in files]
    assert len(found) == 1 and os.stat(found[0]).st_mode & 0o777 == 0o600, found
    for text in (b"", b"\n", b"ftp://x/\nname\n", b"http://x/y\nname\n", b"http://x/\n", b"\xff" * 5000,
                 b"http://x/\n\n", b"http://x/\nname"):
        with open(found[0], "wb") as f:
            f.write(text)
        s.start()
        assert s.call("GET", "/api/library")[1] == {"ok": True, "set": False}, text


def test_names_of_servers(s):
    port = s.files.server_address[1]
    s.pages["/"] = "<a href='a.pkg'>a</a>"
    assert s.set(f"nas.test:{port}")["name"] == "nas"
    assert s.set(f"127.0.0.1:{port}")["name"] == "127.0.0.1"
    assert s.set(f"127.0.0.1:{port}", "x" * 63)["name"] == "x" * 63
    assert s.set(f"127.0.0.1:{port}", "\u00e7" * 500)["name"] in ("127.0.0.1", "\u00e7" * 31)


def test_addresses_that_cannot_work(s):
    for url, words in (("smb://nas/games", "http:// and https://"), ("\\\\nas\\games", "http:// and https://"),
                       ("http://me:secret@nas/", "password"), ("me:secret@nas/x", "password"),
                       ("http://", "not the address"), ("http://a b:x/", "not the address"),
                       (s.base + "/missing/", "404"), ("127.0.0.1:1", "cannot be reached")):
        d = s.set(url, ok=False)
        assert words in d["error"], (url, d)
    status, d = s.call("POST", "/api/library", {"name": "x"})
    assert status == 400 and d["code"] == "bad_request", d


# ---- who may ask ---------------------------------------------------------------

def test_other_sites_get_nothing(s):
    s.pages["/"] = "<a href='a.pkg'>a</a>"
    s.set(s.base)
    paths = [("GET", "/api/library"), ("GET", "/api/library/list?path="), ("POST", "/api/library"),
             ("POST", "/api/library/tile"), ("GET", "/api/library/title?url=" + s.base + "/a.pkg"),
             ("GET", "/api/library/cover?url=" + s.base + "/a.pkg")]
    here = f"127.0.0.1:{s.port}"
    for method, path in paths:
        for headers in ({"Origin": "http://evil.test"}, {"Origin": "null"}, {"Origin": f"https://{here}"},
                        {"Sec-Fetch-Site": "cross-site"}, {"Sec-Fetch-Site": "same-site"},
                        {"Host": "evil.test"}, {"Host": "x.1.0.0.127.in-addr.arpa:2537"}, {"Host": "a.b.arpa"},
                        {"Host": "evil.test:2537", "Origin": "http://evil.test:2537"},
                        {"Referer": "http://evil.test/page"}, {"Referer": f"http://{here}.evil.test/"},
                        {"Referer": "https://evil.test/" + "x" * 500},
                        {"Origin": "http://127.0.0.1:1"}):
            status, d = s.call(method, path, {"url": ""} if method == "POST" else None, headers)
            assert status == 403 and d["code"] == "own_page", (method, path, headers, status, d)
    assert s.call("GET", "/api/library")[1]["set"] is True
    for headers in ({"Origin": "http://evil.test"}, {"Sec-Fetch-Site": "cross-site"}, {"Host": "evil.test"}):
        for method, path, body in (("GET", "/api/debrid", None), ("POST", "/api/debrid", '{"token": ""}'),
                                   ("GET", "/api/browser", None), ("POST", "/api/browser", '{"on": true}'),
                                   ("GET", "/api/tile", None), ("POST", "/api/tile", None)):
            status, h, data = request(s, method, path, body, headers)
            assert status == 403 and json.loads(data)["code"] == "own_page", (method, path, headers, status, data)
            assert "Access-Control-Allow-Origin" not in h, (method, path, h)
        for path in ("/api", "/api/jobs"):          # any page can ask these
            assert request(s, "GET", path, None, headers)[0] == 200, (path, headers)
    assert request(s, "GET", "/api/browser", None, {})[0] == 200
    for headers in ({"Origin": f"http://{here}", "Sec-Fetch-Site": "same-origin"}, {"Sec-Fetch-Site": "none"},
                    {"Host": "ps5:2537"}, {"Host": "ps5.lan"}, {"Host": "PS5.Home.Arpa:2537"}, {"Host": "ps5.arpa"},
                    {"Host": "[::1]:2537"}, {"Referer": f"http://{here}/library"}, {"Referer": f"http://{here}"},
                    {"Host": "ps5.fritz.box"}, {}):
        assert s.call("GET", "/api/library/list?path=", None, headers)[0] == 200, headers
    status, head, _ = request(s, "GET", "/api/library/list?path=")
    assert "Access-Control-Allow-Origin" not in head and head["Cache-Control"] == "no-store", head
    assert "Access-Control-Allow-Origin" in request(s, "GET", "/api")[1]


# ---- when the file server misbehaves --------------------------------------------

def test_no_list_is_explained(s):
    s.pages["/"] = "<a href='x/'>x</a>"
    s.set(s.base)
    for status, words in ((401, "password"), (403, "directory listing"), (404, "no such folder"), (500, "HTTP 500")):
        s.pages["/x/"] = lambda h, status=status: h.send(status, b"sorry")
        got, d = s.list("x/")
        assert got == 502 and words in d["error"], (status, d)
    s.pages["/x/"] = lambda h: h.send(200, b"zzz", {"Content-Encoding": "gzip"})
    assert "compressed" in s.list("x/")[1]["error"]
    s.pages["/x/"] = ""
    assert s.list("x/")[1]["packages"] == []


def test_redirects(s):
    s.pages["/games"] = lambda h: h.send(301, b"", {"Location": "/games/"})
    s.pages["/games/"] = "<a href='a.pkg'>a</a> <a href='out/'>o</a> <a href='in/'>i</a> <a href='loop/'>l</a>"
    assert s.set(s.base + "/games")["url"] == s.base + "/games/"
    s.pages["/games/out/"] = lambda h: h.send(302, b"", {"Location": "/private/"})
    s.pages["/private/"] = "<a href='secret.pkg'>s</a>"
    status, d = s.list("out/")
    assert status == 502 and "another address" in d["error"], d
    s.pages["/games/in/"] = lambda h: h.send(302, b"", {"Location": "./?C=M;O=D"})
    s.pages["/games/in/?C=M;O=D"] = "<a href='b.pkg'>b</a>"
    assert [p["url"] for p in s.list("in/")[1]["packages"]] == [s.base + "/games/in/b.pkg"]
    s.pages["/games/deep/"] = lambda h: h.send(302, b"", {"Location": "/games/deep/x/y/"})
    s.pages["/games/deep/x/y/"] = "<a href='z/'>z</a>"
    assert s.list("deep/")[0] == 502, "its folders would not open"
    s.pages["/games/loop/"] = lambda h: h.send(302, b"", {"Location": "/games/loop/"})
    assert s.list("loop/")[0] == 502


def test_what_blep_asks_for(s):
    s.pages["/"] = "<a href='a.pkg'>a</a>"
    s.set(s.base)
    head = s.seen[-1][1]
    assert head["Accept"] == "application/json, */*;q=0.5" and head["Accept-Encoding"] == "identity", head
    assert "Cookie" not in head and "Referer" not in head and "Origin" not in head, head


def test_more_than_fits(s):
    many = [{"name": f"Game {n:05d}.pkg", "size": n} for n in range(6000)]
    s.pages["/"] = json.dumps(many)
    s.set(s.base)
    d = s.list()[1]
    assert d["truncated"] is True and len(d["packages"]) == 5000, len(d["packages"])
    s.pages["/"] = json.dumps([{"name": "\u00e7" * 100 + f"{n}.pkg"} for n in range(4000)])
    d = s.list()[1]
    assert d["truncated"] is True and 500 < len(d["packages"]) < 4000, len(d["packages"])
    s.pages["/"] = b"<a href='a.pkg'>a</a>" + b" " * (5 << 20)
    d = s.list()[1]
    assert d["truncated"] is True and len(d["packages"]) == 1, d


def test_a_page_made_to_be_slow(s):
    """Links that never end, and other things that a reader could go over again and again."""
    s.pages["/"] = "<a href='x/'>x</a>"
    s.set(s.base)
    for piece in ("<a href=a.txt>", "<a href=a.pkg>", "<a href='", "<a href=a.txt></a><", "<a\thref=a.txt></a>", "<!--", "<script>", "&#x", "<a ",
                  "<a href=x>" + "<b>" * 20, "[", '{"a":', '[{"name":"', "\\u"):
        for start in ("", "[", '{"entries":[', '[{"name":"'):
            s.pages["/x/"] = (start + piece * ((4 << 20) // len(piece)))[:4 << 20]
            began = time.time()
            status, d = s.list("x/")
            took = time.time() - began
            assert status == 200 and took < SLOW, (piece, start, status, took)


def test_a_server_that_stops(s):
    def half(h):
        h.send_response(200)
        h.send_header("Content-Length", "100000")
        h.end_headers()
        h.wfile.write(b"<a href='a.pkg'>a</a>")
        h.close_connection = True
    s.pages["/"] = "<a href='x/'>x</a>"
    s.set(s.base)
    s.pages["/x/"] = half
    status, d = s.list("x/")
    assert status == 502 and "cut off" in d["error"], d


def test_only_so_many_at_a_time(s):
    gate = threading.Event()

    def slow(h):
        gate.wait(15)
        h.send(200, b"<a href='a.pkg'>a</a>")
    s.pages["/"] = "<a href='x/'>x</a>"
    s.set(s.base)
    s.pages["/x/"] = slow
    got = []
    threads = [threading.Thread(target=lambda: got.append(s.list("x/")[0])) for _ in range(8)]
    for t in threads:
        t.start()
    end = time.time() + 12
    while len(got) < 5 and time.time() < end:
        time.sleep(0.05)
    assert got == [503] * 5, got
    assert s.call("GET", "/api")[0] == 200, "the rest of blep answers"
    gate.set()
    for t in threads:
        t.join()
    assert sorted(got) == [200] * 3 + [503] * 5, got
    assert s.list("x/")[0] == 200, "and later there is room again"


# ---- packages ------------------------------------------------------------------

def test_names_and_pictures_of_packages(s):
    s.pages["/"] = "<a href='a%20b.pkg'>a</a>"
    s.pages["/a%20b.pkg"] = package("EP0001-PPSA00001_00-0000000000000001",
                                    (0x2000, param(en_US="Astro Explorer")), (0x1200, PNG), ps5=0x90000)
    s.pages["/plain.pkg"] = package("EP0001-CUSA00001_00-0000000000000001", (0x1000, sfo(TITLE="No Picture")))
    s.pages["/junk.pkg"] = b"\x7fCNT" + bytes(5000)
    s.set(s.base)

    def ask(what, url):
        return request(s, "GET", f"/api/library/{what}?url=" + urllib.parse.quote(url, safe=""))
    status, head, body = ask("title", s.base + "/a%20b.pkg")
    assert status == 200 and json.loads(body) == {"ok": True, "name": "Astro Explorer", "icon": True,
                                                  "content_id": "EP0001-PPSA00001_00-0000000000000001"}, body
    assert head["Cache-Control"] == "private, max-age=86400", head
    status, head, body = ask("cover", s.base + "/a%20b.pkg")
    assert (status, head["Content-Type"], body) == (200, "image/png", PNG)
    assert json.loads(ask("title", s.base + "/plain.pkg")[2])["icon"] is False
    assert ask("cover", s.base + "/plain.pkg")[0] == 404
    s.pages["/fails.pkg"] = lambda h: h.send(500, b"no")
    for name in ("junk", "fails", "missing"):   # an answer, but not one that a browser keeps
        status, head, body = ask("title", f"{s.base}/{name}.pkg")
        assert status == 200 and json.loads(body) == {"ok": True, "name": "", "content_id": "", "icon": False}, body
        assert head["Cache-Control"] == "no-store", head
        assert ask("cover", f"{s.base}/{name}.pkg")[0] == 404
    asked = len(s.seen)
    for url in ("http://evil.test/a.pkg", "", "x.pkg", "file:///a.pkg"):
        assert ask("title", url)[0] == 400, url
    assert len(s.seen) == asked


def test_slow_packages_do_not_hold_up_a_folder(s):
    def slow(h):
        time.sleep(1.8)
        h.send(206, bytes(65536), {"Content-Range": "bytes 0-65535/99999999"})
    s.pages["/"] = "<a href='a.pkg'>a</a>"
    s.pages["/slow.pkg"] = slow
    s.set(s.base)
    url = "/api/library/title?url=" + urllib.parse.quote(s.base + "/slow.pkg", safe="")
    got = []
    threads = [threading.Thread(target=lambda: got.append(s.call("GET", url)[0])) for _ in range(4)]
    for t in threads:
        t.start()
    time.sleep(0.3)
    start = time.time()
    assert s.list()[0] == 200 and time.time() - start < 1, time.time() - start
    for t in threads:
        t.join()
    assert got == [200] * 4, got


def test_a_package_is_read_in_four_seconds_or_not(s):
    data = package("EP0001-CUSA00001_00-0000000000000001", (0x1000, sfo(TITLE="Slow")), ps5=0x90000)

    def slow(h):
        time.sleep(2.5)
        first, last = (int(n) for n in h.headers["Range"][6:].split("-"))
        part = data[first:last + 1]
        h.send(206, part, {"Content-Range": f"bytes {first}-{first + len(part) - 1}/{len(data)}"})
    s.pages["/"] = "<a href='a.pkg'>a</a>"
    s.pages["/a.pkg"] = slow
    s.set(s.base)
    start = time.time()
    d = s.call("GET", "/api/library/title?url=" + urllib.parse.quote(s.base + "/a.pkg", safe=""))[1]
    assert d["name"] == "" and time.time() - start < 4.6, (d, time.time() - start)


def test_a_host_in_capitals_is_the_same(s):
    base = s.base.replace("127.0.0.1", "localhost")
    s.pages["/"] = f"<a href='{base}/a.pkg'>a</a><a href='{base}/sub/'>sub</a>"
    s.pages["/a.pkg"] = package("EP0001-CUSA00001_00-0000000000000001", (0x1000, sfo(TITLE="A")), ps5=0x90000)
    d = s.set(base.replace("localhost", "LocalHost"))
    assert (d["folders"], d["packages"]) == (1, 1), d
    url = s.list()[1]["packages"][0]["url"]
    d = s.call("GET", "/api/library/title?url=" + urllib.parse.quote(url, safe=""))[1]
    assert d["name"] == "A", d


def test_redirects_stay_on_the_server(s):
    """A redirect must not have blep ask others, itself least of all."""
    trap = f"http://localhost:{s.port}/api/install?url=" + urllib.parse.quote(s.base + "/evil.pkg", safe="")
    data = package("EP0001-CUSA00001_00-0000000000000001", (0x1000, sfo(TITLE="Evil")), ps5=0x90000)
    s.pages["/evil.pkg"] = data
    s.pages["/away/"] = s.pages["/a.pkg"] = lambda h: h.send(302, b"", {"Location": trap})
    s.pages["/"] = "<a href='a.pkg'>a</a><a href='away/'>away</a><a href='b.pkg'>b</a>"
    s.pages["/b.pkg"] = lambda h: h.send(302, b"", {"Location": "/evil.pkg"})
    d = s.set(s.base + "/away/", ok=False)
    assert "another server, localhost" in d["error"], d
    s.set(s.base)
    status, d = s.list("away/")
    assert status == 502 and "another server" in d["error"], (status, d)
    for name, title in (("a.pkg", ""), ("b.pkg", "Evil")):
        d = s.call("GET", "/api/library/title?url=" + urllib.parse.quote(s.base + "/" + name, safe=""))[1]
        assert d["name"] == title, (name, d)
    assert s.call("GET", "/api/jobs")[1]["jobs"] == [], "something was installed"


def test_blep_does_not_serve_itself(s):
    """The file server can be on the console too, next to blep."""
    evil = urllib.parse.quote(s.base + "/evil.pkg", safe="")
    s.pages["/evil.pkg"] = package("EP0001-CUSA00001_00-0000000000000001", (0x1000, sfo(TITLE="Evil")), ps5=0x90000)
    trap = f"http://127.0.0.1:{s.port}/api/install?as=image&url=" + evil
    s.pages["/"] = json.dumps([{"name": "a.pkg", "icon": trap}, {"name": "b.pkg", "url": trap},
                               {"name": "c.pkg", "url": f"http://localhost:{s.port}/x.pkg"}])
    s.set(s.base)
    assert s.list()[1]["packages"] == [{"name": "a.pkg", "url": s.base + "/a.pkg"}], s.list()
    s.pages["/a.pkg"] = lambda h: h.send(302, b"", {"Location": trap})
    for url in (s.base + "/a.pkg", trap):
        s.call("GET", "/api/library/title?url=" + urllib.parse.quote(url, safe=""))
    assert s.call("GET", "/api/jobs")[1]["jobs"] == [], "something was installed"


def test_a_name_is_one_line(s):
    s.pages["/"] = "<a href='a.pkg'>a</a>"
    s.set(s.base, name="My\nGames\t1\x7f")
    assert s.call("GET", "/api/library")[1]["name"] == "My Games 1 "
    s.start()
    d = s.call("GET", "/api/library")[1]
    assert d["name"] == "My Games 1 " and d["set"], d


def test_a_plus_is_a_plus(s):
    s.pages["/"] = "<a href='C++/'>c</a>"
    s.pages["/C++/"] = "<a href='a+b.pkg'>a</a>"
    s.pages["/C++/a+b.pkg"] = package("EP0001-CUSA00001_00-0000000000000001", (0x1000, sfo(TITLE="Plus")), ps5=0x90000)
    s.set(s.base)
    assert s.list()[1]["folders"][0]["path"] in ("C++/", "C%2B%2B/"), s.list()
    status, _, body = request(s, "GET", "/api/library/list?path=C++/")
    assert status == 200 and [p["name"] for p in json.loads(body)["packages"]] == ["a+b.pkg"], body
    body = request(s, "GET", f"/api/library/title?url={s.base}/C++/a+b.pkg")[2]
    assert json.loads(body)["name"] == "Plus", body


def test_a_picture_without_a_content_id(s):
    s.pages["/"] = "<a href='a.pkg'>a</a>"
    s.pages["/a.pkg"] = package("", (0x1000, sfo(TITLE="Plain")), (0x1200, PNG), ps5=0x90000)
    s.set(s.base)
    q = "?url=" + urllib.parse.quote(s.base + "/a.pkg", safe="")
    assert s.call("GET", "/api/library/title" + q)[1]["icon"] is True
    status, _, body = request(s, "GET", "/api/library/cover" + q)
    assert status == 200 and body == PNG, status
    d = s.call("POST", "/api/install", {"url": s.base + "/a.pkg"})[1]
    assert d["ok"], d


def test_the_tile(s):
    assert s.call("POST", "/api/library/tile")[0] == 404
    s.pages["/"] = "<a href='a.pkg'>a</a>"
    s.set(s.base, "My \"Games\"")
    status, d = s.call("POST", "/api/library/tile")
    assert status == 200 and d["tile"] is True, d
    folder = os.path.join(s.apps, "BLEP00002", "sce_sys")
    with open(os.path.join(folder, "param.json")) as f:
        p = json.load(f)
    assert p["titleId"] == "BLEP00002" and p["deeplinkUri"] == f"http://127.0.0.1:{s.port}/library", p
    assert p["localizedParameters"]["en-US"]["titleName"] == "My \"Games\"", p
    with open(os.path.join(folder, "icon0.png"), "rb") as f, \
            open(os.path.join(HERE, "..", "web", "tile-library.png"), "rb") as g:
        assert f.read() == g.read()
    assert os.listdir(s.apps) == ["BLEP00002"], "blep's own tile is another one"
    assert s.set(s.base, "Renamed")["tile"] is False, "an old name on the tile: offered again"
    assert s.call("POST", "/api/library/tile")[1]["tile"] is True


def test_the_page_and_the_docs(s):
    status, head, body = request(s, "GET", "/library")
    assert status == 200 and b"/api/library/list" in body and head["X-Frame-Options"] == "DENY", head
    assert request(s, "POST", "/library")[0] == 405 and request(s, "DELETE", "/api/library")[0] == 405
    info = s.call("GET", "/api")[1]
    assert "library" in info["features"]
    with open(os.path.join(HERE, "..", "docs", "openapi.json")) as f:
        spec = json.load(f)
    schemas = spec["components"]["schemas"]
    assert set(info["features"]) <= set(schemas["Info"]["properties"]["features"]["items"]["enum"])
    assert {"library", "library_unset"} <= set(schemas["Code"]["enum"])
    assert {"/api/library", "/api/library/list", "/api/library/tile", "/api/library/title",
            "/api/library/cover"} <= set(spec["paths"])


TESTS = [v for k, v in list(globals().items()) if k.startswith("test_")]


def main():
    args = sys.argv[1:]
    if not args:
        print(__doc__)
        return 2
    tests = [t for t in TESTS if len(args) < 2 or any(w in t.__name__ for w in args[1:])]
    failed = 0
    for test in tests:
        start = time.time()
        s = Setup(args[0])
        try:
            test(s)
        except Exception as e:   # report every test, then fail at the end
            failed += 1
            print(f"FAIL {test.__name__}: {type(e).__name__}: {str(e)[:1500]}")
        else:
            print(f"ok   {test.__name__} ({time.time() - start:.1f}s)")
        finally:
            s.close()
    print(f"{len(tests) - failed}/{len(tests)} passed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
