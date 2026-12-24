#!/usr/bin/env python3
"""Tests of tools/check_standard.py: blep and examples/installer.py follow the
standard; an installer, a list or a page that breaks one rule is told which;
and the check reads the lists of real servers (tests/listings) as blep does.

    python3 tests/test_standard.py ./blep-host
"""

import contextlib
import http.server
import importlib.util
import json
import os
import re
import subprocess
import sys
import threading
import time
import urllib.parse

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path[:0] = [HERE, os.path.join(HERE, "..", "tools")]
import check_standard as check  # noqa: E402
from test_library import Setup  # noqa: E402

PKG = b"\x7fCNT" + bytes(range(256)) * 4096


def blep(s):
    return f"http://127.0.0.1:{s.port}"


def example():
    """A fresh copy of examples/installer.py."""
    spec = importlib.util.spec_from_file_location("installer", os.path.join(HERE, "..", "examples", "installer.py"))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


@contextlib.contextmanager
def serving(handler, **more):
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), handler)
    server.__dict__.update(more, handle_error=lambda *a: None)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    try:
        yield f"http://127.0.0.1:{server.server_address[1]}"
    finally:
        server.shutdown()
        server.server_close()


class Files(http.server.BaseHTTPRequestHandler):
    """server.pages: path -> (status, type, body). Every other .pkg is a package."""
    protocol_version = "HTTP/1.1"

    def do_GET(self):
        status, kind, body = self.server.pages.get(self.path, (404, "text/plain", b"no"))
        if self.path not in self.server.pages and urllib.parse.urlsplit(self.path).path.lower().endswith(".pkg"):
            status, kind, body = 200, "application/octet-stream", PKG
        headers = {"Content-Type": kind}
        m = re.fullmatch(r"bytes=(\d+)-(\d*)", self.headers.get("Range", ""))
        if m and status == 200 and not getattr(self.server, "whole", False):
            first, last = int(m.group(1)), min(int(m.group(2) or len(body)), len(body) - 1)
            headers["Content-Range"] = f"bytes {first}-{last}/{len(body)}"
            status, body = 206, body[first:last + 1]
        self.send_response(status)
        for name, value in {**headers, "Content-Length": str(len(body))}.items():
            self.send_header(name, value)
        self.end_headers()
        with contextlib.suppress(OSError):
            self.wfile.write(body)

    def log_message(self, *args):
        pass


def run(what, address, *more):
    """The broken rules as {rule: level}, and all lines."""
    report = check.Report(True)
    {"installer": check.check_installer, "list": check.check_list, "page": check.check_page}[what](
        report, address, *more)
    return {n["rule"]: n["level"] for n in report.lines if n["result"] == "broken"}, report.lines


def expect(got, rules, lines, what=""):
    assert got == rules, (what, got, rules, [n for n in lines if n["result"] == "broken"])


def test_blep_follows(s):
    with serving(Files, pages={}) as files:
        broken, lines = run("installer", blep(s), files + "/game.pkg")
        expect(broken, {}, lines)
        assert {n["rule"] for n in lines if n["result"] == "ok"} >= {f"I-{n}" for n in range(2, 11)}, lines


def test_the_example_follows(s):
    module = example()
    module.install.__globals__["install"] = slowly(module.install)
    with serving(module.Handler) as base, serving(Files, pages={}) as files:
        broken, lines = run("installer", base, files + "/game.pkg")
        expect(broken, {"I-11": "should"}, lines)
        assert any(n["rule"] == "I-10" and n["result"] == "ok" for n in lines), lines


def slowly(install):
    def slow(job):
        time.sleep(0.5)
        install(job)
    return slow


def broken_installer(change=None, take=None, headers=None, hide=None):
    """The example with one thing wrong. change(path, status, value) gives
    another answer; headers takes these headers away."""
    module = example()
    if take:
        module.take = take(module)
    module.install = slowly(module.install)

    class Broken(module.Handler):
        def answer(self, status, value=None):
            if change:
                status, value = change(self.path, status, value)
            super().answer(status, value)

        def send_header(self, name, value):
            if name not in (headers or ()) and not (hide == self.path and name == "Access-Control-Allow-Origin"):
                super().send_header(name, value)
    return Broken


def without(value, name):
    return {k: v for k, v in value.items() if k != name}


def on(path, edit):
    """Edits the good JSON answers of one path."""
    return lambda p, status, value: (status, edit(value)) if p == path and value else (status, value)


