#!/usr/bin/env python3
"""The smallest installer that follows docs/STANDARD.md, to start from.

    python3 examples/installer.py          # then open a page with buttons on this computer, or:
    python3 tools/check_standard.py installer http://127.0.0.1:2537

It installs nothing: it looks at the package, reads it once and counts the
bytes. Put your console's installer where install() is. Pages, apps and file
servers that work with blep work with it as they are.

This file is in the public domain (CC0-1.0): copy it into whatever you make.
SPDX-License-Identifier: CC0-1.0
"""

import http.client
import http.server
import itertools
import json
import re
import shutil
import sys
import threading
import urllib.error
import urllib.parse
import urllib.request

NAME, VERSION = "example-installer", "1.0"
FEATURES = ["job", "error-codes"]      # only what is really here
FINAL = ("done", "handed", "failed")
PACKAGE = (b"\x7fCNT", b"\x7fFIH", b"\x7fLIH")
FOLDER = "."                           # where the packages go
jobs, lock, numbers = {}, threading.Lock(), itertools.count(1)


class Refused(Exception):
    def __init__(self, code, error, **more):
        super().__init__(error)
        self.answer = dict(ok=False, error=error, code=code, **more)


def look_at(url):
    """The size of the package behind a link, or a refusal that says why."""
    if not isinstance(url, str) or not re.match(r"https?://[^/]", url, re.I):
        raise Refused("bad_url", "the link must start with http:// or https://")
    try:
        with urllib.request.urlopen(urllib.request.Request(url, headers={"Range": "bytes=0-3"}), timeout=10) as r:
            start = r.read(4)
            size = r.headers.get("Content-Range", "").rpartition("/")[2] if r.status == 206 else \
                r.headers.get("Content-Length", "")
    except urllib.error.HTTPError as e:
        raise Refused("http_status", f"the server answered HTTP {e.code}", status=e.code) from None
    except (OSError, ValueError, http.client.HTTPException) as e:
        raise Refused("unreachable", f"cannot connect to the server: {e}") from None
    if start not in PACKAGE:
        raise Refused("not_package", "the file is not a PS4 or PS5 package")
    size, free = int(size) if size.isdigit() else 0, shutil.disk_usage(FOLDER).free      # 0: not known
    if size > free:
        raise Refused("no_space", f"not enough space: needs {size} bytes, {free} free", needed=size, free=free)
    return size


def install(job):
    """Here your console's installer does its work."""
    try:
        with urllib.request.urlopen(job["url"], timeout=30) as r:
            job["state"] = "downloading"
            while data := r.read(1 << 20):
                job["done"] += len(data)
        if job["total"] and job["done"] != job["total"]:
            raise OSError(f"the server sent {job['done']} of {job['total']} bytes")
        job["state"] = "done"
    except (OSError, http.client.HTTPException) as e:
        job["message"], job["state"] = str(e) or type(e).__name__, "failed"


def take(request):
    url = request.get("url")
    if not url:
        raise Refused("bad_request", "there is no link in the request")
    size = look_at(url)
    with lock:
        for job in jobs.values():
            if job["url"] == url and job["state"] not in FINAL:
                return {"ok": True, "ids": [job["id"]]}
        name = request.get("name") or urllib.parse.unquote(urllib.parse.urlsplit(url).path.rpartition("/")[2])
        job = dict(id=next(numbers), name=str(name), url=url, icon=str(request.get("icon") or ""), state="queued",
                   done=0, total=size, error=None, message="")
        jobs[job["id"]] = job
    threading.Thread(target=install, args=(job,), daemon=True).start()
    return {"ok": True, "ids": [job["id"]]}


class Handler(http.server.BaseHTTPRequestHandler):
    def answer(self, status, value=None):
        body = b"" if value is None else json.dumps(value).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Access-Control-Allow-Origin", "*")
        self.send_header("Access-Control-Allow-Methods", "GET, POST, OPTIONS")
        self.send_header("Access-Control-Allow-Headers", "Content-Type")
        self.end_headers()
        self.wfile.write(body)

    def do_OPTIONS(self):
        self.answer(204)

    def do_GET(self):
        path = urllib.parse.urlsplit(self.path).path
        if path == "/api":
            return self.answer(200, {"name": NAME, "version": VERSION, "api": 1, "features": FEATURES})
        if path == "/api/jobs":
            with lock:
                newest = [dict(j) for j in reversed(jobs.values())][:32]
            return self.answer(200, {"jobs": newest})
        m = re.fullmatch(r"/api/jobs/(\d{1,9})", path)
        if m and int(m.group(1)) in jobs:
            return self.answer(200, jobs[int(m.group(1))])
        self.answer(404, {"ok": False, "error": "not found", "code": "not_found"})

    def do_POST(self):
        length = self.headers.get("Content-Length", "")
        if not length.isdigit():
            self.close_connection = True
            return self.answer(411, {"ok": False, "error": "send the request with a Content-Length", "code": "bad_request"})
        body = self.rfile.read(min(int(length), 65536))
        if self.path != "/api/install":
            return self.answer(404, {"ok": False, "error": "not found", "code": "not_found"})
        try:
            request = json.loads(body)
            if not isinstance(request, dict):
                raise ValueError
            self.answer(200, take(request))
        except ValueError:
            self.answer(400, {"ok": False, "error": "the request is not a JSON object", "code": "bad_request"})
        except Refused as e:
            self.answer(400, e.answer)

    def log_message(self, *args):
        pass


if __name__ == "__main__":
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 2537
    try:
        server = http.server.ThreadingHTTPServer(("", port), Handler)
    except OSError as e:
        sys.exit(f"cannot listen on port {port}: {e}. Does another installer run?")
    print(f"http://127.0.0.1:{port}")
    server.serve_forever()
