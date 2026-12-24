#!/usr/bin/env python3
"""Checks a program, a file server or a page against docs/STANDARD.md.

    python3 check_standard.py installer http://192.168.1.50:2537
    python3 check_standard.py list http://nas.local/games/
    python3 check_standard.py page http://nas.local/index.html

One file, Python 3.8 or newer, nothing to install. Each line names the rule of
the standard. A broken "must" makes the exit code 1; a broken "should" is only
said. --json prints the same for programs.

It is harmless. "installer" sends only links that have to be refused: this
computer serves a few small files that are no packages for that, on a port of
its own, for as long as it runs. With --install <link> it also installs that
package and follows it to the end. "list" and "page" read what they are given
and the first bytes of its packages, of 100 at most.
"""

import argparse
import html.parser
import http.client
import http.server
import json
import re
import socket
import sys
import threading
import time
import urllib.parse

VERSION = 1                      # of the standard
STATES = ("captcha", "waiting", "queued", "starting", "downloading", "installing",
          "done", "handed", "failed")
FINAL = ("done", "handed", "failed")
MAGIC = (b"\x7fCNT", b"\x7fFIH", b"\x7fLIH")   # PS4 and PS5 packages
OWN_STATE = re.compile(r"[a-z0-9]+-[a-z0-9-]+")
MOST = 100                       # packages of a list or a page that are looked at
LONGEST = 90                     # seconds for one answer, however slowly it comes
STALLED = 600                    # seconds in which nothing changes in a job
PICTURES = (".png", ".jpg", ".jpeg", ".webp")
LIST_MAX = 4 << 20
PAGE_MAX = 4 << 20


class Report:
    def __init__(self, as_json):
        self.as_json = as_json
        self.lines = []

    def add(self, result, rule, level, text, why=""):
        """result: ok, broken or skipped."""
        self.lines.append({"result": result, "rule": rule, "level": level, "text": text, "why": why})
        if not self.as_json:
            word = {"ok": "ok     ", "skipped": "skipped"}.get(result) or \
                   ("BROKEN " if level == "must" else "better ")
            print(f"{word} {rule:<5}{level:<7}{text}" + (f"\n             {why}" if why else ""), flush=True)

    def test(self, rule, level, text, good, why=""):
        self.add("ok" if good else "broken", rule, level, text, "" if good else why)
        return bool(good)

    def skip(self, rule, level, text, why):
        self.add("skipped", rule, level, text, why)

    def end(self):
        broken = [n for n in self.lines if n["result"] == "broken" and n["level"] == "must"]
        better = [n for n in self.lines if n["result"] == "broken" and n["level"] != "must"]
        left = [n for n in self.lines if n["result"] == "skipped" and n["level"] == "must"]
        good = not broken and any(n["result"] == "ok" for n in self.lines)
        if self.as_json:
            print(json.dumps({"standard": VERSION, "ok": good, "complete": not left, "checks": self.lines}, indent=2))
        else:
            verdict = "Does not follow the standard" if not good else "Follows the standard" if not left else \
                      "Follows the standard as far as it was checked"
            print(f"\n{verdict}, version {VERSION}: "
                  f"{sum(n['result'] == 'ok' for n in self.lines)} fine, {len(broken)} broken, "
                  f"{len(better)} could be better, {sum(n['result'] == 'skipped' for n in self.lines)} skipped.")
        return 0 if good else 1


class Answer:
    def __init__(self, status, headers, body, url):
        self.status, self.headers, self.body, self.url = status, headers, body, url

    def header(self, name):
        return self.headers.get(name) or ""

    def json(self):
        """The body as JSON, or None."""
        try:
            return json.loads(self.body.decode("utf-8"))
        except (ValueError, RecursionError):
            return None


class Unreachable(Exception):
    pass


NOWHERE = urllib.parse.urlsplit("")


def split(url):
    """The parts of an address; empty ones when it is none."""
    try:
        parts = urllib.parse.urlsplit(url)
        return parts if parts.port is None or parts.port else NOWHERE
    except ValueError:
        return NOWHERE


def join(base, where):
    """An address in a page or a list, as a whole one; "" when it is none."""
    try:
        return urllib.parse.urljoin(base, where)
    except ValueError:
        return ""


