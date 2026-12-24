#!/usr/bin/env python3
"""Tests of links behind a hoster's check (src/captcha.c) on the desktop
build.

A small server here is the hoster: its API, its links (each redirects to the
storage) and a storage that can be too busy. The simulated browser is a folder
(see platform_host.c): "page" is the open page, "memory" what the browser's
network process holds. The tests play the user: they write the hoster's answer
into that memory once blep opened the page.

    python3 tests/test_captcha.py ./blep-host
"""

import http.server
import json
import os
import random
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import urllib.parse

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from test_host import free_port, request, wait_port  # noqa: E402

PKG = b"\x7fCNT" + os.urandom(3 * 1024 * 1024 + 77)


class Hoster:
    """Files by page id: (name, content). A link /d/<link id>/<name> leads
    to /store/<page id>."""

    def __init__(self):
        self.files = {}
        self.busy = {}        # page id -> how many requests still get a 503
        self.nosize = set()   # page ids whose size the storage does not tell
        self.pad = 0          # so many bytes more in the site's answers
        self.fails = {}       # page id -> statuses of its next answers; 0: cut
        self.gone = set()     # links that answer 404
        self.slow = set()     # page ids sent at about 1 MB/s
        self.asked = []       # (method, path)
        hoster = self

        class Handler(http.server.BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, *args):
                pass

            def answer(self, status, body=b"", **headers):
                self.send_response(status)
                for k, v in headers.items():
                    self.send_header(k.replace("_", "-"), v)
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                if self.command != "HEAD":
                    self.wfile.write(body)

            def do_POST(self):
                form = self.rfile.read(int(self.headers["Content-Length"])).decode()
                hoster.asked.append(("POST", self.path))
                fid = urllib.parse.parse_qs(form).get("hash", [""])[0]
                if self.path != "/api/check-file":
                    return self.answer(404)
                if fid not in hoster.files:
                    return self.answer(200, json.dumps([{"exist": False}]).encode())
                name, data = hoster.files[fid][:2]
                size = hoster.files[fid][2] if len(hoster.files[fid]) > 2 else len(data)
                self.answer(200, json.dumps([{"exist": True, "hash": fid, "name": name,
                                              "pad": "x" * hoster.pad, "size": size}]).encode())

            def do_GET(self):
                hoster.asked.append(("GET", self.path))
                parts = self.path.split("/")
                if parts[1] == "d":
                    if parts[2] in hoster.gone:
                        return self.answer(404)
                    return self.answer(302, Location=f"/store/{parts[2][4:]}")
                if parts[1] != "store":
                    return self.answer(404)
                if hoster.fails.get(parts[2]):
                    status = hoster.fails[parts[2]].pop(0)
                    if status:
                        return self.answer(status, b"error")
                    self.close_connection = True
                    return None
                if hoster.busy.get(parts[2], 0) > 0:
                    hoster.busy[parts[2]] -= 1
                    return self.answer(503, b"SlowDown")
                data = hoster.files[parts[2]][1]
                m = re.match(r"bytes=(\d+)-(\d*)$", self.headers.get("Range", ""))
                if not m:
                    return self.answer(200, data, Accept_Ranges="bytes")
                if parts[2] in hoster.nosize:
                    return self.answer(206, data[:4], Content_Range="bytes 0-3/*")
                first = int(m[1])
                last = min(int(m[2] or len(data)), len(data) - 1)
                head = dict(Accept_Ranges="bytes", ETag='"1"',
                            Content_Range=f"bytes {first}-{last}/{len(data)}")
                if parts[2] not in hoster.slow or last - first < 100000:
                    return self.answer(206, data[first:last + 1], **head)
                self.send_response(206)
                for k, v in dict(head, Content_Length=str(last - first + 1)).items():
                    self.send_header(k.replace("_", "-"), v)
                self.end_headers()
                try:
                    for at in range(first, last + 1, 50000):
                        self.wfile.write(data[at:min(at + 50000, last + 1)])
                        time.sleep(0.05)
                except OSError:
                    hoster.asked.append(("CUT", self.path))
                    self.close_connection = True

        self.server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.server.daemon_threads = True
        self.site = f"http://127.0.0.1:{self.server.server_address[1]}"
        threading.Thread(target=self.server.serve_forever, daemon=True).start()

    def add(self, name, data=PKG, size=None):
        fid = "".join(random.choices("ABCDEFGHJKabcdefghjk23456789", k=10))
        self.files[fid] = (name, data) if size is None else (name, data, size)
        return fid

    def page(self, fid):
        return f"{self.site}/f/{fid}"

    def link(self, fid, name=None):
        return f"{self.site}/d/Lnk0{fid}/" + urllib.parse.quote(name or self.files[fid][0])