def refusals(edit):
    return lambda p, status, value: edit(status, value) if value and value.get("ok") is False and \
        p == "/api/install" else (status, value)


def takes_all(module):
    def take(request):
        if not request.get("url"):
            raise module.Refused("bad_request", "no link")
        if not str(request["url"]).startswith("http"):
            raise module.Refused("bad_url", "no")
        return {"ok": True, "ids": [1]}
    return take


def is_strict(module):
    good = module.take

    def take(request):
        if set(request) - {"url", "name", "icon"}:
            raise module.Refused("bad_request", "an unknown field")
        return good(request)
    return take


def never_full(module):
    module.shutil = type("shutil", (), {"disk_usage": staticmethod(lambda _: type("usage", (), {"free": 1 << 60})())})
    return module.take


def forgets(module):
    """The same link twice makes two jobs."""
    good = module.take

    def take(request):
        answer = good(request)
        for job in module.jobs.values():
            job["url"] += "#"
        return answer
    return take


def gone_after_its_end():
    ended = []

    def change(path, status, value):
        if path.startswith(JOBS + "/") and status == 200:
            if ended:
                return 404, {"ok": False, "error": "no", "code": "not_found"}
            if value["state"] in ("done", "handed", "failed"):
                ended.append(value)
        return status, value
    return change


JOBS = "/api/jobs"
WRONG_INSTALLERS = [
    ("another api", {"I-2"}, dict(change=on("/api", lambda v: {**v, "api": 2}))),
    ("api is a text", {"I-2"}, dict(change=on("/api", lambda v: {**v, "api": "1"}))),
    ("no version", {"I-2"}, dict(change=on("/api", lambda v: without(v, "version")))),
    ("features is a text", {"I-2"}, dict(change=on("/api", lambda v: {**v, "features": "job"}))),
    ("says it has blep.js", {"I-2"}, dict(change=on("/api", lambda v: {**v, "features": ["job", "error-codes", "blep-js"]}))),
    ("GET /api fails", {"I-2"}, dict(change=lambda p, s, v: (500, None) if p == "/api" else (s, v))),
    ("no CORS", {"I-3"}, dict(headers=["Access-Control-Allow-Origin"])),
    ("no CORS on what it does not know", {"I-3"}, dict(hide=JOBS + "/987654321")),
    ("does not look at the space", {"I-6"}, dict(take=never_full)),
    ("no JSON from other pages", {"I-3"}, dict(headers=["Access-Control-Allow-Headers"])),
    ("refuses with 200", {"I-5", "I-6", "I-9"}, dict(change=refusals(lambda s, v: (200, v)))),
    ("refuses without a code", {"I-5", "I-6", "I-9"}, dict(change=refusals(lambda s, v: (s, without(v, "code"))))),
    ("refuses without a reason", {"I-5", "I-6", "I-9"}, dict(change=refusals(lambda s, v: (s, without(v, "error"))))),
    ("hides the status", {"I-6"}, dict(change=refusals(lambda s, v: (s, without(v, "status"))))),
    ("takes every link", {"I-6"}, dict(take=takes_all)),
    ("refuses unknown fields", {"I-9"}, dict(take=is_strict)),
    ("jobs without a name around them", {"I-8"}, dict(change=lambda p, s, v: (s, v["jobs"]) if p == JOBS else (s, v))),
    ("knows every job", {"I-7"}, dict(change=lambda p, s, v: (200, v) if p.startswith(JOBS + "/") else (s, v))),
]


def test_a_broken_installer_is_told(s):
    for what, rules, wrong in WRONG_INSTALLERS:
        with serving(broken_installer(**wrong)) as base:
            broken, lines = run("installer", base)
            broken.pop("I-11")          # the example has no pages
            assert set(broken) == rules and set(broken.values()) == {"must"}, (what, broken, lines)
            assert all(n["why"] for n in lines if n["result"] == "broken"), (what, lines)