def hang_up(conn, late):
    late.append(True)
    try:
        conn.sock.shutdown(socket.SHUT_RDWR)
    except (OSError, AttributeError):
        pass


def ask(method, url, body=None, headers=None, timeout=20, most=LIST_MAX, hops=0):
    """One request; follows up to hops redirects. Reads at most `most` bytes."""
    for _ in range(hops + 1):
        parts = split(url)
        kind = http.client.HTTPSConnection if parts.scheme == "https" else http.client.HTTPConnection
        if parts.scheme not in ("http", "https") or not parts.hostname:
            raise Unreachable(f"not an http:// or https:// address: {url}")
        late = []
        try:
            conn = kind(parts.hostname, parts.port, timeout=timeout)
            clock = threading.Timer(LONGEST, hang_up, (conn, late))
            clock.daemon = True
            clock.start()
            path = urllib.parse.quote(parts.path or "/", safe="/%:@!$&'()*+,;=~-._") + \
                ("?" + parts.query if parts.query else "")
            conn.request(method, path, body=body, headers={"User-Agent": "check-standard/1", **(headers or {})})
            r = conn.getresponse()
            answer = Answer(r.status, r.headers, r.read(most), url)
        except (OSError, http.client.HTTPException, ValueError) as e:
            raise Unreachable(f"{url}: " + (f"no whole answer in {LONGEST} s" if late else str(e) or type(e).__name__)) \
                from None
        finally:
            clock.cancel()
            conn.close()
        if late:
            raise Unreachable(f"{url}: no whole answer in {LONGEST} s")
        if answer.status not in (301, 302, 303, 307, 308) or not answer.header("Location") or not hops:
            return answer
        url = join(url, answer.header("Location"))
    return answer


# ---------------------------------------------------------------- installers

class NoPackages(http.server.BaseHTTPRequestHandler):
    """What the installer is asked to install: a page that calls itself a
    package, and a file that is not there."""
    protocol_version = "HTTP/1.1"

    def do_GET(self):
        self.server.seen.append(self.path)
        if self.path.startswith("/huge.pkg"):           # a package of 2 PB
            self.send_response(206)
            for name, value in {"Content-Type": "application/octet-stream", "Accept-Ranges": "bytes",
                                "Content-Range": f"bytes 0-3/{1 << 51}", "Content-Length": "4"}.items():
                self.send_header(name, value)
            self.end_headers()
            if self.command != "HEAD":
                self.wfile.write(MAGIC[0])
            return
        found = self.path.startswith("/page.pkg")
        body = b"<!DOCTYPE html><title>Not a package</title>" + b" " * 70000 if found else b"no"
        status, extra = (200 if found else 404), {}
        m = re.fullmatch(r"bytes=(\d+)-(\d*)", self.headers.get("Range", ""))
        if found and m and int(m.group(1)) < len(body):
            first, last = int(m.group(1)), min(int(m.group(2) or len(body)), len(body) - 1)
            extra = {"Content-Range": f"bytes {first}-{last}/{len(body)}"}
            status, body = 206, body[first:last + 1]
        self.send_response(status)
        for name, value in {"Content-Type": "text/html", "Accept-Ranges": "bytes",
                            "Content-Length": str(len(body)), **extra}.items():
            self.send_header(name, value)
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(body)

    do_HEAD = do_GET

    def log_message(self, *args):
        pass


def own_address(base):
    """This computer's address as the installer sees it."""
    parts = urllib.parse.urlsplit(base)
    with socket.create_connection((parts.hostname, parts.port or 80), timeout=10) as s:
        return s.getsockname()[0]


def as_host(address):
    return f"[{address}]" if ":" in address else address


def is_number(value):
    return isinstance(value, (int, float)) and not isinstance(value, bool)


def refusal(report, rule, text, answer, codes, extra=None):
    """The answer has to be a refusal with one of these codes."""
    j = answer.json()
    if not isinstance(j, dict):
        return report.test(rule, "must", text, False, f"HTTP {answer.status} without JSON")
    if j.get("ok") is not False:
        return report.test(rule, "must", text, False, f'"ok" is {json.dumps(j.get("ok"))}: the link was not refused')
    wrong = []
    if answer.status != 400:
        wrong.append(f"HTTP {answer.status} instead of 400")
    if not isinstance(j.get("error"), str) or not j["error"]:
        wrong.append('no "error" for people')
    if j.get("code") not in codes:
        wrong.append(f'"code" is {json.dumps(j.get("code"))} instead of {" or ".join(codes)}')
    for name, value in (extra or {}).items():
        if j.get(name) != value:
            wrong.append(f'"{name}" is {json.dumps(j.get(name))} instead of {json.dumps(value)}')
    return report.test(rule, "must", text, not wrong, "; ".join(wrong))