class Console:
    def __init__(self, binary, hoster, **env):
        self.tmp = tempfile.mkdtemp(prefix="blep-captcha-")
        self.dir = os.path.join(self.tmp, "browser")
        self.log = os.path.join(self.tmp, "blep.log")
        os.mkdir(self.dir)
        full = dict(os.environ, TMPDIR=self.tmp, BLEP_BROWSER_PAGE=self.dir,
                    BLEP_CAPTCHA_SITE=hoster.site)
        full.update(env)
        self.set_memory(b"\0" * 1000)
        for attempt in range(3):
            self.port = free_port()
            with open(self.log, "ab") as out:
                self.proc = subprocess.Popen([os.path.abspath(binary), str(self.port)], stdout=out,
                                             stderr=subprocess.STDOUT, env=full)
            try:
                wait_port(self.port, proc=self.proc, log=self.log)
                return
            except RuntimeError as e:
                self.proc.kill()
                # Another program can take the free port first. blep says nothing before it has
                # the port. Only that is tried again.
                if attempt == 2 or "log: ''" not in str(e) and "used by another program" not in str(e):
                    raise

    def path(self, name):
        return os.path.join(self.dir, name)

    def set_memory(self, data):
        with open(self.path("memory.new"), "wb") as f:
            f.write(data)
        os.rename(self.path("memory.new"), self.path("memory"))

    def pass_check(self, link, at=30000):
        """The page's answer lands somewhere in the browser's memory."""
        answer = json.dumps({"link": link}).replace("/", "\\/").encode()
        self.set_memory(b"\xa5" * at + answer + b"\0" * 5000)

    def open_page(self):
        try:
            with open(self.path("page")) as f:
                return f.read().strip()
        except FileNotFoundError:
            return None

    def close_page(self):
        os.unlink(self.path("page"))

    def install(self, link, **more):
        status, _, body = request(self, "POST", "/api/install",
                                  json.dumps(dict(url=link, **more)),
                                  {"Content-Type": "application/json"})
        return status, json.loads(body)

    def cancel(self, jid):
        status, _, body = request(self, "POST", "/api/cancel", json.dumps({"id": jid}),
                                  {"Content-Type": "application/json"})
        return status, json.loads(body)

    def job(self, jid):
        return json.loads(request(self, "GET", f"/api/jobs/{jid}")[2])

    def wait(self, what, timeout=20):
        end = time.time() + timeout
        while time.time() < end:
            if (got := what()):
                return got
            time.sleep(0.05)
        raise AssertionError("not in time\n" + self.text()[-3000:])

    def text(self):
        with open(self.log, errors="replace") as f:
            return f.read()

    def close(self):
        self.proc.terminate()
        try:
            self.proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            self.proc.kill()
        shutil.rmtree(self.tmp, ignore_errors=True)


def finished(c, jid):
    return lambda: (j := c.job(jid))["state"] in ("done", "failed", "handed") and j


def test_page_check_install_close(h, c):
    """The whole way: page opens, the link appears, the page closes, the
    package installs."""
    fid = h.add("Homebrew [v1.0] (EU).pkg")
    status, res = c.install(h.page(fid))
    assert status == 200 and res["ok"], res
    assert res["results"][0]["size"] == len(PKG), res
    jid = res["ids"][0]
    c.wait(lambda: c.open_page() == h.page(fid))
    job = c.wait(lambda: (j := c.job(jid))["message"] and j)
    assert job["state"] == "captcha" and "check" in job["message"], job
    assert job["name"] == "Homebrew [v1.0] (EU).pkg" and job["url"] == h.page(fid), job
    time.sleep(1.5)
    assert c.job(jid)["state"] == "captcha"
    c.pass_check(h.link(fid))
    c.wait(lambda: c.open_page() is None, 5)
    job = c.wait(finished(c, jid))
    assert job["state"] == "done" and job["total"] == len(PKG), job
    assert job["url"] == h.page(fid) and "debrid" not in job, job
    assert c.text().count("browser opens") == 1


