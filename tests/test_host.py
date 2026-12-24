#!/usr/bin/env python3
"""Protocol tests for blep, run against the desktop build (make test).

The desktop build simulates the console's downloader: it reads each
package in 16 MiB Range requests, like the console does. A local
tools/testserver.py serves the packages.

    python3 tests/test_host.py ./blep-host
"""

import http.client
import itertools
import json
import urllib.parse
import os
import re
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PKG_SIZE = 20 * 1024 * 1024 + 12345   # two 16 MiB chunks, uneven end


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def wait_port(port, timeout=5.0, proc=None, log=None):
    """proc and log: who should listen, to say why it does not."""
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=0.5):
                return
        except OSError:
            time.sleep(0.05)
    said = ""
    if log:
        with open(log, errors="replace") as f:
            said = f", exit code {proc.poll()}, log: {f.read()[-1500:]!r}"
    raise RuntimeError(f"nothing listening on {port}{said}")


class Env:
    def __init__(self, binary):
        self.binary = os.path.abspath(binary)
        self.tmp = tempfile.mkdtemp(prefix="blep-test-")
        self.pkg_dir = os.path.join(self.tmp, "pkgs")
        os.mkdir(self.pkg_dir)
        # Packages start with the PS4 magic, so blep's check accepts them.
        with open(os.path.join(self.pkg_dir, "game.pkg"), "wb") as f:
            f.write(b"\x7fCNT" + os.urandom(PKG_SIZE - 4))
        with open(os.path.join(self.pkg_dir, "My Game (EU).pkg"), "wb") as f:
            f.write(b"\x7fCNT" + os.urandom(1024 * 1024 - 4))
        with open(os.path.join(self.pkg_dir, "a+b.pkg"), "wb") as f:
            f.write(b"\x7fCNT" + os.urandom(1024 * 1024 - 4))
        with open(os.path.join(self.pkg_dir, "page.html"), "wb") as f:
            f.write(b"<!DOCTYPE html><title>Download</title>" * 100)
        self.log = os.path.join(self.tmp, "requests.jsonl")
        self.files_port = free_port()
        self.port = free_port()
        self.procs = []
        self.counter = itertools.count(1)
        self.files = self.spawn(
            [sys.executable, "-I", os.path.join(ROOT, "tools", "testserver.py"),
             "--dir", self.pkg_dir, "--port", str(self.files_port),
             "--bind", "127.0.0.1", "--log", self.log], "files")
        wait_port(self.files_port)
        self.blep = self.spawn([self.binary, str(self.port)], "blep")
        wait_port(self.port, proc=self.blep, log=os.path.join(self.tmp, "blep.log"))

    def spawn(self, argv, name, extra_env=None):
        out = open(os.path.join(self.tmp, f"{name}.log"), "ab")
        # Its own state directory (pid files, the debrid token), and the
        # test server as the debrid service.
        env = dict(os.environ, TMPDIR=self.tmp,
                   BLEP_DEBRID_API=f"http://127.0.0.1:{self.files_port}/rd/rest/1.0",
                   BLEP_TEST_HOSTS="hoster.test=127.0.0.1")
        env.update(extra_env or {})
        p = subprocess.Popen(argv, stdout=out, stderr=subprocess.STDOUT,
                             env=env)
        self.procs.append(p)
        return p

    def url(self, kind, name="game.pkg"):
        # A unique fragment keeps links distinct: blep answers a link that
        # is still in progress with the job that already has it. (A query
        # would send the link through the relay.)
        n = next(self.counter)
        return f"http://127.0.0.1:{self.files_port}/{kind}/{name}#n={n}"

    def requests(self):
        if not os.path.exists(self.log):
            return []
        with open(self.log) as f:
            return [json.loads(line) for line in f]

    def close(self):
        for p in self.procs:
            if p.poll() is None:
                p.terminate()
                try:
                    p.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    p.kill()
        shutil.rmtree(self.tmp, ignore_errors=True)


def request(env, method, path, body=None, headers=None, port=None):
    conn = http.client.HTTPConnection("127.0.0.1", port or env.port, timeout=10)
    conn.request(method, path, body=body, headers=headers or {})
    res = conn.getresponse()
    data = res.read()
    conn.close()
    return res.status, dict(res.getheaders()), data


def api(env, method, path, body=None, headers=None):
    status, _, data = request(env, method, path, body, headers)
    return status, json.loads(data) if data else None


def raw(env, payload, wait=3.0, close_write=False):
    with socket.create_connection(("127.0.0.1", env.port), timeout=wait) as s:
        s.sendall(payload)
        if close_write:
            s.shutdown(socket.SHUT_WR)
        chunks = []
        while True:
            try:
                data = s.recv(4096)
            except socket.timeout:
                break
            if not data:
                break
            chunks.append(data)
    return b"".join(chunks).decode()


def jobs(env):
    return {j["id"]: j for j in api(env, "GET", "/api/jobs")[1]["jobs"]}


def wait_job(env, job_id, states=("done", "failed", "handed"), timeout=20):
    end = time.time() + timeout
    while time.time() < end:
        job = jobs(env).get(job_id)
        if job and job["state"] in states:
            return job
        time.sleep(0.2)
    raise AssertionError(f"job {job_id} stuck: {jobs(env).get(job_id)}")


# ---- tests -------------------------------------------------------------------

def test_info_and_page(env):
    status, info = api(env, "GET", "/api")
    assert status == 200 and info["name"] == "blep" and info["api"] == 1, info
    status, headers, body = request(env, "GET", "/")
    assert status == 200 and b"<title>blep</title>" in body
    assert headers["Content-Type"].startswith("text/html")
    status, _, _ = request(env, "GET", "/?url=http%3A%2F%2Fx%2Fy.pkg")
    assert status == 200


def test_raw_line_installs(env):
    reply = raw(env, (env.url("f") + "\n").encode())
    assert reply.startswith("OK "), reply
    job = wait_job(env, int(reply.split()[1]))
    assert job["state"] == "done", job
    assert job["done"] == PKG_SIZE and job["total"] == PKG_SIZE, job
    assert job["route"] == "direct" and job["name"] == "game.pkg", job


def test_raw_several_lines_and_no_newline(env):
    payload = f"{env.url('f')}\n\n  {env.url('f')}  ".encode()
    lines = raw(env, payload, close_write=True).splitlines()
    assert len(lines) == 2 and all(l.startswith("OK ") for l in lines), lines


def test_two_links_on_one_line(env):
    """Refused, and the reason says what to do."""
    a, b = env.url("f"), env.url("redirect")
    for text in (f"{a} {b}", f"{a} \t {b.replace('http:', 'HTTP:')}\n"):
        status, res = api(env, "POST", "/api/install", text, {"Content-Type": "text/plain"})
        assert status == 400 and res["code"] == "bad_url" and "own line" in res["error"], res
    assert "own line" in raw(env, f"{a} {b}\n".encode())
    status, res = api(env, "POST", "/api/install", a + " (1).pkg")
    assert status == 400 and "spaces" in res["error"], res