def job_problem(job):
    if not isinstance(job, dict):
        return "a job is not an object"
    if not isinstance(job.get("id"), int) or isinstance(job.get("id"), bool):
        return '"id" is not a whole number'
    for name in ("name", "url", "state"):
        if not isinstance(job.get(name), str):
            return f'"{name}" is not a text'
    if job["state"] not in STATES and not OWN_STATE.fullmatch(job["state"]):
        return f'"state" is {json.dumps(job["state"])}: not one of the standard, nor one of your own ("myapp-...")'
    for name in ("done", "total"):
        if not is_number(job.get(name)) or job[name] < 0:
            return f'"{name}" is not a number of bytes'
    return None


def check_installer(report, base, package=None):
    base = base.rstrip("/")
    if "://" not in base:
        base = "http://" + base

    def call(method, path, body=None, headers=None, timeout=60):
        if body is not None and not isinstance(body, bytes):
            body = json.dumps(body).encode()
            headers = {"Content-Type": "application/json", **(headers or {})}
        answer = ask(method, base + path, body, headers, timeout)
        if re.match(r"/api($|/install$|/jobs($|/))", path) and answer.header("Access-Control-Allow-Origin") != "*":
            closed.setdefault(f"{method} {re.sub(r'[0-9]+', '<id>', path)} (HTTP {answer.status})")
        return answer
    closed = {}                      # what other pages may not read

    try:
        first = call("GET", "/api", timeout=10)
    except Unreachable as e:
        report.test("I-1", "must", "answers HTTP", False, str(e))
        return
    report.test("I-1", "must", "answers HTTP", True)
    parts = urllib.parse.urlsplit(base)
    if (parts.port or 80) != 2537 and parts.hostname in ("127.0.0.1", "localhost", "::1"):
        report.skip("I-1", "must", "listens on port 2537", "tried on a computer, on another port")
    else:
        report.test("I-1", "must", "listens on port 2537", (parts.port or 80) == 2537, f"this one is on {base}")

    info = first.json()
    wrong = []
    if first.status != 200 or not isinstance(info, dict):
        wrong.append(f"HTTP {first.status}" + ("" if isinstance(info, dict) else ", not a JSON object"))
        info = {}
    else:
        wrong += [f'no "{n}"' for n in ("name", "version") if not isinstance(info.get(n), str) or not info[n]]
        if info.get("api") != 1 or isinstance(info.get("api"), bool):
            wrong.append(f'"api" is {json.dumps(info.get("api"))} instead of 1')
        if not isinstance(info.get("features"), list) or not all(isinstance(f, str) for f in info["features"]):
            wrong.append('"features" is not a list of names')
    report.test("I-2", "must", "GET /api says who it is", not wrong, "; ".join(wrong))
    features = info.get("features") if isinstance(info.get("features"), list) else []
    if not wrong:
        report.test("I-2", "should", 'features has "job" and "error-codes"', {"job", "error-codes"} <= set(features),
                    "a sender may look for them before it follows a job or reads a code")

    jobs = call("GET", "/api/jobs")
    nothing = call("POST", "/api/install", {})
    before = call("OPTIONS", "/api/install", headers={
        "Origin": "http://nas.test", "Access-Control-Request-Method": "POST",
        "Access-Control-Request-Headers": "content-type"})
    allowed = [h.strip().lower() for h in before.header("Access-Control-Allow-Headers").split(",")]
    report.test("I-3", "must", "other pages may send JSON",
                200 <= before.status < 300 and before.header("Access-Control-Allow-Origin") == "*"
                and ("content-type" in allowed or "*" in allowed),
                f"OPTIONS /api/install: HTTP {before.status}, Access-Control-Allow-Origin: "
                f"{before.header('Access-Control-Allow-Origin') or 'missing'}, Access-Control-Allow-Headers: "
                f"{before.header('Access-Control-Allow-Headers') or 'missing'}")

    refusal(report, "I-5", "refuses a request without a link", nothing, ("bad_request",))
    refusal(report, "I-5", "refuses what is not http:// or https://",
            call("POST", "/api/install", {"url": "ftp://nas.test/a.pkg"}), ("bad_url",))
    refusal(report, "I-9", "ignores fields that it does not know",
            call("POST", "/api/install", {"x-unknown": {"url": f"{base}/none.pkg", "urls": [f"{base}/none.pkg"]},
                                          "url": "ftp://nas.test/a.pkg"}), ("bad_url",))
    check_links(report, base, call)

    listed = jobs.json()
    entries = listed.get("jobs") if isinstance(listed, dict) else None
    if jobs.status != 200 or not isinstance(entries, list):
        report.test("I-8", "must", "GET /api/jobs lists the jobs", False, f'HTTP {jobs.status}, no "jobs"')
    else:
        problem = next(filter(None, map(job_problem, entries)), None)
        report.test("I-8", "must", f"GET /api/jobs lists the jobs ({len(entries)} now)", not problem, problem or "")
    gone = call("GET", "/api/jobs/987654321")
    j = gone.json()
    report.test("I-7", "must", "GET /api/jobs/<id> says when it does not know a job",
                gone.status == 404 and isinstance(j, dict) and j.get("code") == "not_found",
                f"HTTP {gone.status} instead of 404 with the code not_found")

    for feature, path, kind in (("install-page", "/install?url=ftp%3A%2F%2Fnas.test%2Fa.pkg", "text/html"),
                                ("blep-js", "/blep.js", "javascript"),
                                ("favicon", "/favicon.svg", "image/svg+xml"),
                                ("get-install", "/api/install?as=image&url=ftp%3A%2F%2Fnas.test%2Fa.pkg", "")):
        a = call("GET", path)
        there = a.status in ((200, 400) if kind == "text/html" else (200,) if kind else (400,)) and \
            kind in a.header("Content-Type")
        path = path.partition("?")[0]
        if feature in features:
            report.test("I-2", "must", f'"{feature}" is true: GET {path} answers', there,
                        f"HTTP {a.status}, {a.header('Content-Type') or 'no Content-Type'}")
        else:
            report.test("I-11", "should", f"GET {path} exists and is in features", False,
                        "it exists; name it in features" if there else "links, buttons and pages on https:// need it")
    if package:
        check_install(report, call, package)
    else:
        report.skip("I-4", "must", "installs a package and reports it to the end",
                    "nothing was installed; --install <link to a package> tries it")
    report.test("I-3", "must", "other pages may read the answers", not closed,
                "no Access-Control-Allow-Origin: * on " + ", ".join(closed))