def test_link_the_browser_already_has(h, c):
    """The hoster gives the same link again: nothing opens, nothing closes."""
    fid = h.add("again.pkg")
    c.pass_check(h.link(fid))
    jid = c.install(h.page(fid))[1]["ids"][0]
    assert c.wait(finished(c, jid))["state"] == "done"
    assert "browser opens" not in c.text() and "browser closes" not in c.text()


def test_old_link_that_is_dead(h, c):
    """A link left in memory that no longer works does not count."""
    fid = h.add("old.pkg")
    old = h.link(fid).replace("Lnk0", "Old0")
    h.gone.add("Old0" + fid)
    c.pass_check(old)
    jid = c.install(h.page(fid))[1]["ids"][0]
    c.wait(lambda: c.open_page() == h.page(fid))
    time.sleep(1.5)
    assert c.job(jid)["state"] == "captcha"
    c.pass_check(h.link(fid))
    assert c.wait(finished(c, jid))["state"] == "done"


def test_other_files_links_are_left_alone(h, c):
    """Another name is not even tried; the same name with another size is
    refused."""
    other = h.add("other.pkg")
    twin = h.add("mine.pkg", PKG[:-1000])
    fid = h.add("mine.pkg")
    c.set_memory(b"x" * 100 + h.link(other).encode() + b"\0" + h.link(twin).encode() + b"\0" * 99)
    jid = c.install(h.page(fid))[1]["ids"][0]
    c.wait(lambda: c.open_page() == h.page(fid))
    time.sleep(1.5)
    assert c.job(jid)["state"] == "captcha", c.job(jid)
    assert ("GET", f"/d/Lnk0{other}/other.pkg") not in h.asked
    c.pass_check(h.link(fid))
    assert c.wait(finished(c, jid))["state"] == "done"


def test_link_across_two_pieces_and_with_a_tail(h, c):
    """The link stands on the seam of two pieces of memory, and other bytes
    follow it without a gap."""
    fid = h.add("seam.pkg")
    jid = c.install(h.page(fid))[1]["ids"][0]
    c.wait(lambda: c.open_page())
    link = h.link(fid).encode()
    c.set_memory(b"z" * (16 * 1024 - 20) + link + b"0JUXCNMaGJeOT05P" + b"\0" * 20000)
    assert c.wait(finished(c, jid))["state"] == "done"


def test_busy_storage(h, c):
    """The storage answers 503 to most requests: blep asks again, for the
    check, the probe and the installer's requests alike."""
    fid = h.add("busy.pkg")
    c.pass_check(h.link(fid))
    h.busy[fid] = 3
    jid = c.install(h.page(fid))[1]["ids"][0]
    c.wait(lambda: h.busy[fid] == 0)
    h.busy[fid] = 3
    c.wait(lambda: h.busy[fid] == 0)
    assert c.wait(finished(c, jid), 40)["state"] == "done"


def test_storage_busy_for_long(h, c):
    """The link is there but its server is busy for longer: the page closes,
    the job says that it has the link, and blep goes on without a page."""
    fid = h.add("long.pkg")
    jid = c.install(h.page(fid))[1]["ids"][0]
    c.wait(lambda: c.open_page() == h.page(fid))
    h.busy[fid] = 10 ** 6
    c.pass_check(h.link(fid))
    job = c.wait(lambda: (j := c.job(jid))["state"] != "captcha" and j)
    assert job["state"] == "waiting" and "busy" in job["message"], job
    assert c.open_page() is None
    c.set_memory(b"\0" * 100)
    again = c.install(h.page(fid))[1]
    assert again["ids"] == [jid] and again["results"][0]["duplicate"], again
    time.sleep(1.5)
    assert c.open_page() is None and c.job(jid)["state"] == "waiting"
    h.busy[fid] = 0
    assert c.wait(finished(c, jid), 30)["state"] == "done"
    assert c.text().count("browser opens") == 1


def test_busy_job_holds_up_no_other(h, c):
    """While one job waits for its server, the page of the next one opens and
    its package installs."""
    slow, quick = h.add("slow.pkg"), h.add("quick.pkg")
    h.busy[slow] = 10 ** 6
    first = c.install(h.page(slow))[1]["ids"][0]
    c.wait(lambda: c.open_page() == h.page(slow))
    second = c.install(h.page(quick))[1]["ids"][0]
    c.pass_check(h.link(slow))
    c.wait(lambda: c.open_page() == h.page(quick))
    c.pass_check(h.link(quick))
    assert c.wait(finished(c, second), 30)["state"] == "done"
    assert c.job(first)["state"] == "waiting"
    h.busy[slow] = 0
    assert c.wait(finished(c, first), 40)["state"] == "done"


