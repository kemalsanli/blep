#!/usr/bin/env python3
"""Review tests for blep: protocol edges the first suite does not cover.

Every test whose name starts with test_bug_ failed on the baseline
(681b12f) and pins the behaviour expected from a daemon that must never
hang, mis-handle a request or lose track of a package. The others are
regression tests for behaviour that is right today (the relay under a
real downloader's traffic pattern, the job table when it is full).

    python3 tests/test_review.py ./blep-host
"""

import http.client
import json
import os
import socket
import subprocess
import sys
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from test_host import (PKG_SIZE, ROOT, Env, api, free_port, jobs, request,  # noqa: E402
                       wait_job, wait_port)

CHUNK = 16 * 1024 * 1024
BAD_LINK = b"http://a b/pkg.pkg\n"   # valid prefix, rejected by url_check: no job


# ---- helpers -------------------------------------------------------------------

def read_response(s, has_body=True):
    """Reads one HTTP response from s. Returns (status, headers, body, extra).

    body has exactly Content-Length bytes (or everything until EOF when the
    response has no length); extra holds bytes read beyond the body."""
    buf = b""
    while b"\r\n\r\n" not in buf:
        c = s.recv(65536)
        if not c:
            raise EOFError("connection closed before the head ended: %r" % buf[:80])
        buf += c
    head, body = buf.split(b"\r\n\r\n", 1)
    lines = head.decode("latin1").split("\r\n")
    status = int(lines[0].split()[1])
    headers = {}
    for line in lines[1:]:
        k, v = line.split(":", 1)
        headers[k.strip().lower()] = v.strip()
    if not has_body:
        return status, headers, b"", body
    if "content-length" in headers:
        want = int(headers["content-length"])
        while len(body) < want:
            c = s.recv(1 << 20)
            if not c:
                raise EOFError("connection closed early: %d of %d bytes" % (len(body), want))
            body += c
        return status, headers, body[:want], body[want:]
    while True:
        c = s.recv(1 << 20)
        if not c:
            break
        body += c
    return status, headers, body, b""


def _answered(data):
    """True once data holds whole responses and the last one said
    keep-alive: an idle keep-alive connection is only closed after 15 s."""
    pos = 0
    while True:
        i = data.find(b"\r\n\r\n", pos)
        if i < 0:
            return False
        headers = {}
        for line in data[pos:i].split(b"\r\n")[1:]:
            k, v = line.split(b":", 1)
            headers[k.strip().lower()] = v.strip()
        if headers.get(b"connection", b"").lower() != b"keep-alive" or \
                b"content-length" not in headers:
            return False
        pos = i + 4 + int(headers[b"content-length"])
        if len(data) <= pos:
            return len(data) == pos


def talk(env, payload, timeout=3.0):
    """Sends payload (bytes, or a list of (bytes, seconds-to-wait-after)) and
    reads until the connection closes or the reply is complete. Returns
    (data, error)."""
    if isinstance(payload, bytes):
        payload = [(payload, 0)]
    s = socket.create_connection(("127.0.0.1", env.port), timeout=timeout)
    data = b""
    error = None
    try:
        for chunk, delay in payload:
            s.sendall(chunk)
            if delay:
                time.sleep(delay)
        while True:
            try:
                c = s.recv(65536)
            except socket.timeout:
                error = "still open after %.1fs" % timeout
                break
            if not c:
                break
            data += c
            if _answered(data):
                break
    except OSError as e:
        error = repr(e)
    finally:
        s.close()
    return data, error


def wait_idle(env, timeout=40):
    end = time.time() + timeout
    while time.time() < end:
        active = [j for j in jobs(env).values()
                  if j["state"] not in ("done", "handed", "failed")]
        if not active:
            return
        time.sleep(0.2)
    raise AssertionError("jobs never finished: %s" % active)