def test_a_broken_job_is_told(s):
    def job(edit):
        return lambda p, st, v: (st, edit(v)) if p.startswith(JOBS + "/") and st == 200 else (st, v)
    wrong = [
        ("a state of its own", {"I-7": "must"}, dict(change=job(lambda v: {**v, "state": "copying"}))),
        ("a state with its name", {}, dict(change=job(lambda v: {**v, "state": "example-copying"} if v["state"] ==
                                                      "queued" else v))),
        ("a number that is none", {"I-4": "must"}, dict(change=lambda p, st, v: (st, {**v, "ids": [True]})
                                                          if v and v.get("ids") else (st, v))),
        ("gone at once", {"I-7": "must"}, dict(change=lambda p, st, v: (404, {
            "ok": False, "error": "no", "code": "not_found"}) if p.startswith(JOBS + "/") else (st, v))),
        ("gone after its end", {"I-7": "must"}, dict(change=gone_after_its_end())),
        ("not in the list", {"I-8": "must"}, dict(change=lambda p, st, v: (st, {"jobs": []}) if p == JOBS else (st, v))),
        ("bytes as a text", {"I-7": "must"}, dict(change=job(lambda v: {**v, "done": "12"}))),
        ("no reason", {"I-7": "must"}, dict(change=job(lambda v: {**v, "state": "failed", "message": "", "error": None}))),
        ("twice", {"I-10": "must"}, dict(take=forgets)),
        ("says no", {"I-4": "must"}, dict(change=lambda p, st, v: (400, {"ok": False, "error": "no", "code": "no_space"})
                                          if v and v.get("ids") else (st, v))),
    ]
    with serving(Files, pages={}) as files:
        for what, rules, how in wrong:
            with serving(broken_installer(**how)) as base:
                broken, lines = run("installer", base, files + "/game.pkg")
                broken.pop("I-11")
                expect(broken, rules, lines, what)


def test_nobody_answers(s):
    broken, lines = run("installer", "http://127.0.0.1:1")
    expect(broken, {"I-1": "must"}, lines)
    broken, lines = run("list", "http://127.0.0.1:1/")
    expect(broken, {"L-1": "must"}, lines)


def recorded():
    folder = os.path.join(HERE, "listings")
    for name in sorted(os.listdir(folder)):
        with open(os.path.join(folder, name), "rb") as f:
            body = f.read()
        yield name, "application/json" if body[:1] in b"[{" else "text/html; charset=utf-8", body


def shown(lines):
    """How many packages and folders the check found."""
    text = next(n["text"] for n in lines if n["text"].startswith("has something to show"))
    return tuple(int(n) for n in re.findall(r"\d+", text))


def test_reads_lists_as_blep_does(s):
    for name, kind, body in recorded():
        for path in ("/", "/games/"):
            with serving(Files, pages={path: (200, kind, body)}) as files:
                broken, lines = run("list", files + path)
                if broken.get("L-2") == "should":
                    del broken["L-2"]              # the recorded sizes are not those of PKG
                answer = s.set(files + path)
                assert shown(lines) == (answer["packages"], answer["folders"]), (name, path, shown(lines), answer)
                assert set(broken) <= {"L-4"}, (name, path, lines)


def as_list(value, status=200):
    return {"/l/": (status, "application/json", json.dumps(value).encode())}