def test_link_known_after_the_job(h, c):
    """The same page sent again after its job ended: no check, also when the
    browser has forgotten the link."""
    fid = h.add("twice.pkg")
    jid = c.install(h.page(fid))[1]["ids"][0]
    c.wait(lambda: c.open_page())
    c.pass_check(h.link(fid))
    assert c.wait(finished(c, jid))["state"] == "done"
    c.set_memory(b"\0" * 100)
    jid = c.install(h.page(fid))[1]["ids"][0]
    assert c.wait(finished(c, jid))["state"] == "done"
    assert c.text().count("browser opens") == 1
    h.gone.add("Lnk0" + fid)
    jid = c.install(h.page(fid))[1]["ids"][0]
    c.wait(lambda: c.open_page() == h.page(fid))
    assert c.job(jid)["state"] == "captcha"


def test_link_dies_while_its_server_is_busy(h, c):
    """Only then is the user asked again."""
    fid = h.add("dies.pkg")
    c.pass_check(h.link(fid))
    h.busy[fid] = 10 ** 6
    jid = c.install(h.page(fid))[1]["ids"][0]
    c.wait(lambda: c.job(jid)["state"] == "waiting")
    assert c.open_page() is None
    h.gone.add("Lnk0" + fid)
    c.wait(lambda: c.open_page() == h.page(fid), 30)
    assert c.job(jid)["state"] == "captcha"
    h.busy[fid] = 0
    h.gone.clear()
    assert c.wait(finished(c, jid), 30)["state"] == "done"


def test_busy_server_for_a_plain_link(h, c):
    """The same for a link without a check, whose server is busy at first."""
    fid = h.add("plain.pkg")
    h.busy[fid] = 4
    status, res = c.install(f"{h.site}/store/{fid}")
    assert status == 200 and res["ok"], res
    assert c.wait(finished(c, res["ids"][0]))["state"] == "done"


def looks(c):
    return int(re.findall(r"looked (\d+) time", c.text())[-1])


def test_a_quiet_browser_is_left_alone(h, c):
    """Its memory is read again only after its process has run."""
    fid = h.add("quiet.pkg")
    c.set_memory(b"nothing here")
    jid = c.install(h.page(fid))[1]["ids"][0]
    c.wait(lambda: c.open_page())
    time.sleep(6)
    c.pass_check(h.link(fid))
    assert c.wait(finished(c, jid))["state"] == "done"
    assert looks(c) == 2, c.text()


def test_link_that_came_unnoticed(h, c):
    """Without a sign of it the browser is read every ten seconds."""
    fid = h.add("unnoticed.pkg")
    c.set_memory(b"nothing here")
    before = os.stat(c.path("memory"))
    jid = c.install(h.page(fid))[1]["ids"][0]
    c.wait(lambda: c.open_page())
    answer = json.dumps({"link": h.link(fid)}).encode()
    with open(c.path("memory.new"), "wb") as f:
        f.write(answer)
    os.utime(c.path("memory.new"), ns=(before.st_atime_ns, before.st_mtime_ns))
    os.rename(c.path("memory.new"), c.path("memory"))
    time.sleep(4)
    assert c.job(jid)["state"] == "captcha"
    assert c.wait(finished(c, jid), 20)["state"] == "done"


def waiting(h, c, name):
    """A job that has its link, whose server is busy and whose link has left
    the browser."""
    fid = h.add(name)
    jid = c.install(h.page(fid))[1]["ids"][0]
    c.wait(lambda: c.open_page() == h.page(fid))
    h.busy[fid] = 10 ** 6
    c.pass_check(h.link(fid))
    c.wait(lambda: c.job(jid)["state"] == "waiting")
    c.wait(lambda: c.open_page() is None)
    c.set_memory(b"nothing")
    return fid, jid


def test_errors_while_waiting_ask_nobody(h, c):
    """Whatever the server says once or twice, the user passed the check."""
    fid, jid = waiting(h, c, "errors.pkg")
    h.busy[fid] = 0
    h.fails[fid] = [502, 0, 500, 404, 403]
    seen = set()

    def over():
        seen.add(c.job(jid)["state"])
        return finished(c, jid)()
    job = c.wait(over, 90)
    assert job["state"] == "done" and not h.fails[fid], job
    assert "captcha" not in seen and c.text().count("browser opens") == 1, seen