def check_links(report, base, call):
    """The installer has to look at a link before it takes it."""
    rule, text = "I-6", "looks at a link before it takes it"
    try:
        me = own_address(base)
        server = http.server.ThreadingHTTPServer(("", 0) if ":" not in me else (me, 0), NoPackages)
    except OSError as e:
        report.skip(rule, "must", text, f"this computer cannot serve the test files: {e}")
        return
    server.seen = []
    server.handle_error = lambda *a: None       # who asked hung up: it had enough
    threading.Thread(target=server.serve_forever, daemon=True).start()
    site = f"http://{as_host(me)}:{server.server_address[1]}"
    try:
        page = call("POST", "/api/install", {"url": site + "/page.pkg"})
        j = page.json() if isinstance(page.json(), dict) else {}
        if not server.seen and j.get("ok") is False and j.get("code") in ("unreachable", "not_package", "http_status"):
            report.skip(rule, "must", text, "it says that it cannot reach this computer; "
                        "is a firewall in the way, or are the two on different networks?")
            return
        refusal(report, rule, text + ": a page is no package", page, ("not_package",))
        if j.get("ok") is not False:
            for i in j["ids"][:16] if isinstance(j.get("ids"), list) else []:
                call("POST", "/api/cancel", {"id": i})
        refusal(report, rule, text + ": a file that is not there",
                call("POST", "/api/install", {"url": site + "/gone.pkg"}), ("http_status",), {"status": 404})
        refusal(report, rule, text + ": a file that does not fit",
                call("POST", "/api/install", {"url": site + "/huge.pkg"}), ("no_space", "not_package"))
        with socket.socket() as s:                     # a port on which nobody listens
            s.bind(("", 0))
            dead = s.getsockname()[1]
        refusal(report, rule, text + ": a server that is not there",
                call("POST", "/api/install", {"url": f"http://{as_host(me)}:{dead}/a.pkg"}), ("unreachable",))
    finally:
        server.shutdown()
        server.server_close()