def relay_job(env, url):
    status, res = api(env, "POST", "/api/install",
                      json.dumps({"url": url, "route": "relay"}))
    assert status == 200, res
    import base64
    code = base64.urlsafe_b64encode(url.encode()).decode().rstrip("=")
    return res["ids"][0], "/relay/%s/package.pkg" % code


def get(s, path, more=""):
    s.sendall(("GET %s HTTP/1.1\r\nHost: 127.0.0.1\r\n%s\r\n" % (path, more)).encode())


def pkg(env):
    with open(os.path.join(env.pkg_dir, "game.pkg"), "rb") as f:
        return f.read()


# ---- HTTP: request handling bugs ------------------------------------------------

def test_bug_api_paths_with_query_string(env):
    """GET /api/jobs?x=1 answers 405: the router compares the whole target,
    so a cache-busting query string turns every API path into an error."""
    link = env.url("f", "My%20Game%20(EU).pkg")
    assert api(env, "GET", "/api?x=1")[0] == 200
    assert api(env, "GET", "/api/jobs?t=1700000000")[0] == 200
    assert api(env, "HEAD", "/api/jobs?x=1")[0] == 200
    assert api(env, "POST", "/api/clear?x=1")[0] == 200
    status, res = api(env, "POST", "/api/install?x=1", link)
    assert status == 200 and len(res["ids"]) == 1, res
    assert wait_job(env, res["ids"][0])["state"] == "done"


def test_bug_unknown_path_with_trailing_slash_is_not_405(env):
    """/api/ and /api/jobs/ are unknown resources; 405 says the method is
    wrong for a resource that exists."""
    assert request(env, "GET", "/api/")[0] == 404
    assert request(env, "GET", "/api/jobs/")[0] == 404


def test_bug_bare_lf_line_endings_are_answered(env):
    """A request with LF line endings never matches the CRLFCRLF head end:
    the daemon waits the full 15 s receive timeout and closes without a
    word (RFC 7230 3.5 lets a server accept bare LF)."""
    data, error = talk(env, b"GET /api HTTP/1.1\nHost: a\n\n", timeout=3.0)
    assert data.startswith(b"HTTP/1.1 200"), (data, error)


def test_bug_empty_lines_before_request_line(env):
    """RFC 7230 3.5: ignore empty lines received before the request-line.
    One is skipped by sscanf's whitespace skip; with two of them the head
    ends before the request-line and the answer is 400 "malformed"."""
    data, error = talk(env, b"\r\nGET /api HTTP/1.1\r\nHost: a\r\n\r\n")
    assert data.startswith(b"HTTP/1.1 200"), (data, error)
    data, error = talk(env, b"\r\n\r\nGET /api HTTP/1.1\r\nHost: a\r\n\r\n")
    assert data.startswith(b"HTTP/1.1 200"), (data, error)


def test_bug_chunked_request_body(env):
    """Transfer-Encoding: chunked is ignored. The POST is answered as if it
    had no body ("no link found"); on a keep-alive connection the chunked
    body is then parsed as a second request, so one request gets two
    responses."""
    url = env.url("f", "My%20Game%20(EU).pkg").encode()
    head = (b"POST /api/install HTTP/1.1\r\nHost: a\r\n"
            b"Content-Type: text/plain\r\nTransfer-Encoding: chunked\r\n")
    body = b"\r\n" + b"%x\r\n" % len(url) + url + b"\r\n0\r\n\r\n"
    for extra in (b"Connection: close\r\n", b""):   # plain, and keep-alive
        data, error = talk(env, head + extra + body, timeout=3.0)
        responses = data.split(b"HTTP/1.1 ")[1:]
        assert len(responses) == 1, ("one request, %d responses" % len(responses), data)
        status = int(responses[0][:3])
        if status == 200:
            assert b'"ids":[' in data and b'"ids":[]' not in data, data   # decoded, or...
        else:
            assert status in (411, 501) or b"chunk" in data.lower(), data   # ...refused clearly