def test_errors_at_the_first_try_ask_nobody(h, c):
    """Also for a link known from before, and one that just came."""
    for status in (502, 0, 404):
        fid = h.add(f"first{status}.pkg")
        h.fails[fid] = [status]
        jid = c.install(h.page(fid))[1]["ids"][0]
        c.wait(lambda: c.open_page() == h.page(fid))
        opened = c.text().count("browser opens")
        c.pass_check(h.link(fid))
        assert c.wait(finished(c, jid), 40)["state"] == "done"
        c.set_memory(b"nothing")
        h.fails[fid] = [status, status]
        jid = c.install(h.page(fid))[1]["ids"][0]
        assert c.wait(finished(c, jid), 40)["state"] == "done"
        assert c.text().count("browser opens") == opened


def test_lost_link_while_waiting(h, c):
    """Of no use three times in a row: only then the page opens again."""
    fid, jid = waiting(h, c, "lost.pkg")
    h.gone.add("Lnk0" + fid)
    c.wait(lambda: c.open_page() == h.page(fid), 60)
    assert c.job(jid)["state"] == "captcha"
    h.busy[fid] = 0
    h.gone.clear()
    c.pass_check(h.link(fid))
    assert c.wait(finished(c, jid))["state"] == "done"


def test_dead_links_do_not_hide_the_real_one(h, c):
    fid = h.add("full.pkg")
    dead = [h.link(fid).replace("Lnk0", f"Ol{n:02}") for n in range(20)]
    h.gone.update(f"Ol{n:02}" + fid for n in range(20))
    c.set_memory("\0".join(dead).encode())
    jid = c.install(h.page(fid))[1]["ids"][0]
    c.wait(lambda: c.open_page() == h.page(fid))
    c.set_memory("\0".join(dead + [h.link(fid)]).encode() + b"\0" * 9)
    assert c.wait(finished(c, jid), 30)["state"] == "done"


def test_another_page_with_the_same_file_name(h, c):
    """Its link is still in the browser. While its server is busy nobody can
    tell the two apart; when it turns out to be another file, the page opens
    and the link stays good for its own page."""
    a, b = h.add("update.pkg"), h.add("update.pkg", PKG + b"more")
    c.set_memory(h.link(a).encode() + b"\0")
    h.busy[a] = 10 ** 6
    jid = c.install(h.page(b))[1]["ids"][0]
    c.wait(lambda: c.job(jid)["state"] == "waiting")
    h.busy[a] = 0
    c.wait(lambda: c.open_page() == h.page(b), 60)
    c.pass_check(h.link(b))
    assert c.wait(finished(c, jid))["done"] == len(PKG) + 4
    # not a package, and not surely this page's: no reason to give up
    x, y = h.add("same.pkg", b"PK\3\4" + PKG[4:]), h.add("same.pkg")
    c.set_memory(h.link(x).encode() + b"\0")
    jid = c.install(h.page(y))[1]["ids"][0]
    c.wait(lambda: c.open_page() == h.page(y))
    c.pass_check(h.link(y))
    assert c.wait(finished(c, jid))["state"] == "done"


def test_a_file_of_unknown_size_is_not_taken(h, c):
    fid = h.add("nosize.pkg")
    h.nosize.add(fid)
    jid = c.install(h.page(fid))[1]["ids"][0]
    c.wait(lambda: c.open_page())
    c.pass_check(h.link(fid))
    c.wait(lambda: "how large" in c.job(jid)["message"])
    assert c.job(jid)["state"] == "captcha"


def test_the_sites_answer_is_not_cut(h, c):
    h.pad = 5000
    status, res = c.install(h.page(h.add("long.pkg")))
    assert status == 400 and "too long" in res["error"], res


def test_two_pages_sent_again(h, c):
    """The page on the TV opens again, also when others are sent with it."""
    one, two = h.add("one.pkg"), h.add("two.pkg")
    c.install(h.page(one))
    c.install(h.page(two))
    c.wait(lambda: c.open_page() == h.page(one))
    c.close_page()
    c.install(h.page(one))
    c.install(h.page(two))
    c.wait(lambda: c.open_page() == h.page(one), 5)