def check_install(report, call, package):
    a = call("POST", "/api/install", {"url": package})
    j = a.json() if isinstance(a.json(), dict) else {}
    ids = j.get("ids")
    if not report.test("I-4", "must", "takes the package", a.status == 200 and j.get("ok") is True and
                       isinstance(ids, list) and len(ids) == 1 and type(ids[0]) is int and ids[0] > 0,
                       f"HTTP {a.status}: {a.body[:300].decode('utf-8', 'replace')}"):
        return
    listed = call("GET", "/api/jobs").json()
    listed = listed.get("jobs") if isinstance(listed, dict) else None
    first = listed[0] if isinstance(listed, list) and listed else None
    report.test("I-8", "must", "the new job is the first in the list",
                isinstance(first, dict) and first.get("id") == ids[0], f"the first is {json.dumps(first)[:200]}")
    b = call("POST", "/api/install", {"url": package}).json()
    job = call("GET", f"/api/jobs/{ids[0]}").json()
    if isinstance(job, dict) and job.get("state") not in FINAL:
        report.test("I-10", "must", "the same link while it installs is the same job",
                    isinstance(b, dict) and b.get("ids") == ids, f"it answered {json.dumps(b)[:200]}")
    else:
        report.skip("I-10", "must", "the same link while it installs is the same job",
                    "it was over too soon; try a larger package")
    seen, problem, most, since = [], None, -1, time.monotonic()
    while True:
        a = call("GET", f"/api/jobs/{ids[0]}")
        if a.status == 404:
            problem = f"it was gone {'after ' + seen[-1] if seen else 'at once'}, before anybody could see its end"
            break
        job = a.json()
        problem = job_problem(job)
        if problem:
            break
        if job["state"] not in seen or job["done"] > most:
            most, since = max(most, job["done"]), time.monotonic()
        if not seen or seen[-1] != job["state"]:
            seen.append(job["state"])
        if job["state"] in FINAL:
            break
        if time.monotonic() - since > STALLED:
            problem = f'it does not get any further for {STALLED // 60} minutes at "{job["state"]}"'
            break
        time.sleep(1)
    if not problem and call("GET", f"/api/jobs/{ids[0]}").status == 404:
        problem = f'it was gone right after "{seen[-1]}", before others could see its end'
    report.test("I-7", "must", "reports the job to its end" + (f" ({' > '.join(seen)})" if seen else ""),
                not problem, problem or "")
    if not problem and seen and seen[-1] == "failed":
        report.test("I-7", "must", "a job that failed says why", bool(job.get("message") or job.get("error")),
                    'neither "message" nor "error"')


# --------------------------------------------------------------------- lists

class Links(html.parser.HTMLParser):
    """The links and the marked elements of a page."""

    def __init__(self):
        super().__init__(convert_charrefs=True)
        self.links, self.marked, self.scripts, self.base = [], [], [], None

    def handle_starttag(self, tag, attrs):
        a = dict(attrs)
        if tag == "a" and a.get("href"):
            self.links.append(a)
        if "data-blep-url" in a:
            self.marked.append(a)
        if tag == "script" and a.get("src"):
            self.scripts.append(a)
        if tag == "base" and a.get("href") and not self.base:
            self.base = a["href"]


def text_of(answer):
    m = re.search(r"charset=\"?([\w-]+)", answer.header("Content-Type"), re.I)
    try:
        return answer.body.decode(m.group(1) if m else "utf-8", "replace")
    except LookupError:
        return answer.body.decode("utf-8", "replace")


def path_of(url):
    return urllib.parse.unquote(split(url).path)


def one_of(entry, *names):
    return next((entry[n] for n in names if entry.get(n) not in (None, "")), None)


def name_of(entry):
    """The file's name. "base" is the whole one when it starts with "name": `serve` cuts that."""
    name, base = entry.get("name"), entry.get("base")
    return base if isinstance(name, str) and isinstance(base, str) and name and base.startswith(name) else name or None