def test_raw_link_split_across_packets(env):
    url = env.url("f")
    with socket.create_connection(("127.0.0.1", env.port), timeout=5) as s:
        s.sendall(url[:30].encode())
        time.sleep(0.8)   # longer than the idle close for complete lines
        s.sendall((url[30:] + "\n").encode())
        reply = s.recv(4096).decode()
    assert reply.startswith("OK "), reply
    job = jobs(env)[int(reply.split()[1])]
    assert job["url"] == url, job


def test_raw_rejects_bad_link(env):
    reply = raw(env, b"http:/broken\n")
    assert reply.startswith("ERR "), reply


def test_raw_link_in_capitals(env):
    reply = raw(env, (env.url("f").replace("http://", "HTTP://") + "\n").encode())
    assert reply.startswith("OK "), reply


def test_raw_returns_quickly(env):
    # Like `echo URL | nc`: the client keeps the socket open after sending.
    start = time.time()
    with socket.create_connection(("127.0.0.1", env.port)) as s:
        s.sendall((env.url("f") + "\n").encode())
        data = b""
        while True:
            chunk = s.recv(4096)
            if not chunk:
                break
            data += chunk
    assert data.startswith(b"OK "), data
    assert time.time() - start < 2.0, "the connection was not closed promptly"


def test_same_link_in_progress_is_one_job(env):
    url = env.url("f")
    first = raw(env, (url + "\n").encode()).split()
    second = raw(env, (url + "\n").encode()).split()
    assert first[0] == "OK" and first == second, (first, second)


def test_json_url_with_name(env):
    status, res = api(env, "POST", "/api/install",
                      json.dumps({"url": env.url("f"), "name": "Nice Name"}),
                      {"Content-Type": "application/json"})
    assert status == 200 and res["ok"] and len(res["ids"]) == 1, res
    job = wait_job(env, res["ids"][0])
    assert job["name"] == "Nice Name" and job["state"] == "done", job


def test_json_packages_like_remote_package_installer(env):
    body = json.dumps({"type": "direct", "packages": [env.url("f")]})
    status, res = api(env, "POST", "/api/install", body,
                      {"Content-Type": "application/json"})
    assert status == 200 and len(res["ids"]) == 1, res


def test_json_urls_list(env):
    body = json.dumps({"urls": [env.url("f"), env.url("f")]})
    status, res = api(env, "POST", "/api/install", body)
    assert status == 200 and len(res["ids"]) == 2, res


def test_text_body_lines(env):
    body = f"{env.url('f')}\r\n{env.url('f', 'My%20Game%20(EU).pkg')}\n"
    status, res = api(env, "POST", "/api/install", body,
                      {"Content-Type": "text/plain"})
    assert status == 200 and len(res["ids"]) == 2, res
    job = wait_job(env, res["ids"][1])
    assert job["name"] == "My Game (EU).pkg" and job["state"] == "done", job


def test_curl_data_default_content_type(env):
    # `curl -d URL` labels plain text as a form
    status, res = api(env, "POST", "/api/install", env.url("f"),
                      {"Content-Type": "application/x-www-form-urlencoded"})
    assert status == 200 and len(res["ids"]) == 1, res


def test_form_body(env):
    from urllib.parse import urlencode
    body = urlencode({"url": env.url("f")})
    status, res = api(env, "POST", "/api/install", body,
                      {"Content-Type": "application/x-www-form-urlencoded"})
    assert status == 200 and len(res["ids"]) == 1, res


def test_partial_success_reports_error(env):
    status, res = api(env, "POST", "/api/install",
                      f"{env.url('f')}\nftp://nope/x.pkg\n")
    assert status == 200 and len(res["ids"]) == 1 and "http" in res["error"], res


def test_relay_passes_ranges_through(env):
    before = len(env.requests())
    status, res = api(env, "POST", "/api/install",
                      json.dumps({"url": env.url("f"), "route": "relay"}))
    assert status == 200, res
    job = wait_job(env, res["ids"][0])
    assert job["state"] == "done" and job["route"] == "relay", job
    assert job["total"] == PKG_SIZE, job
    seen = env.requests()[before:]
    ranged = [r for r in seen if r["range"] and r["agent"].startswith("blep/")]
    assert len(ranged) >= 3, seen   # probe + two 16 MiB chunks


def test_relay_follows_redirects(env):
    status, res = api(env, "POST", "/api/install",
                      json.dumps({"url": env.url("redirect2"), "route": "relay"}))
    job = wait_job(env, res["ids"][0])
    assert job["state"] == "done", job


def test_direct_without_range_support(env):
    status, res = api(env, "POST", "/api/install", env.url("norange"))
    job = wait_job(env, res["ids"][0])
    assert job["state"] == "done" and job["done"] == PKG_SIZE, job


def test_missing_file_is_refused_at_once(env):
    status, res = api(env, "POST", "/api/install", env.url("f", "nope.pkg"))
    assert status == 400 and "HTTP 404" in res["error"], res
    reply = raw(env, (env.url("f", "nope.pkg") + "\n").encode())
    assert reply.startswith("ERR ") and "404" in reply, reply


def test_unreachable_server_is_refused(env):
    status, res = api(env, "POST", "/api/install",
                      f"http://127.0.0.1:{free_port()}/x.pkg")
    assert status == 400 and "cannot be reached" in res["error"], res


def test_not_a_package_is_refused(env):
    status, res = api(env, "POST", "/api/install", env.url("f", "page.html"))
    assert status == 400 and "not a PKG" in res["error"], res


def test_size_is_reported(env):
    status, res = api(env, "POST", "/api/install", env.url("f"))
    assert status == 200 and res["results"][0]["size"] == PKG_SIZE, res
    job = jobs(env)[res["ids"][0]]
    assert job["total"] == PKG_SIZE, job


def test_installer_failure_without_check(env):
    # "check": false skips the check; the installer then reports the 404.
    for route in ("direct", "relay"):
        status, res = api(env, "POST", "/api/install",
                          json.dumps({"url": env.url("f", "nope.pkg"),
                                      "route": route, "check": False}))
        assert status == 200, res
        job = wait_job(env, res["ids"][0])
        assert job["state"] == "failed" and job["error"], job


def test_space(env):
    status, res = api(env, "GET", "/api/space")
    assert status == 200 and res["free"] > 0 and res["total"] >= res["free"], res