def test_link_to_another_file_says_so(h, c):
    fid = h.add("other.pkg", size=len(PKG) + 5)
    jid = c.install(h.page(fid))[1]["ids"][0]
    c.wait(lambda: c.open_page())
    c.pass_check(h.link(fid))
    c.wait(lambda: "another file" in c.job(jid)["message"], 10)
    assert c.job(jid)["state"] == "captcha"


def test_file_that_is_no_package(h, c):
    """The right file, but nothing the console can install: no waiting."""
    fid = h.add("fake.pkg", b"PK\3\4" + PKG)
    jid = c.install(h.page(fid))[1]["ids"][0]
    c.wait(lambda: c.open_page())
    c.pass_check(h.link(fid))
    job = c.wait(finished(c, jid), 10)
    assert job["state"] == "failed" and "not a PKG" in job["message"], job
    c.wait(lambda: c.open_page() is None, 5)


def test_next_job_cancelled_while_its_page_would_open(h, c):
    """The first job leaves its page to the second, which is cancelled while
    blep still asks a busy server for a third (3 s): the page is closed all
    the same."""
    waiting(h, c, "slow.pkg")
    one, two = h.add("one.pkg"), h.add("two.pkg")
    first = c.install(h.page(one))[1]["ids"][0]
    second = c.install(h.page(two))[1]["ids"][0]
    c.wait(lambda: c.open_page() == h.page(one))
    c.wait(lambda: "again in 10 s" in c.text(), 30)
    time.sleep(9.8)
    c.pass_check(h.link(one))
    c.wait(lambda: c.text().count("the link came") == 2, 5)
    time.sleep(0.3)
    assert c.cancel(second)[0] == 200
    assert c.wait(finished(c, first))["state"] == "done"
    c.wait(lambda: c.open_page() is None, 8)


def test_cancelled_before_the_page_is_up(h, binary):
    """The console's browser takes 1.5 s to show a page."""
    c = Console(binary, h, BLEP_BROWSER_SLOW_MS="1500")
    try:
        for after in (0.1, 1.0, 1.6):
            opened = c.text().count("browser opens")
            jid = c.install(h.page(h.add("early.pkg")))[1]["ids"][0]
            c.wait(lambda: c.text().count("browser opens") > opened)
            time.sleep(after)
            assert c.cancel(jid)[0] == 200
            time.sleep(4)
            assert c.open_page() is None, after
    finally:
        c.close()


def test_page_closed_right_after_the_check(h, c):
    """The link is still in the browser: nothing to pass again."""
    fid = h.add("hasty.pkg")
    jid = c.install(h.page(fid))[1]["ids"][0]
    c.wait(lambda: c.open_page())
    c.close_page()
    c.pass_check(h.link(fid))
    assert c.wait(finished(c, jid), 8)["state"] == "done"
    assert c.text().count("browser opens") == 1


def test_the_users_own_page_stays(h, c):
    """blep's page gave a link that did not work yet; the user closed it and
    opened another. When the link works, that page is not blep's to close."""
    fid = h.add("later.pkg")
    h.gone.add("Lnk0" + fid)
    jid = c.install(h.page(fid))[1]["ids"][0]
    c.wait(lambda: c.open_page())
    c.pass_check(h.link(fid))
    c.wait(lambda: "but" in c.job(jid)["message"])
    c.close_page()
    c.wait(lambda: "closed" in c.job(jid)["message"], 15)
    with open(c.path("page"), "w") as f:
        f.write("https://example.org/")
    h.gone.clear()
    assert c.wait(finished(c, jid), 40)["state"] == "done"
    time.sleep(1)
    assert c.open_page() == "https://example.org/"


def test_nobody_passes_the_check(h, binary):
    c = Console(binary, h, BLEP_CAPTCHA_PASS_MS="3000")
    try:
        jid = c.install(h.page(h.add("late.pkg")))[1]["ids"][0]
        c.wait(lambda: c.open_page())
        assert "not passed" in c.wait(finished(c, jid), 15)["message"]
        c.wait(lambda: c.open_page() is None, 5)
    finally:
        c.close()