def entries_of(j):
    """The array of a JSON list, or None."""
    if isinstance(j, list):
        return j
    if isinstance(j, dict):
        return next((j[n] for n in ("entries", "files", "items") if isinstance(j.get(n), list)), None)
    return None


def read_json_list(url, entries):
    """[(address, is a folder, entry)], and what is wrong with the entries."""
    out, wrong = [], []
    for n, e in enumerate(entries):
        if not isinstance(e, dict):
            wrong.append(f"entry {n} is not an object")
            continue
        name, where = name_of(e), one_of(e, "url", "href")
        if not isinstance(name, str) and not isinstance(where, str):
            wrong.append(f'entry {n} has neither "name" nor "url"')
            continue
        folder = e.get("dir") is True or e.get("is_dir") is True or \
            str(e.get("type", "")).lower() in ("directory", "folder", "dir")
        size = e.get("size")
        if size is not None and not isinstance(size, str) and (not is_number(size) or size < 0):
            wrong.append(f'entry {n}: "size" is {json.dumps(size)}')
        where = join(url, where if isinstance(where, str) else "./" + urllib.parse.quote(name))
        if not where:
            wrong.append(f"entry {n} has an address that is none")
            continue
        out.append((where, folder or path_of(where).endswith("/"), e))
    return out, wrong


def other_names(j, entries):
    """What blep understands as well, but the standard does not have."""
    out = {f'"{n}"' for n in ("files", "items") if isinstance(j, dict) and j.get(n) is entries}
    for e in entries:
        if isinstance(e, dict):
            out |= {f'"{n}"' for n in ("href", "cover", "is_dir") if n in e and not e.get(STANDARD_NAME[n])}
            if e.get("dir") is None and str(e.get("type", "")).lower() in ("directory", "folder", "dir"):
                out.add('"type"')
            if isinstance(e.get("size"), str):
                out.add('"size" as a text')
    return sorted(out)


STANDARD_NAME = {"href": "url", "cover": "icon", "is_dir": "dir"}


def is_package(url, entry=None):
    name = name_of(entry or {})
    return path_of(url).lower().endswith(".pkg") or isinstance(name, str) and name.lower().endswith(".pkg")


def look_at(url):
    """A package's first bytes, asked for the way a console does: what is
    wrong ("reach", "range" or "magic", and how), and its size."""
    try:
        a = ask("GET", url, headers={"Range": "bytes=0-3"}, most=64, hops=5)
    except Unreachable as e:
        return "gone", str(e), None
    if a.status >= 400:
        return "reach", f"HTTP {a.status}", None
    total = re.fullmatch(r"bytes 0-3/(\d+|\*)", a.header("Content-Range").strip())
    if a.status != 206 or not total or len(a.body) != 4:
        return "range", f"HTTP {a.status}, Content-Range: {a.header('Content-Range') or 'missing'}, " \
            f"{len(a.body)}{' or more' if len(a.body) == 64 else ''} bytes for bytes=0-3", None
    size = None if total.group(1) == "*" else int(total.group(1))
    return ("", "", size) if a.body in MAGIC else ("magic", f"it starts with {a.body!r}", size)


def check_packages(report, packages, reach, parts, magic):
    """packages: {address: size in the list, or None}; the others are the rules
    to name when one cannot be read, not in parts, or is no package."""
    wrong = {"reach": [], "gone": [], "range": [], "magic": [], "size": []}
    looked = 0
    for url, size in list(packages.items())[:MOST]:
        what, why, real = look_at(url)
        looked += 1
        name = path_of(url).rsplit("/", 1)[-1] or url
        if what:
            wrong[what].append(f"{name}: {why}")
        if is_number(size) and real is not None and real != size:
            wrong["size"].append(f"{name}: the list says {size}, the server {real}")
        if len(wrong["gone"]) == 3 and looked == 3:      # the server is not there at all
            break

    def told(kind):
        return "\n             ".join(wrong[kind][:5]) + (f"\n             and {len(wrong[kind]) - 5} more"
                                                          if len(wrong[kind]) > 5 else "")
    if wrong["gone"]:
        report.skip(reach, "must", "the packages can be read",
                    "this computer cannot, and the console may not either: " + told("gone"))
    if len(wrong["gone"]) == looked:
        return
    report.test(reach, "must", f"the packages can be read without a login ({looked})", not wrong["reach"], told("reach"))
    report.test(parts, "must", "they answer Range requests", not wrong["range"], told("range"))
    if wrong["size"]:
        report.test("L-2", "should", "the list has the right sizes", False, told("size"))
    report.test(magic, "must", "they are packages", not wrong["magic"], told("magic"))
    where = join(next(iter(packages)), "./none-7f3a9c.crc")
    try:
        a = ask("GET", where, headers={"Range": "bytes=0-1107"}, most=64, hops=5)
        report.test("L-11", "should", "an address where nothing is gives 404", a.status >= 400,
                    f"HTTP {a.status} for {where}: a paused download may not go on")
    except Unreachable:
        pass
    if len(packages) > looked:
        report.skip(reach, "must", f"the other {len(packages) - looked} packages", f"only the first {looked} were looked at")