def test_bug_expect_100_continue_is_answered(env):
    """A client that sends Expect: 100-continue waits for the interim
    response before sending its body; the daemon never sends it, so such
    clients stall for their timeout (measured: curl waits its 1 s)."""
    url = env.url("f", "My%20Game%20(EU).pkg")
    s = socket.create_connection(("127.0.0.1", env.port), timeout=1.0)
    try:
        s.sendall(("POST /api/install HTTP/1.1\r\nHost: a\r\n"
                   "Content-Type: text/plain\r\nContent-Length: %d\r\n"
                   "Expect: 100-continue\r\n\r\n" % len(url)).encode())
        first = b""
        try:
            first = s.recv(1024)
        except socket.timeout:
            pass
        s.sendall(url.encode())   # like curl: give up waiting, send anyway
        s.settimeout(5)
        rest = b""
        try:
            while True:
                c = s.recv(65536)
                if not c:
                    break
                rest += c
        except (socket.timeout, OSError):
            pass
    finally:
        s.close()
    assert first.startswith(b"HTTP/1.1 100"), (first, rest[:200])
    assert b"200 OK" in first + rest, (first, rest[:200])


def test_bug_connection_header_with_several_tokens(env):
    """`Connection: close, TE` is not compared as a list, so the close is
    ignored and the response promises keep-alive."""
    data, error = talk(env, b"GET /api HTTP/1.1\r\nHost: a\r\n"
                          b"Connection: close, TE\r\n\r\n", timeout=3.0)
    assert b"\r\nConnection: close\r\n" in data, (data, error)


def test_bug_options_ignores_connection_close(env):
    """The preflight reply is a fixed string: it carries no Connection
    header even when the client asked to close."""
    data, error = talk(env, b"OPTIONS /api/install HTTP/1.1\r\nHost: a\r\n"
                          b"Connection: close\r\n\r\n", timeout=3.0)
    assert data.startswith(b"HTTP/1.1 204") and b"\r\nConnection: close\r\n" in data, (data, error)


def test_bug_more_than_16_links_in_one_request_is_silently_cut(env):
    """add_one stops after LINKS_MAX links without setting an error, so the
    17th and later links vanish: the reply is ok:true with 16 ids and no
    error (the web page then clears the pasted links)."""
    wait_idle(env)
    links = [env.url("f", "My%20Game%20(EU).pkg")] * 20
    for body in ("\n".join(links), json.dumps({"urls": links})):
        status, res = api(env, "POST", "/api/install", body)
        assert status == 200, res
        if len(res["ids"]) < len(links):
            assert res.get("error"), "links beyond %d were dropped without an error" % len(res["ids"])
    wait_idle(env)


def test_bug_long_json_url_is_truncated_then_accepted(env):
    """json_get_string stops at 2047 characters and the shortened URL passes
    url_check: a job is created for a link nobody sent. The text path
    answers "the link is too long"."""
    url = "http://127.0.0.1:1/" + "a" * 2040 + ".pkg"
    for body in (json.dumps({"url": url}), json.dumps({"urls": [url]})):
        status, res = api(env, "POST", "/api/install", body)
        assert status == 400 and "long" in res["error"], (status, res)
    status, res = api(env, "POST", "/api/install", url)
    assert status == 400 and "long" in res["error"], (status, res)


def test_bug_json_url_keeps_surrounding_whitespace(env):
    """Text and raw bodies are trimmed before url_check; JSON bodies are
    not, so a trailing space or newline in the JSON string is refused."""
    url = env.url("f", "My%20Game%20(EU).pkg")
    status, res = api(env, "POST", "/api/install", json.dumps({"url": "  " + url + "\n"}))
    assert status == 200, res
    job = wait_job(env, res["ids"][0])
    assert job["state"] == "done" and job["url"] == url, job


# ---- raw line protocol ------------------------------------------------------------