def test_page_closed_and_opened_again(h, c):
    fid = h.add("closed.pkg")
    jid = c.install(h.page(fid))[1]["ids"][0]
    c.wait(lambda: c.open_page())
    c.close_page()
    c.wait(lambda: "closed" in c.job(jid)["message"], 15)
    assert c.job(jid)["state"] == "captcha"
    res = c.install(h.page(fid))[1]
    assert res["ids"] == [jid] and res["results"][0]["duplicate"], res
    c.wait(lambda: c.open_page() == h.page(fid), 5)
    c.pass_check(h.link(fid))
    assert c.wait(finished(c, jid))["state"] == "done"


def test_closed_page_lets_the_next_one_go_on(h, c):
    """Not at once: its link can still come, and it can be opened again."""
    one, two = h.add("unwanted.pkg"), h.add("wanted.pkg")
    first = c.install(h.page(one))[1]["ids"][0]
    second = c.install(h.page(two))[1]["ids"][0]
    c.wait(lambda: c.open_page() == h.page(one))
    c.close_page()
    start = time.time()
    job = c.wait(finished(c, first), 45)
    assert job["state"] == "failed" and "closed" in job["message"], job
    assert 25 < time.time() - start < 35, time.time() - start
    c.wait(lambda: c.open_page() == h.page(two), 5)
    c.pass_check(h.link(two))
    assert c.wait(finished(c, second))["state"] == "done"
    again = c.install(h.page(one))[1]
    assert again["ids"][0] not in (first, second), again
    c.wait(lambda: c.open_page() == h.page(one), 5)
    c.pass_check(h.link(one))
    assert c.wait(finished(c, again["ids"][0]))["state"] == "done"


def test_two_in_a_row(h, c):
    """The second page follows the first one: the browser closes once."""
    one, two = h.add("one.pkg"), h.add("two.pkg")
    first = c.install(h.page(one))[1]["ids"][0]
    second = c.install(h.page(two))[1]["ids"][0]
    c.wait(lambda: c.open_page() == h.page(one))
    c.pass_check(h.link(one))
    c.wait(lambda: c.open_page() == h.page(two))
    assert "browser closes" not in c.text()
    c.pass_check(h.link(two))
    assert c.wait(finished(c, first))["state"] == "done"
    assert c.wait(finished(c, second))["state"] == "done"
    c.wait(lambda: c.open_page() is None)
    assert c.text().count("browser closes") == 1


def test_refusals(h, c):
    rar = h.add("game.part01.rar")
    huge = h.add("huge.pkg", size=1 << 50)
    status, res = c.install(h.page(rar))
    assert status != 200 and res["code"] == "not_package", (status, res)
    status, res = c.install(h.page("doesnotexist"))
    assert res["code"] == "http_status" and res["status"] == 404, res
    status, res = c.install(h.page(huge))
    assert res["code"] == "no_space" and res["needed"] > res["free"], res
    assert c.open_page() is None
    assert json.loads(request(c, "GET", "/api/jobs")[2])["jobs"] == []


def test_no_browser(h, binary):
    fid = h.add("nobrowser.pkg")
    c = Console(binary, h, BLEP_BROWSER_PAGE="/nonexistent")
    try:
        jid = c.install(h.page(fid))[1]["ids"][0]
        job = c.wait(finished(c, jid))
        assert job["state"] == "failed" and "browser" in job["message"], job
    finally:
        c.close()


def cancelled(job):
    return (job["state"], job["message"], job.get("cancelled")) == ("failed", "cancelled", True)


def test_cancel_at_the_check(h, c):
    """The page closes, and the link that comes later is not used."""
    fid = h.add("nocheck.pkg")
    jid = c.install(h.page(fid))[1]["ids"][0]
    c.wait(lambda: c.open_page())
    assert c.cancel(jid) == (200, {"ok": True})
    assert cancelled(c.job(jid)), c.job(jid)
    c.wait(lambda: c.open_page() is None, 5)
    c.pass_check(h.link(fid))
    time.sleep(1.5)
    assert cancelled(c.job(jid)) and "installer" not in c.text(), c.text()
    jid = c.install(h.page(fid))[1]["ids"][0]       # and it can be sent again
    assert c.wait(finished(c, jid))["state"] == "done"


def test_cancel_while_the_server_is_busy(h, c):
    fid = h.add("nowait.pkg")
    c.pass_check(h.link(fid))
    h.busy[fid] = 10 ** 6
    jid = c.install(h.page(fid))[1]["ids"][0]
    c.wait(lambda: c.job(jid)["state"] == "waiting")
    assert c.cancel(jid)[0] == 200 and cancelled(c.job(jid))
    h.busy[fid] = 0
    asked = len(h.asked)
    time.sleep(6)
    assert cancelled(c.job(jid)) and len(h.asked) == asked, h.asked[asked:]


