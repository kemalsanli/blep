#!/usr/bin/env python3
"""A small file server for testing blep and the console's downloader.

Serves the files in one directory under several paths, so one package can
be offered with and without Range support and behind redirects:

    /f/<name>          Range requests supported (single range)
    /norange/<name>    Range ignored: always 200 with the whole file
    /redirect/<name>   302 to /f/<name>
    /redirect2/<name>  302 to /redirect/<name> (two hops)
    /signed/<name>     only with the query exactly "sig=ok", else 403 (like
                       a signed cloud-storage link)
    /redirect-signed/<name>  302 to /signed/<name>?sig=ok (like a GitHub
                       release asset)
    /nolen/<name>      no Content-Length: the file, then the connection closes
    /short/<name>      Content-Length is the whole file, but only the first
                       MiB is sent before the connection closes (a dying
                       upstream)
    /liar/<name>       a 206 whose Content-Length is the whole file's size,
                       followed by the file from the range's start on (as
                       a Real-Debrid download host answers bytes=0-0)
    /redirect-to/<port>/<name>  302 to http://127.0.0.1:<port>/f/<name>
                       (another origin)
    /bounce?to=<address>  302 to that address, whatever it is

Generated files, of any size and never on disk, for tests of the fast relay:

    /gen/<size>/<name>   a package of <size> bytes: the package magic, then
                       every 8-byte word holds its own offset (little
                       endian), so a byte in the wrong place shows whatever
                       order the file was read in. Range requests are
                       answered and the connection is closed after each
                       answer, as Real-Debrid's download hosts do.

Behaviours go before /gen/ and can be combined, e.g.
/rate/2048/drop/5/gen/1073741824/x.pkg. The counted ones count the requests
for more than 1 MiB of that address, from 1:

    /keep/             keep the connection open after an answer
    /rate/<KiB/s>/     each connection sends at that rate
    /ramp/<MiB>/<KiB/s>/  and at this one once so much of that address was
                       sent, all connections together
    /drop/<n>/         every n-th request is cut in the middle of its body
    /stall/<n>/<bytes>/  the n-th request stops after <bytes> and stays open
    /maxconn/<n>/      503 while n requests of that address are being served
    /busy/<percent>/   503 to that share of all requests, whatever the load,
                       as the storage behind some file hosters does
    /flip/<n>/         from the n-th request on the server has another file
                       of the same size: every byte inverted, with another
                       Last-Modified and ETag
    /novalid/<n>/      the same, but the other file is sent without
                       Last-Modified and ETag
    /wrongrange/<n>/   the range answered to the n-th request starts one
                       byte later than the one asked for (to the next one
                       when the client left that one unread)
    /until/<ms>/       403 once the clock passes <ms> (epoch milliseconds)
    /redir/<rest>      302 to /<rest>
    /expire/<s>/<rest> 302 to /until/<now + s seconds>/<rest>: a signed
                       target that expires
    /tag/<x>/          nothing: makes another address for the same file

GET /stats answers with JSON: connections open now and the most at once
("open", "open_max"), the most TLS handshakes in progress at once
("hs_max"), requests being served ("active"). GET /stats/reset zeroes the
maxima. Each /gen/ request is logged when it ends, with the time it began
("t0"), the bytes sent ("sent") and the connections open when it began.

It also plays a debrid service (Real-Debrid's API) under /rd/rest/1.0/:
hosts/domains lists hoster.test and mega.nz; user and unrestrict/link take
the token "goodtoken123" ("freetoken123" for a free account). A link
http://hoster.test/pkg/<name> becomes /f/<name> here; http://hoster.test/gone
is a file the hoster lost. http://hoster.test/dl/<chunks>/<scheme>/<port>/<rest>
becomes <scheme>://<host>:<port>/<rest> with that many "chunks" (https on
rd.blep.test, http on 127.0.0.1), for links to /gen/ files. Answers escape
"/" as "\/", as the real one does.

--tls PORT,CERT,KEY[,OPTION...] serves the same paths over TLS on one more
port, with that certificate (PEM, the chain if there is one) and key; it
can be given several times, so one run offers a good certificate and bad
ones. Options: tls1.2 or tls1.3 (only that version), chunked (the debrid
answers come in small chunks, without Content-Length), hsdelay=<ms> (each
handshake takes that much longer). The debrid service's
direct links always point at the plain port.

--rate limits each transfer to that many MB/s, to watch progress.

Every request is printed, with its Range header and User-Agent, so the
log shows how a client reads a package. With --log the same lines are
written to a file as JSON, together with the port, the HTTP version,
whether the request came over TLS and whether it carried an Authorization
header ("auth"). A TLS handshake that fails is logged as "tls_error": no
request, and so no header, arrived on that connection.

With --arrivals every request is also written to a second file the moment
its head has been read, before anything is answered: a test that reads it
after the client got its answer sees every request that reached the server.

    python3 tools/testserver.py --dir ~/pkgs --port 8000
"""