def test_bug_raw_sixty_fifth_line_is_dropped_silently(env):
    """serve_raw returns after LINKS_MAX * 4 lines: the rest of the input is
    never read or answered. Lines 65+ are lost and, when their bytes are
    still unread at close(), the client sees a reset after the replies."""
    data, error = talk(env, BAD_LINK * 70, timeout=3.0)
    answered = data.count(b"\n")
    assert answered == 70, ("70 lines sent, %d answered" % answered, error)


def test_bug_raw_blank_lines_use_up_the_line_limit(env):
    """Empty lines return early from raw_line but still count towards the
    limit: 64 blank lines and the link after them get no reply at all."""
    data, error = talk(env, b"\n" * 64 + BAD_LINK, timeout=3.0)
    assert data.startswith(b"ERR "), (data, error)


def test_bug_raw_blank_line_then_pause_goes_to_http(env):
    """The protocol is picked from the first read: when that read holds
    only whitespace the connection is HTTP for good. A link sent after a
    short pause is never answered; the connection hangs for 15 s."""
    data, error = talk(env, [(b"\n", 0.5), (BAD_LINK, 0)], timeout=3.0)
    assert data.startswith(b"ERR "), (data, error)


def test_bug_non_http_garbage_gets_no_answer(env):
    """Bytes that are neither 'h' nor HTTP wait for a CRLFCRLF that never
    comes: 15 s of silence, then a close without a status line."""
    data, error = talk(env, b"\x00\x01\x02not http at all\n\n", timeout=3.0)
    assert data.startswith(b"HTTP/1.1 4"), (data, error)
    data, error = talk(env, b"\x00\x01\x02not http, one line only\n", timeout=3.0)
    assert data.startswith(b"HTTP/1.1 4"), (data, error)


def test_raw_edge_lines_are_handled(env):
    # CRLF, leading whitespace, NUL inside, a lone 'h', one byte at a time
    assert talk(env, ("  " + BAD_LINK.decode().strip() + "\r\n").encode())[0].startswith(b"ERR ")
    assert talk(env, BAD_LINK[:12] + b"\x00" + BAD_LINK[12:])[0].startswith(b"ERR ")
    assert talk(env, b"h")[0].startswith(b"ERR ")
    assert talk(env, [(bytes([b]), 0.01) for b in BAD_LINK])[0].startswith(b"ERR ")


def test_raw_half_closed_client_gets_the_reply(env):
    for payload in (BAD_LINK, BAD_LINK.strip()):
        s = socket.create_connection(("127.0.0.1", env.port), timeout=3)
        s.sendall(payload)
        s.shutdown(socket.SHUT_WR)
        data = b""
        while True:
            c = s.recv(4096)
            if not c:
                break
            data += c
        s.close()
        assert data.startswith(b"ERR "), (payload, data)


def test_raw_oversized_line_gets_its_error(env):
    data, error = talk(env, b"http://a/" + b"x" * 9000 + b"\n", timeout=3.0)
    assert data.startswith(b"ERR the link is too long"), (data, error)


# ---- relay: driven like the console's downloader ----------------------------------

def test_relay_sequential_ranges_over_one_connection(env):
    data = pkg(env)
    jid, path = relay_job(env, env.url("f"))
    s = socket.create_connection(("127.0.0.1", env.port), timeout=30)
    try:
        pos = 0
        while pos < len(data):
            last = min(pos + CHUNK, len(data)) - 1
            get(s, path, "Range: bytes=%d-%d\r\n" % (pos, last))
            status, headers, body, extra = read_response(s)
            assert status == 206, status
            assert headers["content-length"] == str(last - pos + 1), headers
            assert headers["content-range"] == "bytes %d-%d/%d" % (pos, last, len(data)), headers
            assert headers["connection"] == "keep-alive", headers
            assert body == data[pos:last + 1] and not extra, (pos, last, len(body), len(extra))
            pos = last + 1
    finally:
        s.close()
    assert wait_job(env, jid)["state"] == "done"