def test_cancel_one_of_two(h, c):
    """The next page takes over."""
    one, two = h.add("one.pkg"), h.add("two.pkg")
    first = c.install(h.page(one))[1]["ids"][0]
    second = c.install(h.page(two))[1]["ids"][0]
    c.wait(lambda: c.open_page() == h.page(one))
    assert c.cancel(first)[0] == 200
    c.wait(lambda: c.open_page() == h.page(two), 5)
    c.pass_check(h.link(two))
    assert c.wait(finished(c, second))["state"] == "done" and cancelled(c.job(first))


def test_cancel_a_download(h, c):
    """The console's installer lets go of it and asks for no more of it, and
    nobody is told that an install failed."""
    fid = h.add("nodownload.pkg")
    h.slow.add(fid)
    jid = c.install(f"{h.site}/store/{fid}")[1]["ids"][0]
    c.wait(lambda: 0 < c.job(jid)["done"] < len(PKG) // 2)
    assert c.cancel(jid) == (200, {"ok": True}), c.text()[-2000:]
    assert cancelled(c.job(jid)), c.job(jid)
    time.sleep(2.5)
    assert cancelled(c.job(jid)), c.job(jid)
    assert "sim: cancelled" in c.text() and "install failed" not in c.text()


def test_cancel_refused(h, binary):
    """The installer does not let go: the job goes on and the answer says
    where to cancel it."""
    fid = h.add("stays.pkg")
    h.slow.add(fid)
    c = Console(binary, h, BLEP_SIM_NO_CANCEL="1")
    try:
        jid = c.install(f"{h.site}/store/{fid}")[1]["ids"][0]
        c.wait(lambda: 0 < c.job(jid)["done"] < len(PKG) // 2)
        status, res = c.cancel(jid)
        assert status == 409 and res["code"] == "installer" and "Downloads" in res["error"], res
        job = c.wait(finished(c, jid))
        assert job["state"] == "done" and "cancelled" not in job, job
    finally:
        c.close()


def test_cancel_one_of_two_links_to_a_package(h, binary):
    """The console has one install for both, so both are over."""
    c = Console(binary, h, BLEP_SIM_SAME_ID="1")
    try:
        ids = []
        for name in ("a.pkg", "b.pkg"):
            fid = h.add(name)
            h.slow.add(fid)
            ids.append(c.install(f"{h.site}/store/{fid}")[1]["ids"][0])
        c.wait(lambda: all(c.job(i)["content_id"] and c.job(i)["done"] for i in ids))
        assert c.cancel(ids[1]) == (200, {"ok": True})
        assert all(cancelled(c.job(i)) for i in ids), [c.job(i) for i in ids]
    finally:
        c.close()


def test_cancel_nothing(h, c):
    assert c.cancel(77)[0] == 404
    fid = h.add("over.pkg")
    jid = c.install(f"{h.site}/store/{fid}")[1]["ids"][0]
    c.wait(finished(c, jid))
    assert c.cancel(jid)[0] == 404 and c.job(jid)["state"] == "done"
    for body in ("", "{}", '{"id": "1"}', '{"id": -1}', '{"id": 99999999999}'):
        assert request(c, "POST", "/api/cancel", body)[0] == 400, body
    assert request(c, "GET", "/api/cancel")[0] == 405


def test_features_are_named(h, c):
    features = json.loads(request(c, "GET", "/api")[2])["features"]
    assert "captcha" in features and "cancel" in features


def main():
    binary = sys.argv[1]
    failed = ran = 0
    for name, fn in list(globals().items()):
        if not name.startswith("test_") or (len(sys.argv) > 2 and sys.argv[2] not in name):
            continue
        h = Hoster()
        ran += 1
        c = None
        try:
            if "binary" in fn.__code__.co_varnames[:fn.__code__.co_argcount]:
                fn(h, binary)
            else:
                c = Console(binary, h)
                fn(h, c)
            print("ok  ", name)
        except Exception as e:  # noqa: BLE001
            failed += 1
            print("FAIL", name, type(e).__name__, e)
        finally:
            if c:
                c.close()
            h.server.shutdown()
    print(f"{ran - failed}/{ran} passed")
    sys.exit(1 if failed or not ran else 0)


if __name__ == "__main__":
    main()