def check_list(report, url):
    if "://" not in url:
        url = "http://" + url
    if not split(url).path:
        url += "/"
    path = path_of(url).lower()
    if not report.test("L-3", "must", "the list's address ends in / or in .json, without a ?",
                       path.endswith(("/", ".json")) and not split(url).query,
                       "readers take it for a folder, add the / and ask for something else"):
        url = url.partition("?")[0]                      # as readers do
        url += "" if path.endswith(("/", ".json")) else "/"
    try:
        a = ask("GET", url, headers={"Accept": "application/json, */*;q=0.5"}, hops=5)
    except Unreachable as e:
        report.test("L-1", "must", "answers", False, str(e))
        return
    if not report.test("L-1", "must", "the list can be read without a login", a.status == 200, f"HTTP {a.status}"):
        return
    url, j = a.url, a.json()
    entries = entries_of(j)
    if j is not None and not isinstance(j, (str, int, float, bool)):
        if not report.test("L-2", "must", "the JSON is a list", entries is not None,
                           'neither an array nor an object with an array in "entries"'):
            return
        found, wrong = read_json_list(url, entries)
        report.test("L-2", "must", f"every entry can be read ({len(entries)})", not wrong,
                    "; ".join(wrong[:5]) + (f"; and {len(wrong) - 5} more" if len(wrong) > 5 else ""))
        other = other_names(j, entries)
        report.test("L-6", "should", "programs get JSON", True)
        if other:
            report.test("L-2", "should", "the fields have the standard's names", False,
                        f"blep understands {', '.join(other)} too, but others may not")
    else:
        page = Links()
        page.feed(text_of(a))
        base = join(url, page.base or "")
        found = []
        for link in page.links:
            where = join(base, link["href"].strip())
            found.append((where, path_of(where).endswith("/"), {}))
        report.skip("L-6", "should", "programs get JSON", "it answers with a page, which readers understand as well")
        report.test("L-2", "must", "the page is a list of links", bool(page.links),
                    "there is no link in it; a list that a script makes cannot be read, but a JSON one can")
    host = split(url).hostname
    folder = path_of(url).rsplit("/", 1)[0] + "/"
    packages, folders, other, odd, deep = {}, set(), set(), set(), set()
    for where, is_dir, entry in found:
        if split(where).scheme not in ("http", "https"):
            continue
        if is_dir:
            rest = path_of(where)[len(folder):].strip("/") if path_of(where).startswith(folder) else ""
            if entries is not None and (split(where).query or one_of(entry, "url", "href") and
                                        not path_of(where).endswith(("/", ".json"))):
                odd.add(where)
            elif rest and "/" not in rest and split(where)[:2] == split(url)[:2]:
                folders.add(where)
            elif entries is not None:
                deep.add(where)
        elif is_package(where, entry):
            if split(where).hostname == host:
                # A page often links a file more than once: its picture, its name, "?dl=1".
                packages.setdefault(where if entries is not None else where.partition("?")[0], entry)
            else:
                other.add(where)
    if odd:
        report.test("L-3", "must", 'the address of a folder ends in "/" or ".json" and has no "?"', False, min(odd))
    if deep:
        report.test("L-4", "should", "folders are directly below the list", False,
                    f"readers leave out {len(deep)}, such as {min(deep)}")
    report.test("L-4", "should", f"has something to show: {len(packages)} packages, {len(folders)} folders",
                packages or folders, "nothing ends in .pkg, and there is no folder directly below")
    report.test("L-4", "should", "packages are on the list's own host", not other,
                f"readers leave out {len(other)}, such as {next(iter(other), '')}")
    if packages:
        check_packages(report, {where: entry.get("size") for where, entry in packages.items()}, "L-1", "L-5", "L-2")
    else:
        report.skip("L-5", "must", "packages can be read in parts", "there is no package in this list")