import argparse
import json
import mimetypes
import os
import random
import re
import ssl
import sys
import threading
import time
import urllib.parse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

CHUNK = 256 * 1024
GEN_MAGIC = b"\x7fCNT\0\0\0\0"
GEN_LARGE = 1024 * 1024       # requests longer than this are counted
GEN_MODIFIED = "Wed, 01 Jan 2025 00:00:00 GMT"
GEN_FLIPPED = "Thu, 02 Jan 2025 00:00:00 GMT"

INVERT = bytes(255 - i for i in range(256))

_gen_templates = {}


def gen_bytes(start, n):
    """n bytes of a generated file from offset start."""
    first = start & ~7
    words = ((start + n + 7) & ~7) // 8 - first // 8
    t = _gen_templates.get(words)
    if t is None:
        # word i holds 8 * i; ones has a 1 in every word, so adding
        # first * ones adds first to each word (no carry: offsets are small)
        base = int.from_bytes(b"".join((8 * i).to_bytes(8, "little")
                                       for i in range(words)), "little")
        ones = int.from_bytes(b"\x01\0\0\0\0\0\0\0" * words, "little")
        t = _gen_templates[words] = (base, ones)
    data = (t[0] + first * t[1]).to_bytes(words * 8, "little")
    if first == 0:
        data = GEN_MAGIC + data[8:]
    return data[start - first:start - first + n]