def test_relay_parallel_range_connections(env):
    data = pkg(env)
    jid, path = relay_job(env, env.url("f"))
    errors = []

    def worker(k):
        try:
            s = socket.create_connection(("127.0.0.1", env.port), timeout=60)
            try:
                for r in range(4):
                    a = ((k * 4 + r) * 1000003) % (len(data) - 4000000)
                    b = a + 3 * 1024 * 1024
                    get(s, path, "Range: bytes=%d-%d\r\n" % (a, b))
                    status, headers, body, extra = read_response(s)
                    assert (status, body, extra) == (206, data[a:b + 1], b""), (k, r, status, len(body))
            finally:
                s.close()
        except Exception as e:   # reported in the main thread
            errors.append((k, repr(e)))

    threads = [threading.Thread(target=worker, args=(k,)) for k in range(6)]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    assert not errors, errors


def test_curl_reads_ranges_over_keep_alive(env):
    data = pkg(env)
    jid, path = relay_job(env, env.url("f"))
    url = "http://127.0.0.1:%d%s" % (env.port, path)
    parts = [(0, 1048575), (1048576, 2097151), (2097152, 3145727), (3145728, len(data) - 1)]
    argv = ["curl", "-s", "--max-time", "60"]
    for i, (a, b) in enumerate(parts):
        if i:
            argv.append("--next")
        argv += ["-o", os.path.join(env.tmp, "curl%d" % i), "-r", "%d-%d" % (a, b),
                 "-w", "%{http_code}:%{num_connects} ", url]
    p = subprocess.run(argv, capture_output=True, text=True, timeout=90)
    assert p.returncode == 0, p.stderr
    codes = p.stdout.split()
    assert codes == ["206:1"] + ["206:0"] * 3, codes   # one connection, four requests
    for i, (a, b) in enumerate(parts):
        with open(os.path.join(env.tmp, "curl%d" % i), "rb") as f:
            assert f.read() == data[a:b + 1], i


def test_relay_head_then_get_over_keep_alive(env):
    data = pkg(env)
    jid, path = relay_job(env, env.url("f"))
    s = socket.create_connection(("127.0.0.1", env.port), timeout=30)
    try:
        s.sendall(("HEAD %s HTTP/1.1\r\nHost: 127.0.0.1\r\nRange: bytes=0-99\r\n\r\n" % path).encode())
        status, headers, body, extra = read_response(s, has_body=False)
        assert (status, headers["content-length"], headers["content-range"]) == \
            (206, "100", "bytes 0-99/%d" % len(data)), headers
        assert not extra, extra[:40]
        get(s, path, "Range: bytes=0-99\r\n")
        status, headers, body, extra = read_response(s)
        assert (status, body) == (206, data[:100]) and not extra, (status, len(body), len(extra))
    finally:
        s.close()


def test_relay_416_is_passed_through(env):
    data = pkg(env)
    jid, path = relay_job(env, env.url("f"))
    s = socket.create_connection(("127.0.0.1", env.port), timeout=30)
    try:
        get(s, path, "Range: bytes=%d-\r\n" % (len(data) + 10))
        status, headers, body, extra = read_response(s)
        assert status == 416, status
        assert headers["content-range"] == "bytes */%d" % len(data), headers
        assert headers["content-length"] == str(len(body)) and not extra, headers
        get(s, path, "Range: bytes=0-9\r\n")   # the connection is still usable
        status, headers, body, extra = read_response(s)
        assert (status, body) == (206, data[:10]), status
    finally:
        s.close()


def test_bug_relay_claims_range_support_upstream_lacks(env):
    """When the upstream ignores Range (200 for a ranged request) the relay
    still adds Accept-Ranges: bytes, inviting the downloader to keep
    asking for ranges that will never be honoured."""
    data = pkg(env)
    jid, path = relay_job(env, env.url("norange"))
    s = socket.create_connection(("127.0.0.1", env.port), timeout=30)
    try:
        get(s, path, "Range: bytes=0-99\r\n")
        status, headers, body, extra = read_response(s)
        assert (status, body) == (200, data), (status, len(body))
        assert "accept-ranges" not in headers, headers
    finally:
        s.close()