def test_a_broken_list_is_told(s):
    size = len(PKG)
    good = [{"name": "a.pkg", "size": size}, {"url": "/files/42/download", "name": "b.pkg"}, {"name": "PS4", "dir": True}]
    cases = [
        ("a good one", {}, as_list({"entries": good, "extra": 1}), {}),
        ("a password", {"L-1": "must"}, as_list(good, 401), {}),
        ("an object of something", {"L-2": "must"}, as_list({"games": 1}), {}),
        ("an entry without a name", {"L-2": "must"}, as_list(good + [{"size": 1}]), {}),
        ("an entry that is a text", {"L-2": "must"}, as_list(good + ["a.pkg"]), {}),
        ("the wrong size", {"L-2": "should"}, as_list([{"name": "a.pkg", "size": size + 1}]), {}),
        ("other names", {"L-2": "should"}, as_list([{"name": "a.pkg", "href": "a.pkg"}, {"name": "x", "is_dir": True}]), {}),
        ("a size as a text", {"L-2": "should"}, as_list([{"name": "a.pkg", "size": "1 MB"}]), {}),
        ("the fourth has a password", {"L-1": "must"},
         {**as_list([{"name": f"{n}.pkg"} for n in range(5)]), "/l/3.pkg": (401, "text/html", b"no")}, {}),
        ("a folder with a ?", {"L-3": "must"},
         as_list([{"name": "a.pkg"}, {"name": "PS4", "url": "/l/?dir=PS4", "dir": True}]), {}),
        ("a folder without its /", {"L-3": "must"},
         as_list([{"name": "a.pkg"}, {"name": "PS4", "url": "PS4", "dir": True}]), {}),
        ("a list in a folder", {"L-4": "should"},
         as_list([{"name": "a.pkg"}, {"name": "PS4", "url": "ps4/index.json", "dir": True}]), {}),
        ("a page for everything", {"L-11": "should"},
         {**as_list([{"name": "a.pkg"}]), "/l/none-7f3a9c.crc": (200, "text/html", b"<html>")}, {}),
        ("nothing in it", {"L-4": "should"}, as_list([{"name": "a.txt"}]), {}),
        ("another host", {"L-4": "should"}, as_list(good + [{"url": "http://other.test/c.pkg"}]), {}),
        ("no Range", {"L-5": "must"}, as_list(good), {"whole": True}),
        ("an address that is none", {"L-2": "must"}, as_list(good + [{"url": "http://[bad]/c.pkg"}]), {}),
        ("no end of brackets", {"L-2": "must", "L-4": "should"},
         {"/l/": (200, "application/json", b"[" * 200000)}, {}),
        ("a page instead of a package", {"L-2": "must"},
         {**as_list([{"name": "a.pkg"}]), "/l/a.pkg": (200, "text/html", b"<html>")}, {}),
        ("a script's page", {"L-2": "must", "L-4": "should"}, {"/l/": (200, "text/html", b"<div id=app></div>")}, {}),
    ]
    for what, rules, pages, more in cases:
        if "/files/42/download" not in pages:
            pages["/files/42/download"] = (200, "application/octet-stream", PKG)
        with serving(Files, pages=pages, **more) as files:
            broken, lines = run("list", files + "/l/")
            expect(broken, rules, lines, what)
    with serving(Files, pages={"/api/list/": as_list(good)["/l/"], "/l.json": as_list(good)["/l/"],
                               "/files/42/download": (200, "application/octet-stream", PKG)}) as files:
        for address, rules in (("/l.json", {}), ("/api/list", {"L-3": "must"}), ("/l.json?a=1", {"L-3": "must"})):
            broken, lines = run("list", files + address)
            expect(broken, rules, lines, address)


def test_pages(s):
    js = '<script src="http://192.0.2.1:2537/blep.js"></script>'
    cases = [
        ("a link", {}, js + '<a href="/g/a.pkg">A</a>'),
        ("a mark with a broken address", {"P-2": "must"}, js + '<button data-blep-url="http://[::1">Install</button>'),
        ("a mark", {}, js + '<button data-blep-url="/files/42/download">Install</button>'),
        ("no script", {"P-4": "should"}, '<a href="/g/a.pkg">A</a>'),
        ("nothing", {"P-1": "should"}, js + '<a href="a.txt">A</a><a data-blep="off" href="a.pkg">A</a>'),
        ("a login", {"P-3": "must"}, js + '<a href="/closed/a.pkg">A</a>'),
        ("a page behind a link", {"P-1": "must"}, js + '<a href="/page/a.pkg">A</a>'),
        ("an empty mark", {"P-2": "must"}, js + '<button data-blep-url="">Install</button>'),
        ("a mark that is no address", {"P-2": "must"}, js + '<button data-blep-url="smb://nas/a.pkg">Install</button>'),
    ]
    for what, rules, html in cases:
        with serving(Files, pages={"/": (200, "text/html", html.encode()), "/closed/a.pkg": (401, "text/html", b"no"),
                                   "/files/42/download": (200, "application/octet-stream", PKG),
                                   "/page/a.pkg": (200, "text/html", b"<html>")}) as site:
            broken, lines = run("page", site + "/")
            expect(broken, rules, lines, what)


def test_the_command(s):
    tool = [sys.executable, os.path.join(HERE, "..", "tools", "check_standard.py")]
    p = subprocess.run(tool + ["installer", blep(s)], capture_output=True, text=True, timeout=120)
    assert p.returncode == 0 and "Follows the standard as far as it was checked, version 1" in p.stdout, (
        p.returncode, p.stdout, p.stderr)
    p = subprocess.run(tool + ["list", blep(s) + "/api", "--json"], capture_output=True, text=True, timeout=120)
    j = json.loads(p.stdout)
    assert p.returncode == 1 and j["ok"] is False and j["standard"] == 1, (p.returncode, j)
    with serving(Files, pages={"/l/": (200, "application/json", b'[{"name": "a.pkg"}]')}) as files:
        p = subprocess.run(tool + ["list", files + "/l/", "--json"], capture_output=True, text=True, timeout=120)
        j = json.loads(p.stdout)
        assert p.returncode == 0 and j["ok"] is True and j["complete"] is True, (p.returncode, j)
    for what in ("installer", "list", "page"):      # an address that is none: a report, no traceback
        p = subprocess.run(tool + [what, "http://[::1", "--json"], capture_output=True, text=True, timeout=120)
        assert p.returncode == 1 and json.loads(p.stdout)["ok"] is False, (what, p.stdout, p.stderr)