def test_not_enough_space_is_refused(env):
    port = free_port()
    proc = env.spawn([env.binary, str(port)], "blep-small-disk",
                     extra_env={"BLEP_FAKE_FREE": str(PKG_SIZE // 2)})
    try:
        wait_port(port)
        status, _, data = request(env, "POST", "/api/install", env.url("f"),
                                  port=port)
        res = json.loads(data)
        assert status == 400 and "not enough space" in res["error"], res
        status, _, data = request(env, "GET", "/api/space", port=port)
        assert json.loads(data)["free"] == PKG_SIZE // 2
    finally:
        proc.terminate()
        proc.wait(timeout=5)


def relay_path(url):
    import base64
    code = base64.urlsafe_b64encode(url.encode()).decode().rstrip("=")
    return f"/relay/{code}/package.pkg"


def test_relay_needs_no_job(env):
    # The link is in the relay address, so a download resumed after a
    # restart still gets the right file.
    url = env.url("f")
    status, headers, body = request(env, "GET", relay_path(url),
                                    headers={"Range": "bytes=10-19"})
    assert status == 206 and len(body) == 10, (status, headers)
    with open(os.path.join(env.pkg_dir, "game.pkg"), "rb") as f:
        f.seek(10)
        assert body == f.read(10)
    assert headers["Content-Range"] == f"bytes 10-19/{PKG_SIZE}", headers


def test_relay_head_and_errors(env):
    status, headers, body = request(env, "HEAD", relay_path(env.url("f")))
    assert status == 200 and int(headers["Content-Length"]) == PKG_SIZE
    assert request(env, "GET", "/relay/@@@/package.pkg")[0] == 404
    assert request(env, "GET", relay_path("ftp://x/y"))[0] == 404
    status, _, _ = request(env, "GET", relay_path(env.url("f", "nope.pkg")))
    assert status == 404, status
    self_link = f"http://127.0.0.1:{env.port}/relay/x/package.pkg"
    assert request(env, "GET", relay_path(self_link))[0] == 403


def test_self_link_refused(env):
    status, res = api(env, "POST", "/api/install",
                      f"http://127.0.0.1:{env.port}/api")
    assert status == 400 and "itself" in res["error"], res


def test_duplicate_is_reported(env):
    url = env.url("f")
    status, res = api(env, "POST", "/api/install", f"{url}\n{url}\n")
    assert status == 200 and res["ids"][0] == res["ids"][1], res
    assert res["results"][1].get("duplicate") is True, res


def test_chunked_body_refused(env):
    status, headers, data = request(env, "POST", "/api/install", body=None,
                                    headers={"Transfer-Encoding": "chunked"})
    assert status == 411 and json.loads(data)["code"] == "bad_request", (status, data)
    assert "Content-Length" in json.loads(data)["error"], data


def test_only_the_objects_own_fields_count(env):
    """Another program's field can hold the same names."""
    mine, other = env.url("f"), env.url("f")
    status, res = api(env, "POST", "/api/install", json.dumps({
        "source": {"url": other, "name": "NAS", "urls": [other], "check": False}, "a": [{"url": other}, '"url":"x"'],
        "url": mine, "sender": {"name": "My tool", "icon": "http://x.test/a.png", "notify": True, "packages": [other]}}))
    assert status == 200 and len(res["ids"]) == 1, res
    job = api(env, "GET", f"/api/jobs/{res['ids'][0]}")[1]
    assert job["url"] == mine and job["name"] not in ("NAS", "My tool") and job["icon"] == "", job


def test_bad_requests(env):
    assert api(env, "POST", "/api/install", "")[0] == 400
    status, res = api(env, "POST", "/api/install", "ftp://x/y.pkg")
    assert status == 400 and "http" in res["error"], res
    status, res = api(env, "POST", "/api/install",
                      json.dumps({"url": env.url("f"), "route": "carrier"}))
    assert status == 400 and "route" in res["error"], res
    assert request(env, "GET", "/nope")[0] == 404
    assert request(env, "PUT", "/api/install", "x")[0] == 405


def test_cors_preflight(env):
    status, headers, _ = request(env, "OPTIONS", "/api/install",
                              headers={"Origin": "http://elsewhere",
                                       "Access-Control-Request-Method": "POST"})
    assert status == 204 and headers["Access-Control-Allow-Origin"] == "*"


def test_limits(env):
    status, _, _ = request(env, "GET", "/api", headers={"X-Big": "a" * 9000})
    assert status == 431
    status, _, _ = request(env, "POST", "/api/install", body="x" * 70000)
    assert status == 413
    assert api(env, "GET", "/api")[0] == 200


def test_slow_client_does_not_block(env):
    slow = socket.create_connection(("127.0.0.1", env.port))
    slow.sendall(b"GET /api HTTP/1.1\r\n")
    try:
        start = time.time()
        assert api(env, "GET", "/api")[0] == 200
        assert time.time() - start < 1.0
    finally:
        slow.close()


def test_keep_alive(env):
    conn = http.client.HTTPConnection("127.0.0.1", env.port, timeout=5)
    for _ in range(3):
        conn.request("GET", "/api")
        res = conn.getresponse()
        assert res.status == 200
        res.read()
    conn.close()


def test_clear_finished(env):
    before = jobs(env)
    assert any(j["state"] in ("done", "failed") for j in before.values())
    assert api(env, "POST", "/api/clear")[0] == 200
    after = jobs(env)
    assert all(j["state"] not in ("done", "failed", "handed")
               for j in after.values()), after


def test_quit_needs_header(env):
    assert request(env, "POST", "/api/quit")[0] == 403
    assert env.blep.poll() is None


def test_quit_from_loopback(env):
    status, _, _ = request(env, "POST", "/api/quit",
                           headers={"X-Blep-Quit": "1"})
    assert status == 200
    try:
        env.blep.wait(timeout=3)
    except subprocess.TimeoutExpired:
        raise AssertionError("blep did not exit on /api/quit")
    env.blep = env.spawn([env.binary, str(env.port)], "blep")
    wait_port(env.port)


def test_same_version_does_not_replace(env):
    second = subprocess.run([env.binary, str(env.port)], capture_output=True,
                            timeout=10)
    assert second.returncode == 1
    assert b"already running" in second.stderr, second.stderr
    assert env.blep.poll() is None
    assert api(env, "GET", "/api")[0] == 200


def test_new_version_takes_over(env):
    newer = os.path.join(env.tmp, "blep-newer")
    # The same sources as another version; the Makefile knows what a blep
    # is made of (mbedTLS, the generated headers).
    subprocess.run(["make", "-s", "-C", ROOT, "host", "HOST_BIN=" + newer,
                    "VERSION=9.9.9"], check=True, capture_output=True)
    proc = env.spawn([newer, str(env.port)], "blep-newer")
    try:
        env.blep.wait(timeout=5)
    except subprocess.TimeoutExpired:
        raise AssertionError("the old version did not exit")
    wait_port(env.port)
    end = time.time() + 5
    while time.time() < end:
        try:
            if api(env, "GET", "/api")[1]["version"] == "9.9.9":
                break
        except (OSError, http.client.HTTPException):
            pass
        time.sleep(0.1)
    else:
        raise AssertionError("the new version is not serving")
    env.blep = proc


def test_hung_version_is_replaced(env):
    import signal
    old = env.blep
    old.send_signal(signal.SIGSTOP)
    try:
        env.blep = env.spawn([env.binary, str(env.port)], "blep-again")
        try:
            old.wait(timeout=10)
        except subprocess.TimeoutExpired:
            raise AssertionError("the hung version was not stopped")
        wait_port(env.port)
        assert api(env, "GET", "/api")[0] == 200
    finally:
        if old.poll() is None:
            old.send_signal(signal.SIGCONT)


def test_foreign_program_on_port_is_left_alone(env):
    with socket.socket() as s:
        s.bind(("0.0.0.0", 0))
        s.listen(1)
        port = s.getsockname()[1]
        res = subprocess.run([env.binary, str(port)], capture_output=True,
                             timeout=15)
        assert res.returncode == 1, res
        assert b"used by another program" in res.stderr, res.stderr


def test_relay_answers_only_the_package(env):
    url = env.url("f")
    path = relay_path(url)
    crc = path.replace("/package.pkg", "/UP0000-CUSA00000_00-TEST000000000000.crc")
    status, _, body = request(env, "GET", crc + "?product=0287&r=00000000")
    assert status == 404, status
    status, headers, _ = request(env, "GET", path + "?product=0287",
                                 headers={"Range": "bytes=0-65535"})
    assert status == 206 and headers["Accept-Ranges"] == "bytes", headers
    assert headers["Date"].endswith("GMT") and headers["Last-Modified"], headers


def test_link_with_url_in_its_query_is_a_link(env):
    url = env.url("f").replace("#", "?token=1&url=2#")
    status, res = api(env, "POST", "/api/install", url)
    assert status == 200, res
    assert jobs(env)[res["ids"][0]]["url"] == url


def test_http_link_with_query_goes_through_the_relay(env):
    # The console appends "?&product=..." to direct links, which would break
    # a signed one.
    url = env.url("f").replace("#", "?sig=abc#")
    status, res = api(env, "POST", "/api/install", url)
    job = wait_job(env, res["ids"][0])
    assert job["route"] == "relay" and job["state"] == "done", job


def test_self_link_with_user_info_refused(env):
    status, res = api(env, "POST", "/api/install",
                      json.dumps({"url": f"http://a@127.0.0.1:{env.port}/api",
                                  "check": False}))
    assert status == 400 and "itself" in res["error"], res


def test_redirecting_http_link_goes_through_the_relay(env):
    status, res = api(env, "POST", "/api/install", env.url("redirect"))
    assert status == 200, res
    job = wait_job(env, res["ids"][0])
    assert job["route"] == "relay" and job["state"] == "done", job


def test_installer_words_finish_the_job(env):
    status, res = api(env, "POST", "/api/install", env.url("f"))
    job = wait_job(env, res["ids"][0])
    assert job["state"] == "done" and job["system"] == "playable", job


def test_zero_byte_in_first_packet_is_refused_at_once(env):
    start = time.time()
    reply = raw_http(env, b"GET /api HTTP/1.1\r\nHost: a\x00b\r\n\r\n")
    assert reply.startswith(b"HTTP/1.1 400"), reply[:40]
    assert time.time() - start < 2


def test_json_zero_escape_is_refused(env):
    body = '{"url": "' + env.url("f") + '\\u0000.pkg"}'
    status, res = api(env, "POST", "/api/install", body)
    assert status == 400, res


def raw_http(env, payload):
    with socket.create_connection(("127.0.0.1", env.port), timeout=5) as s:
        s.sendall(payload)
        data = b""
        while True:
            chunk = s.recv(4096)
            if not chunk:
                break
            data += chunk
    return data


def test_signed_links_go_through_the_relay(env):
    # Measured on a PS5: the downloader appends its own query to a link
    # and to a redirect target, which breaks signed links (HTTP 403).
    for url in (env.url("signed").replace("#", "?sig=ok#"),
                env.url("redirect-signed")):
        status, res = api(env, "POST", "/api/install", url)
        assert status == 200, (url, res)
        job = wait_job(env, res["ids"][0])
        assert job["route"] == "relay" and job["state"] == "done", job


def test_plain_link_goes_direct(env):
    status, res = api(env, "POST", "/api/install", env.url("f"))
    job = wait_job(env, res["ids"][0])
    assert job["route"] == "direct" and job["state"] == "done", job


def test_icon_is_kept_and_checked(env):
    icon = f"http://127.0.0.1:{env.files_port}/f/cover.png"
    status, res = api(env, "POST", "/api/install",
                      json.dumps({"url": env.url("f"), "icon": icon}))
    assert status == 200, res
    assert jobs(env)[res["ids"][0]]["icon"] == icon
    status, res = api(env, "POST", "/api/install",
                      json.dumps({"url": env.url("f"), "icon": "file:///x"}))
    assert status == 400 and "icon" in res["error"], res


def test_install_page_is_served_unframeable(env):
    for path in ("/install?url=x", "/"):
        status, headers, body = request(env, "GET", path)
        assert status == 200 and b"<title>blep</title>" in body, path
        assert "frame-ancestors 'none'" in headers["Content-Security-Policy"]
        assert headers["X-Frame-Options"] == "DENY"


def test_features_and_openapi(env):
    status, info = api(env, "GET", "/api")
    assert "install-page" in info["features"] and "job" in info["features"]
    status, doc = api(env, "GET", "/api/openapi.json")
    assert status == 200 and doc["openapi"].startswith("3.1")
    assert "/api/jobs/{id}" in doc["paths"] and "/install" in doc["paths"]


def test_single_job(env):
    status, res = api(env, "POST", "/api/install", env.url("f"))
    job_id = res["ids"][0]
    status, job = api(env, "GET", f"/api/jobs/{job_id}")
    assert status == 200 and job["id"] == job_id and job["state"], job
    for bad in ("/api/jobs/99999", "/api/jobs/abc", "/api/jobs/0", "/api/jobs/"):
        status, res = api(env, "GET", bad)
        assert status == 404 and res["code"] == "not_found", (bad, res)


def test_error_codes(env):
    cases = [
        ("ftp://x/y.pkg", "bad_url", None),
        (env.url("f", "page.html"), "not_package", None),
        (env.url("f", "nope.pkg"), "http_status", ("status", 404)),
        (f"http://127.0.0.1:{free_port()}/x.pkg", "unreachable", None),
    ]
    for link, code, extra in cases:
        status, res = api(env, "POST", "/api/install", link)
        assert status == 400 and res["code"] == code, (link, res)
        if extra:
            assert res[extra[0]] == extra[1], res
    status, res = api(env, "POST", "/api/install", "")
    assert res["code"] == "bad_request", res
    links = "\n".join(env.url("f") for _ in range(17))
    status, res = api(env, "POST", "/api/install", links)
    assert status == 200 and res["code"] == "too_many", res
    mixed = f"{env.url('f')}\n{env.url('f', 'page.html')}"
    status, res = api(env, "POST", "/api/install", mixed)
    assert res["results"][1]["code"] == "not_package", res


def test_no_space_code_carries_numbers(env):
    port = free_port()
    proc = env.spawn([env.binary, str(port)], "blep-small-disk",
                     extra_env={"BLEP_FAKE_FREE": "1000"})
    try:
        wait_port(port)
        status, _, data = request(env, "POST", "/api/install", env.url("f"),
                                  port=port)
        res = json.loads(data)
        assert res["code"] == "no_space" and res["free"] == 1000, res
        assert res["needed"] > PKG_SIZE, res
    finally:
        proc.terminate()
        proc.wait(timeout=5)


def test_blep_js_is_served(env):
    status, headers, body = request(env, "GET", "/blep.js")
    assert status == 200 and headers["Content-Type"].startswith("text/javascript")
    assert b"window.Blep" in body and b"data-blep-url" in body


def notices(env):
    # whichever blep process is current writes to its own log
    lines = []
    for name in sorted(os.listdir(env.tmp)):
        if name.startswith("blep") and name.endswith(".log"):
            with open(os.path.join(env.tmp, name), errors="replace") as f:
                lines += [l for l in f if "notify: Not installed" in l]
    return lines


def test_refusals_reach_the_tv_when_asked(env):
    from collections import Counter
    before = Counter(notices(env))
    api(env, "POST", "/api/install", env.url("f", "page.html"))   # not asked
    time.sleep(0.3)
    assert Counter(notices(env)) == before
    api(env, "POST", "/api/install",
        json.dumps({"url": env.url("f", "page.html"), "notify": True}))
    raw(env, (env.url("f", "nope.pkg") + "\n").encode())        # nc: always
    time.sleep(0.3)
    new = list((Counter(notices(env)) - before).elements())
    assert len(new) == 2, new
    assert any("page.html" in l for l in new) and any("nope.pkg" in l for l in new), new


def test_raw_sent_like_a_payload(env):
    # A jailbreak host's send_buffer_to_port: connect, write, close at once,
    # never reading the reply. The link must still install.
    url = env.url("f")
    with socket.create_connection(("127.0.0.1", env.port), timeout=5) as s:
        s.sendall(url.encode())
    end = time.time() + 10
    while time.time() < end:
        match = [j for j in jobs(env).values() if j["url"] == url]
        if match:
            break
        time.sleep(0.1)
    assert match, "the link sent like a payload was not taken"
    assert wait_job(env, match[0]["id"])["state"] == "done"
    # blep survived the closed socket
    assert api(env, "GET", "/api")[0] == 200


IMG_ACCEPT = "image/png,image/svg+xml,image/*;q=0.8,video/*;q=0.8,*/*;q=0.5"


def test_favicon_svg_shows_blep_runs(env):
    status, headers, data = request(env, "GET", "/favicon.svg?t=1",
                                    headers={"Accept": IMG_ACCEPT})
    assert status == 200 and headers["Content-Type"] == "image/svg+xml", headers
    assert data.startswith(b"<svg"), data[:40]
    assert "no-store" in headers.get("Cache-Control", ""), headers


def test_get_install_from_an_image(env):
    url = env.url("f")
    q = urllib.parse.urlencode({"url": url, "name": "From an image"})
    status, headers, data = request(env, "GET", "/api/install?" + q,
                                    headers={"Accept": IMG_ACCEPT})
    assert status == 200 and headers["Content-Type"] == "image/svg+xml", (status, headers)
    assert data.startswith(b"<svg"), data
    job = [j for j in jobs(env).values() if j["url"] == url][0]
    assert job["name"] == "From an image", job
    assert wait_job(env, job["id"])["state"] == "done"


def test_get_install_refusal_breaks_the_image(env):
    q = urllib.parse.urlencode({"url": env.url("missing")})
    status, headers, data = request(env, "GET", "/api/install?" + q,
                                    headers={"Accept": IMG_ACCEPT})
    assert status == 400 and not headers["Content-Type"].startswith("image/"), headers


def test_get_install_as_image_without_accept(env):
    q = urllib.parse.urlencode({"as": "image", "url": env.url("f")})
    status, headers, data = request(env, "GET", "/api/install?" + q,
                                    headers={"Accept": "*/*"})
    assert status == 200 and headers["Content-Type"] == "image/svg+xml", (status, headers)


def test_get_install_answers_json_to_others(env):
    url = env.url("f")
    status, body = api(env, "GET", "/api/install?url=" + urllib.parse.quote(url, safe=""))
    assert status == 200 and body["ok"] and len(body["ids"]) == 1, body
    status, body = api(env, "GET", "/api/install")
    assert status == 400 and body["code"] == "bad_request", body


def test_head_install_does_nothing(env):
    url = env.url("f")
    before = len(jobs(env))
    status, _, _ = request(env, "HEAD", "/api/install?url=" + urllib.parse.quote(url, safe=""))
    assert status == 405, status
    assert len(jobs(env)) == before


def test_form_name_and_icon(env):
    url = env.url("f")
    body = urllib.parse.urlencode({"url": url, "name": "Form Name"})
    status, res = api(env, "POST", "/api/install", body,
                      {"Content-Type": "application/x-www-form-urlencoded"})
    assert status == 200 and res["ok"], res
    assert jobs(env)[res["ids"][0]]["name"] == "Form Name"


def test_remote_package_installer_body(env):
    # flatz's Remote Package Installer shape, used by many senders
    url = env.url("f")
    status, res = api(env, "POST", "/api/install",
                      json.dumps({"type": "direct", "packages": [url]}),
                      {"Content-Type": "application/json"})
    assert status == 200 and res["ok"] and len(res["ids"]) == 1, res


def test_elfldr_style_uri(env):
    # A host sends payloads with fetch("http://127.0.0.1:9021/?uri=<elf>");
    # the same call to blep's port with a package link installs it.
    url = env.url("f")
    status, body = api(env, "GET", "/?uri=" + urllib.parse.quote(url, safe=""))
    assert status == 200 and body["ok"], body
    assert wait_job(env, body["ids"][0])["state"] == "done"


def test_elfldr_style_uri_as_image(env):
    q = "/?uri=" + urllib.parse.quote(env.url("f"), safe="")
    status, headers, _ = request(env, "GET", q, headers={"Accept": IMG_ACCEPT})
    assert status == 200 and headers["Content-Type"] == "image/svg+xml", (status, headers)


def test_elfldr_style_uri_opened_as_a_page(env):
    url = env.url("f")
    before = len(jobs(env))
    q = "/?uri=" + urllib.parse.quote(url, safe="")
    status, headers, _ = request(env, "GET", q,
                                 headers={"Accept": "text/html,application/xhtml+xml,*/*;q=0.8"})
    assert status == 303, status
    assert headers["Location"] == "/install?uri=" + urllib.parse.quote(url, safe=""), headers
    assert len(jobs(env)) == before   # the page installs it, once


def test_remote_package_installer_answer(env):
    status, res = api(env, "POST", "/api/install",
                      json.dumps({"type": "direct", "packages": [env.url("f")]}))
    assert res["status"] == "success" and res["task_id"] == res["ids"][0], res


def test_remote_package_installer_answer_with_a_refusal(env):
    # One link taken, one refused with an HTTP status: "status" stays the
    # sender's success marker, once; the 404 is in that link's result.
    body = json.dumps({"type": "direct",
                       "packages": [env.url("f"), env.url("f", "nope.pkg")]})
    _, _, data = request(env, "POST", "/api/install", body)
    pairs = json.loads(data, object_pairs_hook=lambda kv: kv)
    keys = [k for k, _ in pairs]
    assert keys.count("status") == 1, data
    res = json.loads(data)
    assert res["status"] == "success" and res["code"] == "http_status", res
    assert res["results"][1]["status"] == 404, res

def test_uri_needs_its_own_parameter(env):
    # "uri=" inside another parameter is not elfldr's call: the home page
    # stays the home page, and ?url= stays a prefill. So does an empty uri.
    before = len(jobs(env))
    for target in ("/?url=" + env.url("f", "uri=x.pkg"),
                   "/?x=uri=" + env.url("f"),
                   "/?uri="):
        for accept in ("*/*", "text/html"):
            status, headers, _ = request(env, "GET", target,
                                         headers={"Accept": accept})
            assert status == 200, (target, accept, status)
            assert headers["Content-Type"].startswith("text/html"), (target, accept)
    assert len(jobs(env)) == before


def test_links_sent_unencoded_in_a_query(env):
    # Pages write fetch(".../?uri=" + link) without encodeURIComponent:
    # the link must reach its server as it was, %20 and + included.
    base = f"http://127.0.0.1:{env.files_port}/f/"
    for sent in ("My%20Game%20(EU).pkg", "a+b.pkg"):
        link = base + sent
        for target in ("/?uri=" + link,
                       "/?uri=" + urllib.parse.quote(link, safe=""),
                       "/api/install?url=" + link):
            status, res = api(env, "GET", target)
            assert status == 200 and res["ok"], (target, res)
            assert jobs(env)[res["ids"][0]]["url"] == link, (target, res)


def test_form_fields_in_any_order(env):
    status, res = api(env, "POST", "/api/install",
                      "name=Mine&url=" + urllib.parse.quote(env.url("f"), safe=""),
                      {"Content-Type": "application/x-www-form-urlencoded"})
    assert status == 200 and jobs(env)[res["ids"][0]]["name"] == "Mine", res
    status, res = api(env, "POST", "/api/install",
                      "uri=" + urllib.parse.quote(env.url("f"), safe=""))
    assert status == 200 and res["ok"], res


def test_remote_package_installer_marker_needs_the_key(env):
    status, res = api(env, "POST", "/api/install",
                      json.dumps({"url": env.url("f"), "name": "packages"}))
    assert status == 200 and "task_id" not in res and "status" not in res, res


def test_a_blank_link_leaves_the_name_to_the_first_link(env):
    q = "name=Kept&url=%20&url=" + urllib.parse.quote(env.url("f"), safe="")
    status, res = api(env, "GET", "/api/install?" + q)
    assert status == 200 and jobs(env)[res["ids"][0]]["name"] == "Kept", res


def test_names_stay_valid_utf8(env):
    # Any page can set a name through an <img>; /api/jobs must stay UTF-8.
    q = ("url=" + urllib.parse.quote(env.url("f"), safe="") +
         "&name=%ff%fe%22x%c3%a7%e2%82")
    status, _, data = request(env, "GET", "/api/install?" + q)
    assert status == 200, data
    _, _, data = request(env, "GET", "/api/jobs")
    names = [j["name"] for j in json.loads(data.decode("utf-8"))["jobs"]]
    assert '__"x\u00e7' in names, names


def test_favicon_is_read_only(env):
    assert request(env, "POST", "/favicon.svg", b"x")[0] == 405


def test_an_image_request_without_a_link_reaches_the_tv(env):
    from collections import Counter
    before = Counter(notices(env))
    status, _, _ = request(env, "GET", "/api/install?as=image&url=")
    assert status == 400
    time.sleep(0.3)
    new = list((Counter(notices(env)) - before).elements())
    assert len(new) == 1, new


def test_form_bodies_take_notify_too(env):
    from collections import Counter
    before = Counter(notices(env))
    api(env, "POST", "/api/install",
        "url=" + urllib.parse.quote(env.url("f", "page.html"), safe="") + "&notify=1")
    time.sleep(0.3)
    new = list((Counter(notices(env)) - before).elements())
    assert len(new) == 1 and "page.html" in new[0], new


RD_TOKEN = "goodtoken123"


def test_debrid_starts_unset(env):
    status, res = api(env, "GET", "/api/debrid")
    assert status == 200 and res["configured"] is False, res
    assert "debrid" in api(env, "GET", "/api")[1]["features"]


def test_debrid_tokens_are_checked(env):
    asked = len([r for r in env.requests() if r["path"].startswith("/rd/")])
    status, res = api(env, "POST", "/api/debrid",
                      json.dumps({"service": "real-debrid", "token": "wrong1"}))
    assert status == 400 and res["code"] == "debrid" and "not valid" in res["error"], res
    # the server logs a request after it has answered it
    end = time.time() + 5
    while (before := len([r for r in env.requests()
                          if r["path"].startswith("/rd/")])) == asked:
        assert time.time() < end
        time.sleep(0.01)
    # not letters and digits: refused before anything is sent
    status, res = api(env, "POST", "/api/debrid", json.dumps({"token": "a b\r\nX: y"}))
    assert status == 400, res
    status, res = api(env, "POST", "/api/debrid",
                      json.dumps({"service": "alldebrid", "token": RD_TOKEN}))
    assert status == 400, res
    assert len([r for r in env.requests() if r["path"].startswith("/rd/")]) == before
    assert api(env, "GET", "/api/debrid")[1]["configured"] is False


def test_debrid_installs_hoster_links(env):
    status, _, data = request(env, "POST", "/api/debrid", json.dumps({"token": RD_TOKEN}))
    res = json.loads(data)
    assert status == 200 and res["configured"] and res["user"] == "tester", res
    assert res["premium"] is True and RD_TOKEN.encode() not in data, res
    calls = lambda: sum(1 for r in env.requests() if r["path"].endswith("/unrestrict/link"))
    try:
        # A hoster link is resolved, checked and installed from the direct
        # link, and listed under the link that was sent. Twice in one
        # request: the same job, and the service is asked once.
        link = "http://hoster.test/pkg/game.pkg"
        before = calls()
        status, res = api(env, "POST", "/api/install", f"{link}\n{link}\n")
        assert status == 200 and res["ids"][0] == res["ids"][1], res
        assert res["results"][1].get("duplicate") is True and calls() == before + 1, res
        job = jobs(env)[res["ids"][0]]
        assert job["url"] == link and job.get("debrid") is True, job
        assert job["name"] == "game.pkg", job
        assert any(r["path"] == "/f/game.pkg" for r in env.requests())

        # the service's refusal, in words
        status, res = api(env, "POST", "/api/install", "http://hoster.test/gone")
        assert status == 400 and res["code"] == "debrid", res
        assert "not available" in res["error"], res

        # packages only: the hoster's file must still start like one
        status, res = api(env, "POST", "/api/install", "http://hoster.test/pkg/page.html")
        assert status == 400 and res["code"] == "not_package", res

        # links on the user's network never go to the service
        before = calls()
        status, res = api(env, "POST", "/api/install", env.url("f"))
        assert status == 200 and calls() == before, res
        assert "debrid" not in jobs(env)[res["ids"][0]], res

        # the token stays out of every answer
        for path in ("/api/debrid", "/api/jobs", "/api"):
            assert RD_TOKEN.encode() not in request(env, "GET", path)[2], path

        # it survives a restart
        status, _, _ = request(env, "POST", "/api/quit", headers={"X-Blep-Quit": "1"})
        env.blep.wait(timeout=5)
        env.blep = env.spawn([env.binary, str(env.port)], "blep-debrid")
        wait_port(env.port)
        res = api(env, "GET", "/api/debrid")[1]
        assert res["configured"] and res["user"] == "tester" and res["premium"], res
    finally:
        status, res = api(env, "POST", "/api/debrid", json.dumps({"token": ""}))
        assert status == 200 and res["configured"] is False, res
    assert not os.path.exists(os.path.join(env.tmp, "debrid"))
    # without a token a hoster link is a plain link again
    before = calls()
    status, res = api(env, "POST", "/api/install", "http://hoster.test/pkg/game.pkg")
    assert status == 400 and res["code"] != "debrid" and calls() == before, res


def test_debrid_free_accounts_are_shown(env):
    status, res = api(env, "POST", "/api/debrid", json.dumps({"token": "freetoken123"}))
    try:
        assert status == 200 and res["premium"] is False, res
    finally:
        api(env, "POST", "/api/debrid", json.dumps({"token": ""}))


def test_text_bodies_are_not_forms(env):
    # A label line above a link with "&url=" in its query is still text.
    link = env.url("f").replace("#", "?u=1&url=http://elsewhere/x.pkg#")
    status, res = api(env, "POST", "/api/install", "# pick\n" + link + "\n")
    assert len(res.get("results", [])) == 2 or res.get("code") == "bad_url", res
    assert not any(j["url"] == "http://elsewhere/x.pkg" for j in jobs(env).values())


def test_links_sent_as_they_are_keep_their_escapes(env):
    # A link sent without encodeURIComponent keeps %2B, %26 and %3D: only a
    # link that looks encoded (no "http://" at its start) is decoded.
    link = f"http://127.0.0.1:{env.files_port}/f/game.pkg?sig=a%2Bb%3D%26c"
    status, res = api(env, "GET", "/?uri=" + link)
    assert status == 200 and jobs(env)[res["ids"][0]]["url"] == link, res
    status, res = api(env, "GET", "/?uri=" + urllib.parse.quote(link, safe=""))
    assert status == 200 and jobs(env)[res["ids"][0]]["url"] == link, res


def test_too_many_reaches_the_tv_after_a_refusal(env):
    from collections import Counter
    before = Counter(notices(env))
    urls = [env.url("f", "nope.pkg")] + [env.url("f") for _ in range(16)]
    api(env, "POST", "/api/install", json.dumps({"urls": urls, "notify": True}))
    time.sleep(0.3)
    new = list((Counter(notices(env)) - before).elements())
    assert any("16 links" in l for l in new), new


def test_links_are_ascii_in_the_job_list(env):
    # Raw non-ASCII in a JSON body is put back as %XX before anyone sees it.
    link = env.url("f") + "\u00e7"
    status, res = api(env, "POST", "/api/install", json.dumps({"url": link}))
    assert status == 200, res
    _, _, data = request(env, "GET", "/api/jobs/%d" % res["ids"][0])
    data.decode("ascii")
    assert json.loads(data)["url"].endswith("%C3%A7"), data


def with_debrid(env, fn):
    status, res = api(env, "POST", "/api/debrid", json.dumps({"token": RD_TOKEN}))
    assert status == 200, res
    try:
        fn()
    finally:
        api(env, "POST", "/api/debrid", json.dumps({"token": ""}))


def test_debrid_refusal_falls_back_to_the_link(env):
    # A link on a listed host that is direct already (a Dropbox or MediaFire
    # file link) still installs when Real-Debrid will not take it.
    def run():
        link = f"http://hoster.test:{env.files_port}/f/game.pkg#n={next(env.counter)}"
        status, res = api(env, "POST", "/api/install", link)
        assert status == 200 and res["ok"], res
        job = jobs(env)[res["ids"][0]]
        assert job["url"] == link and "debrid" not in job, job
    with_debrid(env, run)


def test_debrid_same_link_twice_at_once(env):
    import threading
    def run():
        link = f"http://hoster.test/slow/game.pkg#n={next(env.counter)}"
        out = []
        ts = [threading.Thread(target=lambda: out.append(api(env, "POST", "/api/install", link)))
              for _ in range(2)]
        for t in ts: t.start()
        for t in ts: t.join()
        ids = {res["ids"][0] for status, res in out if status == 200}
        assert len(ids) == 1, out
    with_debrid(env, run)


def test_debrid_link_back_at_blep_is_refused(env):
    def run():
        status, res = api(env, "POST", "/api/install", f"http://hoster.test/self/{env.port}")
        assert status == 400 and res["code"] == "debrid", res
    with_debrid(env, run)


def test_lan_links_do_not_wait_for_a_silent_debrid(env):
    # A token is saved but Real-Debrid never answers: links to hosts that can
    # never be hosters (an address, a one-word name, .local, .arpa) go on at
    # once instead of waiting for the host list.
    import threading
    hole = socket.socket(); hole.bind(("127.0.0.1", 0)); hole.listen(16)
    held = []
    def accept():
        while True:
            try:
                held.append(hole.accept()[0])
            except OSError:
                return
    threading.Thread(target=accept, daemon=True).start()
    state = tempfile.mkdtemp(prefix="blep-silent-", dir=env.tmp)
    with open(os.path.join(state, "debrid"), "w") as f:
        f.write("real-debrid\n" + RD_TOKEN + "\ntester\npremium\n")
    port = free_port()
    proc = env.spawn([env.binary, str(port)], "blep-silent", extra_env={
        "TMPDIR": state,
        "BLEP_DEBRID_API": f"http://127.0.0.1:{hole.getsockname()[1]}/rest/1.0"})
    try:
        wait_port(port)
        start = time.time()
        status, _, data = request(env, "POST", "/api/install", env.url("f"), port=port)
        assert status == 200 and time.time() - start < 5, (status, data, time.time() - start)
    finally:
        proc.terminate()
        hole.close()


def test_links_of_exactly_the_limit_after_encoding(env):
    # 2044 bytes sent, 2048 once the c-cedilla is %C3%A7: too long, refused
    # rather than cut short after the check.
    base = f"http://127.0.0.1:{env.files_port}/f/game.pkg?"
    link = base + "a" * (2042 - len(base)) + "\u00e7"
    assert len(link.encode()) == 2044
    status, res = api(env, "POST", "/api/install", json.dumps({"url": link}))
    assert status == 400 and res["code"] == "bad_url", res



# ---- the clock ---------------------------------------------------------------

def ntp_time(t):
    return struct.pack("!II", (int(t) + 2208988800) & 0xFFFFFFFF,
                       int((t - int(t)) * 2**32))


class FakeNtp:
    """An SNTP server on UDP. kind says how it answers: "good" with the true
    time plus ahead seconds, "client" in mode 3, "unsynced" with leap
    indicator 3, "stranger" with another request's originate timestamp,
    "noreceive" without a receive timestamp, "slow" 1.3 s late (as a slow
    network would), "silent" not at all."""

    def __init__(self, kind="good", ahead=100.0):
        self.kind, self.ahead, self.requests = kind, ahead, 0
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.bind(("127.0.0.1", 0))
        self.sock.settimeout(0.2)
        self.name = "127.0.0.1:%d" % self.sock.getsockname()[1]
        self.stop = False
        threading.Thread(target=self.serve, daemon=True).start()

    def serve(self):
        while not self.stop:
            try:
                data, peer = self.sock.recvfrom(512)
            except socket.timeout:
                continue
            except OSError:
                return
            self.requests += 1
            if self.kind == "silent" or len(data) != 48:
                continue
            leap, mode, origin = 0, 4, data[40:48]
            if self.kind == "client":
                mode = 3
            elif self.kind == "unsynced":
                leap = 3
            elif self.kind == "stranger":
                origin = os.urandom(8)
            elif self.kind == "slow":
                time.sleep(1.3)
            now = time.time() + self.ahead
            received = bytes(8) if self.kind == "noreceive" else ntp_time(now)
            self.sock.sendto(
                struct.pack("!BBbbII4s", (leap << 6) | (4 << 3) | mode, 2, 4,
                            -20, 0, 0, b"TEST")
                + ntp_time(now) + origin + received + ntp_time(now), peer)

    def close(self):
        self.stop = True


def with_clock_servers(env, name, servers, fn):
    """Runs fn(port, log) against a blep that asks servers (FakeNtp or
    "host:port") for the time."""
    port = free_port()
    names = [s if isinstance(s, str) else s.name for s in servers]
    proc = env.spawn([env.binary, str(port)], name,
                     extra_env={"BLEP_NTP_SERVERS": ",".join(names)})
    try:
        wait_port(port)
        fn(port, lambda: open(os.path.join(env.tmp, name + ".log"),
                              errors="replace").read())
    finally:
        proc.terminate()
        proc.wait(timeout=5)
        for s in servers:
            if not isinstance(s, str):
                s.close()


def clock_logged(text, pattern):
    """The number in the one line of the log that matches pattern."""
    found = re.findall(pattern, text)
    assert len(found) == 1, (pattern, text)
    return int(found[0])


def checked_clock(env, port, timeout=15):
    end = time.time() + timeout
    while True:
        _, _, data = request(env, "GET", "/api/clock", port=port)
        res = json.loads(data)
        if res["checked"] is not None:
            return res
        if time.time() > end:
            raise AssertionError(f"the clock was not checked: {res}")
        time.sleep(0.2)


def test_clock_without_servers_is_not_checked(env):
    # The desktop build asks no NTP server unless a test names one.
    status, res = api(env, "GET", "/api/clock")
    assert status == 200 and res == {
        "checked": None, "server": None, "offset_ms": None, "set": False,
        "offset_after_ms": None, "error": None}, res
    assert "clock-sync" in api(env, "GET", "/api")[1]["features"]
    assert "/api/clock" in api(env, "GET", "/api/openapi.json")[1]["paths"]
    status, res = api(env, "POST", "/api/clock")
    assert status == 405, res


def test_clock_is_set_from_ntp(env):
    ntp = FakeNtp("good", ahead=100)

    def run(port, log):
        res = checked_clock(env, port)
        assert res["server"] == ntp.name and res["set"] is True, res
        assert abs(res["offset_ms"] - 100000) < 1000, res
        # asked again after setting: the simulated clock took the time
        assert abs(res["offset_after_ms"]) < 1000 and res["error"] is None, res
        assert abs(res["checked"] - (time.time() + 100)) < 10, res
        assert ntp.requests == 2, ntp.requests
        # The offset may come out a millisecond either side of 100 s.
        text = log()
        assert text.count("notify: blep: clock was") == 1, text
        slow = clock_logged(text, r"notify: blep: clock was (\d+) s slow, "
                                  r"set from " + re.escape(ntp.name) + "\n")
        assert slow == 100, text
        shift = clock_logged(text, r"simulated clock set: ([+-]\d+) ms")
        assert abs(shift - 100000) < 1000, text
    with_clock_servers(env, "blep-clock-set", [ntp], run)


def test_clock_skips_bad_answers(env):
    bad = [FakeNtp(kind) for kind in ("client", "unsynced", "stranger",
                                      "noreceive", "slow")]
    good = FakeNtp("good", ahead=-50)

    def run(port, log):
        res = checked_clock(env, port)
        assert res["server"] == good.name and res["set"] is True, res
        assert abs(res["offset_ms"] + 50000) < 1000, res
        assert abs(res["offset_after_ms"]) < 1000 and res["error"] is None, res
        assert [b.requests for b in bad] == [1] * 5, [b.requests for b in bad]
        text = log()
        for why in ("not a server's answer (mode 3)",
                    "the server is not synchronized",
                    "not an answer to this request",
                    "the answer has no time",
                    "the round trip took 13"):
            assert why in text, (why, text)
        assert text.count("notify: blep: clock was") == 1, text
        fast = clock_logged(text, r"notify: blep: clock was (\d+) s fast, "
                                  r"set from " + re.escape(good.name) + "\n")
        assert fast == 50, text
    with_clock_servers(env, "blep-clock-skip", bad + [good], run)


def test_clock_close_enough_is_left_alone(env):
    ntp = FakeNtp("good", ahead=0.5)

    def run(port, log):
        res = checked_clock(env, port)
        assert res["server"] == ntp.name and res["set"] is False, res
        assert 0 < res["offset_ms"] < 1500 and res["error"] is None, res
        assert res["offset_after_ms"] is None and ntp.requests == 1, res
        text = log()
        assert "notify: blep: clock" not in text and "simulated clock set" not in text, text
    with_clock_servers(env, "blep-clock-close", [ntp], run)


def test_clock_without_an_answer_is_left_alone(env):
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.bind(("127.0.0.1", 0))
        closed = "127.0.0.1:%d" % s.getsockname()[1]
    silent = FakeNtp("silent")

    def run(port, log):
        res = checked_clock(env, port)
        assert res["set"] is False and res["server"] is None, res
        assert res["offset_ms"] is None and res["offset_after_ms"] is None, res
        assert res["error"].startswith("no server answered: " + closed + ": "), res
        assert f"; {silent.name}: no answer in 2 s" in res["error"], res
        assert silent.requests == 1, silent.requests
        text = log()
        assert "notify: blep: clock" not in text and "simulated clock set" not in text, text
    with_clock_servers(env, "blep-clock-none", [closed, silent], run)


TESTS = [v for k, v in list(globals().items()) if k.startswith("test_")]


def main():
    if len(sys.argv) != 2:
        print(__doc__)
        return 2
    env = Env(sys.argv[1])
    failed = 0
    try:
        for test in TESTS:
            start = time.time()
            try:
                test(env)
            except Exception as e:   # report every test, then fail at the end
                failed += 1
                print(f"FAIL {test.__name__}: {type(e).__name__}: {e}")
            else:
                print(f"ok   {test.__name__} ({time.time() - start:.1f}s)")
    finally:
        if failed:
            log = os.path.join(env.tmp, "blep.log")
            if os.path.exists(log):
                print("---- blep log (tail) ----")
                print(open(log, errors="replace").read()[-3000:])
        env.close()
    print(f"{len(TESTS) - failed}/{len(TESTS)} passed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