def test_relay_upstream_without_content_length(env):
    data = pkg(env)
    jid, path = relay_job(env, env.url("nolen"))
    s = socket.create_connection(("127.0.0.1", env.port), timeout=30)
    try:
        get(s, path, "Range: bytes=0-16777215\r\n")
        status, headers, body, extra = read_response(s)
        assert status == 200 and "content-length" not in headers, headers
        assert headers["connection"] == "close", headers
        assert body == data, (len(body), len(data))
    finally:
        s.close()


def test_relay_upstream_dying_mid_body(env):
    """The upstream promises the whole file but closes after 1 MiB: the
    relay must end the connection there, not leave the downloader waiting
    or keep the connection for a next request."""
    jid, path = relay_job(env, env.url("short"))
    s = socket.create_connection(("127.0.0.1", env.port), timeout=30)
    try:
        get(s, path, "Range: bytes=0-16777215\r\n")
        raised = None
        try:
            status, headers, body, extra = read_response(s)
        except EOFError as e:
            raised, body = e, b""
        assert raised is not None, "a %d-byte body arrived complete" % len(body)
        assert "1048576 of" in str(raised), str(raised)
        s.settimeout(3)
        assert s.recv(100) == b""   # closed, and nothing follows
    finally:
        s.close()


def test_relay_refuses_methods_other_than_get_and_head(env):
    for method in ("POST", "PUT", "DELETE", "OPTIONS"):
        if method == "OPTIONS":
            continue   # the preflight is answered for every path
        status, _, _ = request(env, method, "/relay/1/package.pkg", "x")
        assert status == 405, (method, status)


# ---- job table ------------------------------------------------------------------------

def test_full_table_refuses_extra_links_and_recovers(env):
    wait_idle(env)
    accepted, refused = [], []
    for _ in range(3):
        links = [env.url("f") for _ in range(16)]   # distinct: one job each
        status, res = api(env, "POST", "/api/install", "\n".join(links))
        if status == 400:          # every link refused: nothing was added
            refused.append(res.get("error"))
            continue
        assert status == 200, res
        accepted += res["ids"]
        if len(res["ids"]) < 16:
            refused.append(res.get("error"))
    assert len(accepted) == 32, len(accepted)   # JOBS_MAX
    assert refused and all(refused), refused    # the rest got a reason, not silence
    listed = jobs(env)
    assert sorted(listed) == sorted(accepted), sorted(listed)
    wait_idle(env)
    status, res = api(env, "POST", "/api/install", env.url("f"))
    assert status == 200 and res["ids"][0] not in accepted, res   # a finished slot was reused
    assert wait_job(env, res["ids"][0])["state"] == "done"


def test_jobs_are_listed_newest_first(env):
    status, res = api(env, "POST", "/api/install",
                      "\n".join([env.url("f", "My%20Game%20(EU).pkg")
                                 for _ in range(3)]))
    assert status == 200 and len(res["ids"]) == 3, res
    ids = res["ids"]
    listed = [j["id"] for j in api(env, "GET", "/api/jobs")[1]["jobs"]]
    assert listed[:3] == sorted(ids, reverse=True), listed[:3]
    for i in ids:
        wait_job(env, i)


def test_clear_keeps_active_jobs(env):
    status, res = api(env, "POST", "/api/install", "\n".join([env.url("f")] * 2))
    assert status == 200 and len(res["ids"]) == 2, res
    ids = res["ids"]
    assert api(env, "POST", "/api/clear")[0] == 200
    still = set(jobs(env))
    assert set(ids) <= still, (ids, sorted(still))
    for i in ids:
        assert wait_job(env, i)["state"] == "done"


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
                print(open(log, errors="replace").read()[-2000:])
        env.close()
    print(f"{len(TESTS) - failed}/{len(TESTS)} passed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