def test_a_slow_answer_ends(s):
    class Drip(Files):
        def do_GET(self):
            self.send_response(200)
            self.send_header("Content-Length", "1000")
            self.end_headers()
            with contextlib.suppress(OSError):
                for _ in range(1000):
                    self.wfile.write(b" ")
                    time.sleep(0.1)
    longest, check.LONGEST = check.LONGEST, 1
    try:
        with serving(Drip) as base:
            since = time.time()
            broken, lines = run("list", base + "/")
            assert "L-1" in broken and time.time() - since < 10, lines
    finally:
        check.LONGEST = longest


def fits(schema, value, root):
    """Whether a value fits a JSON schema, for the words that list.schema.json uses."""
    if "$ref" in schema:
        return fits(root["$defs"][schema["$ref"].rsplit("/", 1)[1]], value, root)
    kinds = {"object": dict, "array": list, "string": str, "boolean": bool, "integer": int}
    wanted = schema.get("type", [])
    wanted = [wanted] if isinstance(wanted, str) else wanted
    if wanted and not any(isinstance(value, kinds[k]) and (k == "boolean" or not isinstance(value, bool)) for k in wanted):
        return False
    known = {"$schema", "$id", "$comment", "$defs", "title", "description", "type", "oneOf", "anyOf", "required", "properties",
             "items", "minLength", "minimum"}
    assert set(schema) <= known, set(schema) - known
    return all((
        "oneOf" not in schema or sum(fits(n, value, root) for n in schema["oneOf"]) == 1,
        "anyOf" not in schema or any(fits(n, value, root) for n in schema["anyOf"]),
        not isinstance(value, dict) or all(n in value for n in schema.get("required", [])),
        not isinstance(value, dict) or all(fits(n, value[k], root) for k, n in schema.get("properties", {}).items()
                                           if k in value),
        not isinstance(value, list) or all(fits(schema.get("items", {}), n, root) for n in value),
        not isinstance(value, str) or len(value) >= schema.get("minLength", 0),
        not isinstance(value, int) or value >= schema.get("minimum", value)))


def test_the_schema_and_the_examples(s):
    docs = os.path.join(HERE, "..", "docs")
    with open(os.path.join(docs, "list.schema.json"), encoding="utf-8") as f:
        schema = json.load(f)
    lists = 0
    for name in ("STANDARD.md", "LIBRARY.md"):
        with open(os.path.join(docs, name), encoding="utf-8") as f:
            for text in re.findall(r"^ *```json\n(.*?)^ *```", f.read(), re.M | re.S):
                example = json.loads(text)
                if "entries" in example:
                    lists += 1
                    assert fits(schema, example, schema), (name, example)
    assert lists >= 2, lists
    for good in ([], [{"name": "a.pkg"}], {"entries": [{"url": "/1", "size": 1, "mine": 1}], "more": 2}):
        assert fits(schema, good, schema), good
    for wrong in ({}, 1, {"entries": {}}, [{"size": 1}], [{"name": ""}], [{"name": 1}], [{"name": "a", "size": -1}], [{"name": "a", "size": "1 GB"}],
                  [{"name": "a", "dir": "yes"}], ["a.pkg"]):
        assert not fits(schema, wrong, schema), wrong


def test_the_rules_are_in_the_document(s):
    """Every rule that the check names is in docs/STANDARD.md, with its level."""
    with open(os.path.join(HERE, "..", "docs", "STANDARD.md"), encoding="utf-8") as f:
        text = f.read()
    with open(check.__file__, encoding="utf-8") as f:
        used = set(re.findall(r'"([ISLP]-\d+)"', f.read()))
    known = dict(re.findall(r"^\| \*\*([ISLP]-\d+)\*\* \| (must|should|may)", text, re.M))
    assert used and used <= set(known), (used - set(known), known)


def main():
    failed = ran = 0
    for name, fn in list(globals().items()):
        if not name.startswith("test_") or (len(sys.argv) > 2 and sys.argv[2] not in name):
            continue
        ran += 1
        s = Setup(os.path.abspath(sys.argv[1]))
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