class Counters:
    lock = threading.Lock()
    open = 0            # connections
    open_max = 0
    hs = 0              # TLS handshakes in progress
    hs_max = 0
    active = 0          # /gen/ requests being served
    requests = {}       # address -> large requests so far
    serving = {}        # address -> requests being served
    wrong = {}          # address -> the request that gets the wrong range
    ramped = {}         # address -> bytes sent on the way to its faster rate


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    root = "."
    rate = 0.0
    log_file = None
    log_lock = threading.Lock()
    arrivals_file = None
    plain_port = 0

    def parse_request(self):
        ok = super().parse_request()
        if ok and self.arrivals_file:
            entry = {
                "time": round(time.time(), 3),
                "method": self.command,
                "path": self.path,
                "range": self.headers.get("Range"),
                "port": self.server.server_address[1],
                "http": self.request_version,
                "tls": isinstance(self.connection, ssl.SSLSocket),
                "auth": self.headers.get("Authorization") is not None,
            }
            with self.log_lock, open(self.arrivals_file, "a") as f:
                f.write(json.dumps(entry) + "\n")
        return ok

    def log_message(self, fmt, *args):  # replaced by record()
        pass

    def setup(self):
        super().setup()
        with Counters.lock:
            Counters.open += 1
            Counters.open_max = max(Counters.open_max, Counters.open)

    def finish(self):
        with Counters.lock:
            Counters.open -= 1
        try:
            super().finish()
        except OSError:
            pass   # the client is gone

    def record(self, status, note="", **more):
        entry = {
            "time": round(time.time(), 3),
            "client": self.client_address[0],
            "method": self.command,
            "path": self.path,
            "range": self.headers.get("Range"),
            "agent": self.headers.get("User-Agent"),
            "status": status,
            "port": self.server.server_address[1],
            "http": self.request_version,
            "tls": isinstance(self.connection, ssl.SSLSocket),
            "auth": self.headers.get("Authorization") is not None,
        }
        if note:
            entry["note"] = note
        entry.update(more)
        line = (f"{self.client_address[0]} {self.command} {self.path} "
                f"range={entry['range']} -> {status} {note} "
                f"agent={entry['agent']!r}")
        print(line, file=sys.stderr, flush=True)
        if self.log_file:
            with self.log_lock, open(self.log_file, "a") as f:
                f.write(json.dumps(entry) + "\n")

    def send_plain(self, status, text, extra=None):
        body = text.encode()
        self.send_response(status)
        self.send_header("Content-Type", "text/plain")
        self.send_header("Content-Length", str(len(body)))
        for k, v in (extra or {}).items():
            self.send_header(k, v)
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(body)
        self.record(status)

    # ---- a fake debrid service ----------------------------------------------

    RD = "/rd/rest/1.0/"
    RD_TOKENS = {"goodtoken123": "premium", "freetoken123": "free"}

    def send_rd(self, status, obj):
        body = json.dumps(obj).replace("/", "\\/").encode()
        self.record(status, "debrid")   # first: whoever has the answer finds it in the log
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        if getattr(self.server, "chunked", False):
            # as the real service may answer: small chunks, one with an
            # extension, and a trailer
            self.send_header("Transfer-Encoding", "chunked")
            self.end_headers()
            for i in range(0, len(body), 7):
                piece = body[i:i + 7]
                ext = b";x=1" if i == 7 else b""
                self.wfile.write(b"%x%s\r\n%s\r\n" % (len(piece), ext, piece))
                self.wfile.flush()
            self.wfile.write(b"0\r\nX-Trailer: 1\r\n\r\n")
        else:
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

    def rd_account(self):
        auth = self.headers.get("Authorization", "")
        token = auth[7:] if auth.startswith("Bearer ") else ""
        return self.RD_TOKENS.get(token)

    def debrid(self, method):
        what = urllib.parse.urlsplit(self.path).path[len(self.RD):]
        if method == "GET" and what == "hosts/domains":
            return self.send_rd(200, ["hoster.test", "mega.nz"])
        account = self.rd_account()
        if not account:
            return self.send_rd(401, {"error": "bad_token", "error_code": 8})
        if method == "GET" and what == "user":
            return self.send_rd(200, {"id": 1, "username": "tester",
                                      "type": account, "premium": 86400})
        if method == "POST" and what == "unrestrict/link":
            n = int(self.headers.get("Content-Length") or 0)
            form = urllib.parse.parse_qs(self.rfile.read(n).decode())
            link = urllib.parse.urlsplit((form.get("link") or [""])[0])
            if link.hostname != "hoster.test":
                return self.send_rd(503, {"error": "hoster_unsupported",
                                          "error_code": 16})
            port = self.plain_port or self.server.server_address[1]
            if link.path.startswith("/slow/"):
                # a slow answer, with a different direct link each time
                time.sleep(1.0)
                name = link.path[6:]
                return self.send_rd(200, {
                    "filename": name, "host": "hoster.test",
                    "download": f"http://127.0.0.1:{port}/f/{name}?r={time.time_ns()}"})
            if link.path.startswith("/self/"):
                # a broken service that points back at blep
                return self.send_rd(200, {
                    "filename": "x.pkg", "host": "hoster.test",
                    "download": f"http://127.0.0.1:{link.path[6:]}/api"})
            m = re.match(r"^/dl/(\d+)/(https?)/(\d+)/(.+)$", link.path)
            if m:
                chunks, scheme, to_port, rest = m.groups()
                host = "rd.blep.test" if scheme == "https" else "127.0.0.1"
                return self.send_rd(200, {
                    "id": "GEN", "filename": rest.rsplit("/", 1)[-1],
                    "link": link.geturl(), "host": "hoster.test",
                    "chunks": int(chunks),
                    "download": f"{scheme}://{host}:{to_port}/{rest}"})
            if not link.path.startswith("/pkg/"):
                return self.send_rd(503, {"error": "unavailable_file",
                                          "error_code": 24})
            name = link.path[5:]
            return self.send_rd(200, {
                "id": "ABC", "filename": name, "filesize": 1,
                "link": link.geturl(), "host": "hoster.test", "chunks": 16,
                "download": f"http://127.0.0.1:{port}/f/{name}"})
        return self.send_rd(404, {"error": "unknown_ressource", "error_code": 7})

    def do_POST(self):
        if self.path.startswith(self.RD):
            return self.debrid("POST")
        self.send_plain(405, "no\n")

    def resolve(self, name):
        name = urllib.parse.unquote(name)
        path = os.path.realpath(os.path.join(self.root, name))
        if not path.startswith(os.path.realpath(self.root) + os.sep):
            return None
        return path if os.path.isfile(path) else None

    def do_HEAD(self):
        self.do_GET()

    def do_GET(self):
        if self.path.startswith(self.RD):
            return self.debrid("GET")
        path = urllib.parse.urlsplit(self.path).path
        if path in ("/stats", "/stats/reset"):
            with Counters.lock:
                if path.endswith("reset"):
                    Counters.open_max = Counters.open
                    Counters.hs_max = Counters.hs
                body = json.dumps({"open": Counters.open,
                                   "open_max": Counters.open_max,
                                   "hs_max": Counters.hs_max,
                                   "active": Counters.active})
            return self.send_plain(200, body + "\n")
        m = re.match(r"^/redir/(.+)$", path)
        if m:
            return self.send_plain(302, "moved\n",
                                   {"Location": "/" + m.group(1)})
        m = re.match(r"^/expire/(\d+)/(.+)$", path)
        if m:
            until = int((time.time() + int(m.group(1))) * 1000)
            return self.send_plain(302, "moved\n", {
                "Location": f"/until/{until}/{m.group(2)}"})
        if "/gen/" in path:
            return self.send_gen(path)
        if path == "/bounce":
            query = urllib.parse.parse_qs(urllib.parse.urlsplit(self.path).query)
            self.send_plain(302, "moved\n", {"Location": query["to"][0]})
            return
        m = re.match(r"^/redirect-to/(\d+)/(.+)$", path)
        if m:
            self.send_plain(302, "moved\n", {
                "Location": f"http://127.0.0.1:{m.group(1)}/f/{m.group(2)}"})
            return
        m = re.match(r"^/(f|norange|redirect|redirect2|nolen|short|signed|redirect-signed|liar)/(.+)$", path)
        if not m:
            self.send_plain(404, "not found\n")
            return
        kind, name = m.groups()
        if kind == "redirect":
            self.send_plain(302, "moved\n", {"Location": f"/f/{name}"})
            return
        if kind == "redirect-signed":
            self.send_plain(302, "moved\n",
                            {"Location": f"/signed/{name}?sig=ok"})
            return
        if kind == "signed" and urllib.parse.urlsplit(self.path).query != "sig=ok":
            self.send_plain(403, "bad signature\n")
            return
        if kind == "redirect2":
            self.send_plain(302, "moved\n", {"Location": f"/redirect/{name}"})
            return
        file = self.resolve(name)
        if not file:
            self.send_plain(404, "no such file\n")
            return
        if kind == "nolen":
            self.send_unsized(file)
            return
        if kind == "short":
            self.send_file(file, honour_range=False, cut=1024 * 1024)
            return
        self.send_file(file, honour_range=(kind in ("f", "signed", "liar")),
                       liar=(kind == "liar"))

    # ---- generated files ----------------------------------------------------

    def parse_gen(self, path):
        """The behaviours before /gen/ and the size: (options, size) or None."""
        parts = path.strip("/").split("/")
        opts, i = {}, 0
        try:
            while i < len(parts):
                word = parts[i]
                if word == "gen":
                    return (opts, int(parts[i + 1])) if len(parts) == i + 3 else None
                if word == "keep":
                    opts["keep"] = True
                    i += 1
                elif word == "stall":
                    opts["stall"] = (int(parts[i + 1]), int(parts[i + 2]))
                    i += 3
                elif word == "ramp":
                    opts["ramp"] = (int(parts[i + 1]) << 20, int(parts[i + 2]) * 1024)
                    i += 3
                elif word == "tag":
                    i += 2
                elif word in ("rate", "drop", "maxconn", "busy", "flip", "wrongrange",
                              "until", "novalid"):
                    opts[word] = int(parts[i + 1])
                    i += 2
                else:
                    return None
        except (ValueError, IndexError):
            return None
        return None

    def send_gen(self, path):
        parsed = self.parse_gen(path)
        if not parsed or parsed[1] < 8:
            return self.send_plain(404, "not a generated file\n")
        opts, size = parsed
        t0 = time.time()
        with Counters.lock:
            open_now = Counters.open
        if "until" in opts and t0 * 1000 > opts["until"]:
            return self.send_plain(403, "expired\n")
        start, end, status = 0, size - 1, 200
        header = self.headers.get("Range")
        if header:
            m = re.match(r"^bytes=(\d+)-(\d*)$", header.strip())
            if not m:
                # like the real host: several ranges get the whole file
                header = None
            else:
                start = int(m.group(1))
                end = min(int(m.group(2)) if m.group(2) else size - 1, size - 1)
                if start > end:
                    return self.send_plain(416, "range not satisfiable\n",
                                           {"Content-Range": f"bytes */{size}"})
                status = 206
        length = end - start + 1
        large = length > GEN_LARGE and self.command != "HEAD"
        with Counters.lock:
            serving = Counters.serving.get(path, 0)
            refused = ("maxconn" in opts and serving >= opts["maxconn"] or
                       random.random() * 100 < opts.get("busy", 0))
            number = 0
            if not refused:
                Counters.serving[path] = serving + 1
                Counters.active += 1
                if large:
                    number = Counters.requests[path] = Counters.requests.get(path, 0) + 1
        if refused:
            self.close_connection = True
            return self.send_plain(503, "too many connections\n",
                                   {"Connection": "close"})
        try:
            self.gen_body(opts, size, start, end, status, number, t0, open_now)
        finally:
            with Counters.lock:
                Counters.serving[path] -= 1
                Counters.active -= 1

    def gen_body(self, opts, size, start, end, status, number, t0, open_now):
        length = end - start + 1
        path = urllib.parse.urlsplit(self.path).path
        shift = 1 if number and end + 1 < size and \
            number == Counters.wrong.get(path, opts.get("wrongrange")) else 0
        bare = number and number >= opts.get("novalid", 1 << 62)
        flipped = bare or (number and number >= opts.get("flip", 1 << 62))
        cut = length // 2 if number and opts.get("drop") and number % opts["drop"] == 0 else None
        stall = opts.get("stall")
        stall_at = stall[1] if stall and number == stall[0] else None
        rate = opts.get("rate", 0) * 1024
        ramp = opts.get("ramp") if rate else None
        keep = opts.get("keep", False) and cut is None and stall_at is None
        if not keep:
            self.close_connection = True
        self.send_response(status)
        self.send_header("Content-Type", "application/octet-stream")
        self.send_header("Content-Length", str(length))
        self.send_header("Accept-Ranges", "bytes")
        if not bare:
            self.send_header("Last-Modified", GEN_FLIPPED if flipped else GEN_MODIFIED)
            self.send_header("ETag", f'"gen-{size}{"-flipped" if flipped else ""}"')
        if status == 206:
            self.send_header("Content-Range",
                             f"bytes {start + shift}-{end + shift}/{size}")
        self.send_header("Connection", "keep-alive" if keep else "close")
        sent, note = 0, ""
        more = {"gen": True, "t0": round(t0, 3), "open": open_now,
                "first": start, "last": end, "number": number}
        if self.command == "HEAD":
            self.end_headers()
            return self.record(status, "head", sent=0, **more)
        step = CHUNK if not rate else max(4096, min(CHUNK, rate // 10))
        began, before = time.time(), 0
        try:
            self.end_headers()       # fails too when the client has left
            while sent < length:
                n = min(step, length - sent)
                if cut is not None and sent + n > cut:
                    n = cut - sent
                if stall_at is not None and sent + n > stall_at:
                    n = stall_at - sent
                if n > 0:
                    data = gen_bytes(start + shift + sent, n)
                    if flipped:
                        data = data.translate(INVERT)
                    self.wfile.write(data)
                    sent += n
                if cut is not None and sent >= cut:
                    note = "cut"
                    break
                if stall_at is not None and sent >= stall_at:
                    # silent, but open: until the client gives up
                    self.wfile.flush()
                    note = "stalled"
                    self.connection.settimeout(120)
                    try:
                        while self.connection.recv(4096):
                            pass
                    except OSError:
                        pass
                    break
                if ramp:
                    with Counters.lock:
                        Counters.ramped[path] = Counters.ramped.get(path, 0) + n
                        if Counters.ramped[path] >= ramp[0]:
                            began, before, rate, ramp = time.time(), sent, ramp[1], None
                if rate:
                    ahead = (sent - before) / rate - (time.time() - began)
                    if ahead > 0:
                        time.sleep(ahead)
        except (BrokenPipeError, ConnectionResetError, ssl.SSLError, OSError):
            note = "client left"
            if shift and not sent:
                with Counters.lock:
                    Counters.wrong[path] = Counters.requests[path] + 1
        self.record(status, note, sent=sent, **more)

    def send_unsized(self, file):
        size = os.path.getsize(file)
        self.send_response(200)
        self.send_header("Content-Type", "application/octet-stream")
        self.end_headers()
        self.close_connection = True   # the body ends at EOF
        sent = 0
        try:
            with open(file, "rb") as f:
                while sent < size:
                    data = f.read(min(CHUNK, size - sent))
                    if not data:
                        break
                    self.wfile.write(data)
                    sent += len(data)
        except (BrokenPipeError, ConnectionResetError):
            self.record(200, f"client left after {sent} bytes")
            return
        self.record(200, f"{sent} bytes, no Content-Length")

    def send_file(self, file, honour_range, cut=0, liar=False):
        size = os.path.getsize(file)
        start, end, status = 0, size - 1, 200
        header = self.headers.get("Range")
        if honour_range and header:
            m = re.match(r"^bytes=(\d*)-(\d*)$", header.strip())
            if not m or (not m.group(1) and not m.group(2)):
                self.send_plain(416, "bad range\n",
                                {"Content-Range": f"bytes */{size}"})
                return
            if m.group(1):
                start = int(m.group(1))
                end = int(m.group(2)) if m.group(2) else size - 1
            else:
                start = max(0, size - int(m.group(2)))
            end = min(end, size - 1)
            if start > end or start >= size:
                self.send_plain(416, "range not satisfiable\n",
                                {"Content-Range": f"bytes */{size}"})
                return
            status = 206
        length = end - start + 1
        if liar and status == 206:
            length = size - start   # sent and announced: the rest of the file
            self.close_connection = True
        self.send_response(status)
        kind = mimetypes.guess_type(file)[0] or "application/octet-stream"
        if file.endswith(".pkg"):
            kind = "application/octet-stream"
        self.send_header("Content-Type", kind)
        self.send_header("Content-Length", str(size if liar else length))
        if honour_range:
            self.send_header("Accept-Ranges", "bytes")
        if status == 206:
            self.send_header("Content-Range", f"bytes {start}-{end}/{size}")
        self.end_headers()
        sent = 0
        if self.command != "HEAD":
            try:
                with open(file, "rb") as f:
                    f.seek(start)
                    while sent < length:
                        data = f.read(min(CHUNK, length - sent))
                        if not data:
                            break
                        if cut and sent + len(data) > cut:
                            data = data[:cut - sent]
                        self.wfile.write(data)
                        sent += len(data)
                        if cut and sent >= cut:
                            break   # the upstream dies mid-body
                        if self.rate:
                            time.sleep(len(data) / (self.rate * 1024 * 1024))
            except (BrokenPipeError, ConnectionResetError):
                self.record(status, f"client left after {sent} bytes")
                return
        if cut:
            self.close_connection = True
            self.record(status, f"cut after {sent} of {length} bytes")
            return
        self.record(status, f"{sent} bytes")


class TLSServer(ThreadingHTTPServer):
    """The same handler over TLS. The handshake runs in the connection's
    own thread, so a client that fails it does not hold up the others."""
    context = None
    chunked = False
    hsdelay = 0.0

    def finish_request(self, request, client_address):
        with Counters.lock:
            Counters.hs += 1
            Counters.hs_max = max(Counters.hs_max, Counters.hs)
        try:
            if self.hsdelay:
                time.sleep(self.hsdelay)
            request.settimeout(10)
            conn = self.context.wrap_socket(request, server_side=True)
            conn.settimeout(None)
        except (ssl.SSLError, OSError) as e:
            with Counters.lock:
                Counters.hs -= 1
            entry = {"time": round(time.time(), 3), "client": client_address[0],
                     "port": self.server_address[1], "tls": True,
                     "auth": False, "tls_error": str(e)}
            print(f"{client_address[0]} TLS handshake failed on "
                  f"{self.server_address[1]}: {e}", file=sys.stderr, flush=True)
            if Handler.log_file:
                with Handler.log_lock, open(Handler.log_file, "a") as f:
                    f.write(json.dumps(entry) + "\n")
            return
        with Counters.lock:
            Counters.hs -= 1
        self.RequestHandlerClass(conn, client_address, self)

    def handle_error(self, request, client_address):
        pass   # a client that left mid-request is not news


def tls_server(bind, spec):
    port, cert, key, *options = spec.split(",")
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(cert, key)
    if "tls1.2" in options:
        ctx.maximum_version = ssl.TLSVersion.TLSv1_2
    if "tls1.3" in options:
        ctx.minimum_version = ssl.TLSVersion.TLSv1_3
    server = TLSServer((bind, int(port)), Handler)
    server.context = ctx
    server.chunked = "chunked" in options
    for option in options:
        if option.startswith("hsdelay="):
            server.hsdelay = int(option[8:]) / 1000.0
    server.request_queue_size = 64
    server.daemon_threads = True
    return server


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--dir", default=".", help="directory to serve")
    ap.add_argument("--port", type=int, default=8000)
    ap.add_argument("--bind", default="0.0.0.0")
    ap.add_argument("--log", help="also append JSON lines to this file")
    ap.add_argument("--rate", type=float, default=0.0,
                    help="limit each transfer to this many MB/s")
    ap.add_argument("--tls", action="append", default=[],
                    metavar="PORT,CERT,KEY[,OPTION...]",
                    help="also serve over TLS on this port (repeatable); "
                         "options: tls1.2, tls1.3, chunked")
    ap.add_argument("--arrivals",
                    help="append a JSON line per request to this file as "
                         "soon as its head is read")
    args = ap.parse_args()

    Handler.root = os.path.abspath(args.dir)
    Handler.log_file = args.log
    Handler.arrivals_file = args.arrivals
    Handler.rate = args.rate
    Handler.plain_port = args.port
    ThreadingHTTPServer.request_queue_size = 64
    server = ThreadingHTTPServer((args.bind, args.port), Handler)
    server.daemon_threads = True
    for spec in args.tls:
        threading.Thread(target=tls_server(args.bind, spec).serve_forever,
                         daemon=True).start()
    print(f"serving {Handler.root} on {args.bind}:{args.port}",
          file=sys.stderr, flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