# --------------------------------------------------------------------- pages

def check_page(report, url):
    if "://" not in url:
        url = "http://" + url
    try:
        a = ask("GET", url, headers={"Accept": "text/html"}, hops=5, most=PAGE_MAX)
    except Unreachable as e:
        report.test("P-1", "must", "answers", False, str(e))
        return
    if not report.test("P-1", "must", "the page can be read", a.status == 200, f"HTTP {a.status}"):
        return
    page = Links()
    page.feed(text_of(a))
    base = join(a.url, page.base or "")
    plain = [n for n in page.links if n.get("data-blep") != "off" and "data-blep-url" not in n and
             path_of(join(base, n["href"].strip())).lower().endswith(".pkg")]
    report.test("P-1", "should", f"has packages: {len(plain)} links, {len(page.marked)} marked elements",
                plain or page.marked,
                "no link ends in .pkg and nothing has data-blep-url; what a script adds later is not seen here")
    wrong = []
    for n in page.marked:
        where = join(base, (n.get("data-blep-url") or "").strip())
        if not (n.get("data-blep-url") or "").strip() or split(where).scheme not in ("http", "https"):
            wrong.append(json.dumps(n.get("data-blep-url")))
    if page.marked:
        report.test("P-2", "must", "every data-blep-url is an address", not wrong, ", ".join(wrong[:5]))
    local = [n for n in ([join(base, x["href"].strip()) for x in plain] +
                         [join(base, x["data-blep-url"] or "") for x in page.marked])
             if split(n).hostname in ("localhost", "127.0.0.1", "::1")]
    report.test("P-3", "must", "the console can reach the packages", not local or
                split(a.url).hostname in ("localhost", "127.0.0.1", "::1"),
                f"localhost is the console itself there: {next(iter(local), '')}")
    links = {join(base, x["href"].strip()): None for x in plain}
    links.update({join(base, x["data-blep-url"].strip()): None for x in page.marked if (x["data-blep-url"] or "").strip()})
    links = {n: None for n in links if split(n).scheme in ("http", "https")}
    if links:
        check_packages(report, links, "P-3", "S-1", "P-1")
    script = [n["src"] for n in page.scripts if path_of(n["src"]).endswith("blep.js")]
    report.test("P-4", "should", "loads blep.js, which makes the buttons", script,
                "a page with buttons of its own does not need it")
    if a.url.startswith("https://") and any(n.startswith("http://") for n in script):
        report.test("P-4", "should", "blep.js can load on an https:// page", False,
                    "browsers do not load a script from http:// there; host a copy, see docs/INTEGRATION.md")


def main():
    p = argparse.ArgumentParser(description="Checks something against the blep standard (docs/STANDARD.md).")
    p.add_argument("what", choices=("installer", "list", "page"))
    p.add_argument("address")
    p.add_argument("--install", metavar="LINK", help="installer: also install this package")
    p.add_argument("--json", action="store_true", help="print the result as JSON")
    args = p.parse_args()
    for out in (sys.stdout, sys.stderr):
        if hasattr(out, "reconfigure"):
            out.reconfigure(errors="backslashreplace")
    if args.install and args.what != "installer":
        p.error("--install is for an installer")
    report = Report(args.json)
    try:
        if args.what == "installer":
            check_installer(report, args.address, args.install)
        else:
            {"list": check_list, "page": check_page}[args.what](report, args.address)
    except Unreachable as e:
        report.test("I-1" if args.what == "installer" else "L-1" if args.what == "list" else "P-1",
                    "must", "answers every request", False, str(e))
    except Exception as e:  # noqa: BLE001  whatever a stranger's server sends, the result is a report
        report.test("I-1" if args.what == "installer" else "L-1" if args.what == "list" else "P-1",
                    "must", "answers in a way that can be read", False, f"{type(e).__name__}: {e}")
    return report.end()


if __name__ == "__main__":
    sys.exit(main())
