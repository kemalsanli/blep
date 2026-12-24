#!/usr/bin/env python3
"""Tests for blep's own HTTPS client (src/tls.c, src/http.c) and for the
Real-Debrid calls that go through it, run against the desktop build.

A certificate authority and a set of server certificates are made with the
openssl command into the test's temporary directory: a good one, and ones
that must be refused (another name, expired, not valid yet, self-signed,
from an authority blep does not know). tools/testserver.py serves each on
its own TLS port and logs whether a request, and an Authorization header,
ever arrived.

    python3 tests/test_tls.py ./blep-host build/host/httpc
"""

import calendar
import hashlib
import http.client
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import urllib.parse
import threading
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
NAME = "rd.blep.test"            # what the good certificates are issued for
OTHER = "other.blep.test"        # another name for this computer
TOKEN = "goodtoken123"
PKG_SIZE = 3 * 1024 * 1024 + 123
REFUSED = "certificate could not be checked"
YEAR_2001 = calendar.timegm((2001, 9, 9, 0, 0, 0))
YEAR_2099 = calendar.timegm((2099, 6, 1, 0, 0, 0))

OPENSSL_CNF = """
[req]
distinguished_name = dn
prompt = no
[dn]
CN = unused
[v3_ca]
basicConstraints = critical,CA:TRUE
keyUsage = critical,keyCertSign,cRLSign
subjectKeyIdentifier = hash
[leaf]
basicConstraints = CA:FALSE
keyUsage = critical,digitalSignature,keyEncipherment
extendedKeyUsage = serverAuth
subjectAltName = DNS:rd.blep.test
[leaf_other]
basicConstraints = CA:FALSE
keyUsage = critical,digitalSignature,keyEncipherment
extendedKeyUsage = serverAuth
subjectAltName = DNS:other.blep.test
[ca]
default_ca = ca_default
[ca_default]
dir = {dir}
database = {dir}/index.txt
new_certs_dir = {dir}/issued
serial = {dir}/serial
default_md = sha256
policy = any_name
unique_subject = no
[any_name]
commonName = supplied
"""


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def wait_port(port, timeout=20.0):
    end = time.time() + timeout
    while time.time() < end:
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=0.5):
                return
        except OSError:
            time.sleep(0.05)
    raise RuntimeError(f"nothing listening on {port}")


class Certs:
    """A test authority and the certificates the servers show."""

    def __init__(self, folder):
        self.dir = folder
        os.makedirs(os.path.join(folder, "issued"))
        open(os.path.join(folder, "index.txt"), "w").close()
        with open(os.path.join(folder, "serial"), "w") as f:
            f.write("1000\n")
        self.cnf = os.path.join(folder, "openssl.cnf")
        with open(self.cnf, "w") as f:
            f.write(OPENSSL_CNF.format(dir=folder))
        self.authority("ca", "blep test CA")
        self.authority("ca2", "an authority blep does not know")
        self.authority("ca-ec", "blep test CA (EC)", ec=True)
        self.leaf("good", "ca")
        self.leaf("other-name", "ca", ext="leaf_other")
        self.leaf("unknown-ca", "ca2")
        self.leaf("ec", "ca-ec", ec=True)
        self.leaf("expired", "ca", dates=("20200101000000Z", "20200102000000Z"))
        self.leaf("future", "ca", dates=("20990101000000Z", "20991231000000Z"))
        # self-signed, for the right name
        self.run("req", "-x509", "-newkey", "rsa:2048", "-nodes", "-sha256",
                 "-keyout", self.path("self-signed.key"),
                 "-out", self.path("self-signed.pem"), "-days", "30",
                 "-subj", f"/CN={NAME}", "-config", self.cnf,
                 "-extensions", "leaf")
        # the test roots in one PEM file, and the RSA one as DER
        with open(self.path("roots.pem"), "w") as out:
            for name in ("ca", "ca-ec"):
                out.write(open(self.path(name + ".pem")).read())
        self.run("x509", "-in", self.path("ca.pem"), "-outform", "DER",
                 "-out", self.path("ca.der"))

    def path(self, name):
        return os.path.join(self.dir, name)

    def run(self, *args):
        subprocess.run(["openssl", *args], check=True, capture_output=True,
                       cwd=self.dir)

    def key_args(self, ec):
        if ec:
            return ["-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:prime256v1"]
        return ["-newkey", "rsa:2048"]

    def authority(self, name, cn, ec=False):
        self.run("req", "-x509", *self.key_args(ec), "-nodes", "-sha256",
                 "-keyout", self.path(name + ".key"),
                 "-out", self.path(name + ".pem"), "-days", "36500",
                 "-subj", f"/CN={cn}", "-config", self.cnf,
                 "-extensions", "v3_ca")   # outlives the 2099 test

    def leaf(self, name, ca, ext="leaf", dates=None, ec=False):
        self.run("req", "-new", *self.key_args(ec), "-nodes",
                 "-keyout", self.path(name + ".key"),
                 "-out", self.path(name + ".csr"),
                 "-subj", f"/CN={NAME}", "-config", self.cnf)
        if dates:
            self.run("ca", "-batch", "-notext", "-config", self.cnf,
                     "-cert", self.path(ca + ".pem"),
                     "-keyfile", self.path(ca + ".key"),
                     "-in", self.path(name + ".csr"),
                     "-out", self.path(name + ".pem"),
                     "-startdate", dates[0], "-enddate", dates[1],
                     "-extensions", ext)
        else:
            self.run("x509", "-req", "-sha256", "-in", self.path(name + ".csr"),
                     "-CA", self.path(ca + ".pem"),
                     "-CAkey", self.path(ca + ".key"), "-CAcreateserial",
                     "-out", self.path(name + ".pem"), "-days", "30",
                     "-extfile", self.cnf, "-extensions", ext)


# TLS ports of the test server: name -> (certificate, options)
SERVERS = {
    "good": ("good", ""),
    "tls12": ("good", ",tls1.2"),
    "tls13": ("good", ",tls1.3"),
    "chunked": ("good", ",chunked"),
    "ec": ("ec", ""),
    "other-name": ("other-name", ""),
    "expired": ("expired", ""),
    "future": ("future", ""),
    "self-signed": ("self-signed", ""),
    "unknown-ca": ("unknown-ca", ""),
}


class Env:
    def __init__(self, binary, httpc):
        self.binary = os.path.abspath(binary)
        self.httpc_bin = os.path.abspath(httpc)
        self.tmp = tempfile.mkdtemp(prefix="blep-tls-")
        self.procs = []
        self.count = 0
        self.certs = Certs(os.path.join(self.tmp, "certs"))
        self.pkg_dir = os.path.join(self.tmp, "pkgs")
        os.mkdir(self.pkg_dir)
        self.pkg = b"\x7fCNT" + os.urandom(PKG_SIZE - 4)
        with open(os.path.join(self.pkg_dir, "game.pkg"), "wb") as f:
            f.write(self.pkg)
        self.log = os.path.join(self.tmp, "requests.jsonl")
        self.arrivals = os.path.join(self.tmp, "arrivals.jsonl")
        self.plain = free_port()
        self.ports = {name: free_port() for name in SERVERS}
        argv = [sys.executable, "-I", os.path.join(ROOT, "tools", "testserver.py"),
                "--dir", self.pkg_dir, "--port", str(self.plain),
                "--bind", "127.0.0.1", "--log", self.log,
                "--arrivals", self.arrivals]
        for name, (cert, options) in SERVERS.items():
            argv += ["--tls", f"{self.ports[name]},{self.certs.path(cert + '.pem')},"
                              f"{self.certs.path(cert + '.key')}{options}"]
        self.spawn(argv, "files", {})
        for port in [self.plain, *self.ports.values()]:
            wait_port(port)
        self.hosts = (f"{NAME}=127.0.0.1,{OTHER}=127.0.0.1,"
                      "hoster.test=127.0.0.1")

    def spawn(self, argv, name, env):
        out = open(os.path.join(self.tmp, f"{name}.log"), "ab")
        p = subprocess.Popen(argv, stdout=out, stderr=subprocess.STDOUT,
                             env=dict(os.environ, **env))
        self.procs.append(p)
        return p

    def api_base(self, server):
        if server == "plain":
            return f"http://127.0.0.1:{self.plain}/rd/rest/1.0"
        return f"https://{NAME}:{self.ports[server]}/rd/rest/1.0"

    def url(self, server, path):
        if server == "plain":
            return f"http://127.0.0.1:{self.plain}{path}"
        return f"https://{NAME}:{self.ports[server]}{path}"

    def blep(self, server, ca="roots.pem", token=False, **extra):
        """Starts a blep whose Real-Debrid is the given test server."""
        self.count += 1
        state = os.path.join(self.tmp, f"state-{self.count}")
        os.mkdir(state)
        if token:   # as if the token had been saved by an earlier run
            with open(os.path.join(state, "debrid"), "w") as f:
                f.write(f"real-debrid\n{TOKEN}\ntester\npremium\n")
        env = {"TMPDIR": state, "BLEP_TEST_HOSTS": self.hosts,
               "BLEP_DEBRID_API": self.api_base(server)}
        if ca:
            env["BLEP_TEST_CA"] = self.certs.path(ca)
        env.update({k: str(v) for k, v in extra.items()})
        port = free_port()
        name = f"blep-{self.count}"
        proc = self.spawn([self.binary, str(port)], name, env)
        wait_port(port)
        return Blep(self, proc, port, os.path.join(self.tmp, name + ".log"))

    def httpc(self, *args, ca="roots.pem", **extra):
        env = dict(os.environ, BLEP_TEST_HOSTS=self.hosts, TMPDIR=self.tmp)
        if ca:
            env["BLEP_TEST_CA"] = self.certs.path(ca)
        env.update({k: str(v) for k, v in extra.items()})
        start = time.time()
        res = subprocess.run([self.httpc_bin, *map(str, args)], env=env,
                             capture_output=True, timeout=120)
        lines = [json.loads(l) for l in res.stdout.decode().splitlines()]
        for line in lines:
            line["wall"] = time.time() - start
        assert lines, res.stderr.decode()
        return lines

    def requests(self, server=None):
        """The requests that reached the test server, for one of its ports.
        The server writes each one down before it answers, so every request
        a finished client made is here."""
        if not os.path.exists(self.arrivals):
            return []
        port = self.plain if server == "plain" else self.ports.get(server)
        with open(self.arrivals) as f:
            entries = [json.loads(line) for line in f]
        return [e for e in entries if server is None or e["port"] == port]

    def failed_handshakes(self, server, timeout=5.0):
        """The server logs a failed handshake after the client has left."""
        end = time.time() + timeout
        while True:
            found = []
            if os.path.exists(self.log):
                with open(self.log) as f:
                    found = [e for e in map(json.loads, f) if "tls_error" in e
                             and e["port"] == self.ports[server]]
            if found or time.time() > end:
                return found
            time.sleep(0.05)

    def close(self):
        for p in self.procs:
            if p.poll() is None:
                p.terminate()
                try:
                    p.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    p.kill()
        shutil.rmtree(self.tmp, ignore_errors=True)


class Blep:
    def __init__(self, env, proc, port, log):
        self.env, self.proc, self.port, self.log_path = env, proc, port, log

    def api(self, method, path, body=None):
        conn = http.client.HTTPConnection("127.0.0.1", self.port, timeout=30)
        conn.request(method, path, body=body)
        res = conn.getresponse()
        data = res.read()
        conn.close()
        return res.status, json.loads(data) if data else None

    def set_token(self, token=TOKEN):
        return self.api("POST", "/api/debrid", json.dumps({"token": token}))

    def install(self, link):
        return self.api("POST", "/api/install", json.dumps({"url": link}))

    def wait_job(self, job_id, timeout=30):
        end = time.time() + timeout
        while time.time() < end:
            job = self.api("GET", f"/api/jobs/{job_id}")[1]
            if job["state"] in ("done", "failed", "handed"):
                return job
            time.sleep(0.1)
        raise AssertionError(f"job {job_id} did not finish")

    def log(self):
        with open(self.log_path, errors="replace") as f:
            return f.read()

    def stop(self):
        self.proc.terminate()
        try:
            self.proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            self.proc.kill()

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.stop()


def no_request_reached(env, server):
    """Handshakes failed on that port and no request ever arrived there,
    so no Authorization header did."""
    assert env.failed_handshakes(server), "no handshake was even tried"
    assert env.requests(server) == [], env.requests(server)


# ---- the Real-Debrid calls over the checked client --------------------------

def test_verified_api_call(env):
    with env.blep("good") as b:
        status, res = b.set_token()
        assert status == 200 and res["configured"] and res["user"] == "tester", res
        calls = [e for e in env.requests("good") if e["path"].endswith("/user")]
        assert calls and all(e["tls"] and e["auth"] and e["http"] == "HTTP/1.1"
                             for e in calls), calls
        status, res = b.install("http://hoster.test/pkg/game.pkg")
        assert status == 200, res
        job = b.wait_job(res["ids"][0])
        assert job["state"] == "done" and job.get("debrid") is True, job
        log = b.log()
        assert "certificate verified" in log and "TLSv1." in log, log
        assert "(16 connections allowed)" in log, log
        assert "roots of" in log, log
        assert "verified-tls" in b.api("GET", "/api")[1]["features"]
        assert b.api("GET", "/api/debrid")[1]["tls"] == "verified"


def test_test_root_as_der(env):
    with env.blep("good", ca="ca.der") as b:
        status, res = b.set_token()
        assert status == 200 and res["configured"], res


def test_chunked_api_answers(env):
    with env.blep("chunked") as b:
        status, res = b.set_token()
        assert status == 200 and res["user"] == "tester", res
        status, res = b.install("http://hoster.test/pkg/game.pkg")
        assert status == 200, res
        assert b.wait_job(res["ids"][0])["state"] == "done"


def refused(env, server, words, **extra):
    """Setting a token must fail closed, and so must a saved token."""
    with env.blep(server, **extra) as b:
        status, res = b.set_token()
        assert status == 400 and res["code"] == "debrid", res
        assert REFUSED in res["error"] and words in res["error"], res
        assert b.api("GET", "/api/debrid")[1]["configured"] is False
    with env.blep(server, token=True, **extra) as b:
        assert b.api("GET", "/api/debrid")[1]["configured"] is True
        status, res = b.install("http://hoster.test/pkg/game.pkg")
        assert status == 400, res   # hoster.test itself serves no package
        # the refusal says why Real-Debrid was not asked
        assert REFUSED in res["error"] and words.split(";")[0] in res["error"], res
        assert "certificate refused" in b.log(), b.log()
    no_request_reached(env, server)
    return res


def test_another_name_is_refused(env):
    refused(env, "other-name", "issued for another name")


def test_expired_is_refused(env):
    refused(env, "expired", "expired; the console's date is 20")


def test_not_valid_yet_is_refused(env):
    refused(env, "future", "not valid yet; the console's date is 20")


def test_self_signed_is_refused(env):
    refused(env, "self-signed", "self-signed")


def test_unknown_authority_is_refused(env):
    refused(env, "unknown-ca", "not issued by a trusted authority")


def test_built_in_roots_decide_without_the_test_root(env):
    # Without BLEP_TEST_CA only Mozilla's roots count, and the test
    # authority is not one of them.
    before = len(env.requests("tls13"))
    with env.blep("tls13", ca=None) as b:
        status, res = b.set_token()
        assert status == 400 and REFUSED in res["error"], res
        assert "not issued by a trusted authority" in res["error"], res
    assert len(env.requests("tls13")) == before


def test_an_address_is_not_the_name(env):
    # The certificate names rd.blep.test, not 127.0.0.1.
    res = env.httpc(f"https://127.0.0.1:{env.ports['good']}/f/game.pkg")[0]
    assert res["rc"] == -5 and "another name" in res["err"], res


def test_without_tls_nothing_is_sent(env):
    # When blep's TLS client cannot be used, Real-Debrid is not called at
    # all: there is no unchecked path. (Also for the plain test service.)
    for server in ("good", "plain"):
        before = len(env.requests(server))
        with env.blep(server, BLEP_TEST_NO_TLS=1) as b:
            info = b.api("GET", "/api")[1]
            assert "verified-tls" not in info["features"], info
            state = b.api("GET", "/api/debrid")[1]
            assert state["tls"] == "unavailable" and state["tls_reason"], state
            status, res = b.set_token()
            assert status == 400 and res["code"] == "debrid", res
            assert "TLS client is not usable" in res["error"], res
            assert b.api("GET", "/api/debrid")[1]["configured"] is False
            assert "TLS: not usable" in b.log(), b.log()
        with env.blep(server, token=True, BLEP_TEST_NO_TLS=1) as b:
            status, res = b.install("http://hoster.test/pkg/game.pkg")
            assert status == 400 and "TLS client is not usable" in res["error"], res
        assert len(env.requests(server)) == before, env.requests(server)[before:]


def test_tls_start_is_tried_again_after_no_memory(env):
    # Out of memory when blep starts is not for ever: the start is tried
    # again after a pause (60 s; 400 ms here).
    with env.blep("good", BLEP_TEST_TLS_ALLOC_FAILS=1,
                  BLEP_TEST_TLS_RETRY_MS=400) as b:
        state = b.api("GET", "/api/debrid")[1]
        assert state["tls"] == "unavailable" and "memory" in state["tls_reason"], state
        assert "verified-tls" not in b.api("GET", "/api")[1]["features"]
        status, res = b.set_token()
        assert status == 400 and "TLS client is not usable" in res["error"], res
        time.sleep(0.6)
        status, res = b.set_token()
        assert status == 200 and res["configured"] and res["tls"] == "verified", res
        assert "verified-tls" in b.api("GET", "/api")[1]["features"]


def test_clock_before_the_build(env):
    # 2001: the console's clock is certainly wrong. The good certificate
    # was issued after the build and is accepted; one that expired before
    # the build is still refused.
    with env.blep("good", BLEP_TEST_NOW=YEAR_2001) as b:
        status, res = b.set_token()
        assert status == 200 and res["configured"], res
        assert "is before this build" in b.log(), b.log()
    with env.blep("expired", BLEP_TEST_NOW=YEAR_2001) as b:
        status, res = b.set_token()
        assert status == 400 and REFUSED in res["error"], res
        # ... and the refusal names the date it was checked against
        assert "expired; checked against the build's date 20" in res["error"], res
        assert "console's date" not in res["error"], res
    # ... and "not valid yet" is not held against a certificate then.
    res = env.httpc("--range", "bytes=0-9", env.url("future", "/f/game.pkg"),
                    BLEP_TEST_NOW=YEAR_2001)[0]
    assert res["rc"] == 0 and res["status"] == 206, res


def test_clock_after_the_build_is_believed(env):
    # 2099: later than the build, so it is used as it is. The good
    # certificate (30 days) has expired by then, and the one issued for
    # 2099 is valid.
    with env.blep("good", BLEP_TEST_NOW=YEAR_2099) as b:
        status, res = b.set_token()
        assert status == 400 and REFUSED in res["error"], res
        assert "expired; the console's date is 2099-06-01" in res["error"], res
    res = env.httpc("--range", "bytes=0-9", env.url("future", "/f/game.pkg"),
                    BLEP_TEST_NOW=YEAR_2099)[0]
    assert res["rc"] == 0 and res["status"] == 206, res


# ---- the client itself (through build/host/httpc) ---------------------------

def sha(data):
    return hashlib.sha256(data).hexdigest()


def test_tls_versions(env):
    for server, version in (("tls12", "TLSv1.2"), ("tls13", "TLSv1.3")):
        res = env.httpc(env.url(server, "/f/game.pkg"))[0]
        assert res["rc"] == 0 and res["tls"].startswith(version), res
        assert res["body"] == PKG_SIZE and res["sha256"] == sha(env.pkg), res


def test_ec_certificates(env):
    res = env.httpc("--range", "bytes=0-99", env.url("ec", "/f/game.pkg"))[0]
    assert res["rc"] == 0 and res["status"] == 206 and res["tls"], res
    assert res["sha256"] == sha(env.pkg[:100]), res


def test_range_requests(env):
    for server in ("plain", "good"):
        res = env.httpc("--range", "bytes=1000-70000",
                        env.url(server, "/f/game.pkg"))[0]
        assert res["rc"] == 0 and res["status"] == 206, res
        assert res["has_range"] and (res["first"], res["last"]) == (1000, 70000), res
        assert res["has_total"] and res["total"] == PKG_SIZE, res
        assert res["length"] == 69001 and res["body"] == 69001, res
        assert res["sha256"] == sha(env.pkg[1000:70001]), res
        assert res["accept_ranges"] == 1 and res["encoded"] == 0, res
    # past the end: the answer says how large the file is
    res = env.httpc("--range", f"bytes={PKG_SIZE}-",
                    env.url("good", "/f/game.pkg"))[0]
    assert res["status"] == 416 and not res["has_range"], res
    assert res["has_total"] and res["total"] == PKG_SIZE, res
    # a server that ignores Range answers 200 with everything
    res = env.httpc("--range", "bytes=5-9",
                    env.url("good", "/norange/game.pkg"))[0]
    assert res["status"] == 200 and not res["has_range"], res
    assert res["body"] == PKG_SIZE, res


def test_a_206_is_as_long_as_its_range(env):
    # A Real-Debrid download host answers bytes=0-0 with Content-Range
    # 0-0/total, the whole file's Content-Length, and the whole file. The
    # range is what counts, and such a connection is not used again.
    url = env.url("good", "/liar/game.pkg")
    for spec, first, last in (("bytes=0-0", 0, 0), ("bytes=10-4999", 10, 4999)):
        res, again = env.httpc("--keep", "--range", spec, url, url)
        assert res["rc"] == 0 and res["status"] == 206, res
        assert res["length"] == PKG_SIZE and res["body_length"] == last - first + 1, res
        assert res["body"] == last - first + 1 and res["read"] == 0, res
        assert res["sha256"] == sha(env.pkg[first:last + 1]), res
        assert res["reusable"] == 0 and again["reused"] == 0, (res, again)
        assert again["sha256"] == res["sha256"], again
    # an honest server: the lengths agree and the connection is kept
    res = env.httpc("--keep", "--range", "bytes=10-4999",
                    env.url("good", "/f/game.pkg"))[0]
    assert res["body_length"] == 4990 and res["reusable"] == 1, res


def test_head(env):
    res = env.httpc("--head", env.url("good", "/f/game.pkg"))[0]
    assert res["rc"] == 0 and res["status"] == 200 and res["body"] == 0, res
    assert res["length"] == PKG_SIZE, res


def test_receive_buffer_is_asked_for_and_reported(env):
    url = env.url("plain", "/f/game.pkg")
    plain = env.httpc("--range", "bytes=0-9", url)[0]
    big = env.httpc("--rcvbuf", 524288, "--range", "bytes=0-9", url)[0]
    most = 524288
    if os.path.exists("/proc/sys/net/core/rmem_max"):       # Linux gives no more than this
        with open("/proc/sys/net/core/rmem_max") as f:
            most = min(most, int(f.read()))
    assert big["rcvbuf"] >= most and big["rcvbuf"] != plain["rcvbuf"], (plain, big)


def test_redirects_only_when_asked(env):
    url = env.url("good", "/redirect2/game.pkg")
    res = env.httpc(url)[0]
    assert res["status"] == 302 and res["location"] == "/redirect/game.pkg", res
    assert res["redirects"] == 0, res
    res = env.httpc("--follow", 5, url)[0]
    assert res["status"] == 200 and res["redirects"] == 2, res
    assert res["url"] == env.url("good", "/f/game.pkg"), res
    assert res["sha256"] == sha(env.pkg), res
    res = env.httpc("--follow", 1, url)[0]
    assert res["rc"] == -8 and "too many redirects" in res["err"], res


def bounce(env, *hops):
    """An address on the first hop that redirects along the others."""
    url = hops[-1]
    for hop in reversed(hops[:-1]):
        url = hop + "/bounce?to=" + urllib.parse.quote(url, safe="")
    return url


def header_seen(env, *hops):
    """Follows the chain with an Authorization header; returns, per request
    that reached the server, whether the header was on it."""
    mark = len(env.requests())
    res = env.httpc("--follow", 5, "--header", "Authorization: Bearer secret",
                    bounce(env, *hops))[0]
    assert res["rc"] == 0 and res["status"] == 200, res
    assert res["redirects"] == len(hops) - 1, res
    return [e["auth"] for e in env.requests()[mark:]]


def test_a_header_stays_on_the_same_host(env):
    a = f"https://{NAME}:{env.ports['good']}"
    assert header_seen(env, a, a + "/f/game.pkg") == [True, True]


def test_a_header_does_not_follow_to_another_port(env):
    a = f"https://{NAME}:{env.ports['good']}"
    b = f"https://{NAME}:{env.ports['tls12']}"
    assert header_seen(env, a, b + "/f/game.pkg") == [True, False]


def test_a_header_does_not_follow_from_https_to_http(env):
    a = f"https://{NAME}:{env.ports['good']}"
    b = f"http://{NAME}:{env.plain}"   # the same host name
    assert header_seen(env, a, b + "/f/game.pkg") == [True, False]


def test_a_header_does_not_follow_to_another_host(env):
    a = f"https://{NAME}:{env.ports['good']}"
    b = f"http://{OTHER}:{env.plain}"
    assert header_seen(env, a, b + "/f/game.pkg") == [True, False]


def test_a_header_does_not_come_back_with_the_chain(env):
    # A -> B -> A: once the chain has left the host, the header is gone.
    a = f"https://{NAME}:{env.ports['good']}"
    b = f"http://{OTHER}:{env.plain}"
    assert header_seen(env, a, b, a + "/f/game.pkg") == [True, False, False]


def test_where_redirects_lead(env):
    def resolve(base, ref):
        out = subprocess.run([env.httpc_bin, "--resolve", base, ref],
                             capture_output=True, text=True).stdout.strip()
        return out
    base = "http://a/b/c/d;p?q"
    # RFC 3986, 5.4 (fragments are never sent, so they are dropped)
    for ref, want in (
            ("g", "http://a/b/c/g"), ("./g", "http://a/b/c/g"),
            ("g/", "http://a/b/c/g/"), ("/g", "http://a/g"),
            ("//g", "http://g"), ("?y", "http://a/b/c/d;p?y"),
            ("g?y", "http://a/b/c/g?y"), ("#s", "http://a/b/c/d;p?q"),
            ("g#s", "http://a/b/c/g"), ("", "http://a/b/c/d;p?q"),
            (".", "http://a/b/c/"), ("./", "http://a/b/c/"),
            ("..", "http://a/b/"), ("../g", "http://a/b/g"),
            ("../..", "http://a/"), ("../../g", "http://a/g"),
            ("../../../g", "http://a/g"), ("/./g", "http://a/g"),
            ("/../g", "http://a/g"), ("g.", "http://a/b/c/g."),
            ("..g", "http://a/b/c/..g"), ("./../g", "http://a/b/g"),
            ("g/./h", "http://a/b/c/g/h"), ("g/../h", "http://a/b/c/h"),
            ("g?y/./x", "http://a/b/c/g?y/./x"),
            ("https://x/a/../b%2F%2e%2e?k=%20", "https://x/b%2F%2e%2e?k=%20"),
            ("ftp://x/y", "(refused)"), ("data:text/plain,x", "(refused)")):
        assert resolve(base, ref) == want, (ref, resolve(base, ref), want)
    assert resolve("https://h:8443", "x?y") == "https://h:8443/x?y"
    assert resolve("https://h/p?q#f", "") == "https://h/p?q"
    out = subprocess.run([env.httpc_bin, "--split", "HTTPS://Api.Example.TEST:8443/P"],
                         capture_output=True, text=True).stdout.strip()
    assert out == "api.example.test 8443", out


def test_redirects_elsewhere_are_not_paths(env):
    for location in ("ftp://other.test/x", "data:text/plain,x", "javascript:1"):
        server = Scripted([b"HTTP/1.1 302 Found\r\nLocation: " + location.encode() +
                           b"\r\nContent-Length: 0\r\n\r\n"])
        try:
            res = env.httpc("--follow", 3, server.url)[0]
        finally:
            server.close()
        assert res["rc"] == -8 and "redirected" in res["err"], (location, res)


def test_keep_alive_uses_the_connection_again(env):
    url = env.url("good", "/f/game.pkg")
    first, second = env.httpc("--keep", "--range", "bytes=0-99", url, url)
    assert first["reused"] == 0 and first["reusable"] == 1, first
    assert second["reused"] == 1 and second["connect_ms"] == 0, second
    assert second["sha256"] == sha(env.pkg[:100]), second
    first, second = env.httpc("--range", "bytes=0-99", url, url)
    assert first["reusable"] == 0 and second["reused"] == 0, (first, second)
    # another host: a new connection
    first, second = env.httpc("--keep", "--range", "bytes=0-99", url,
                              env.url("plain", "/f/game.pkg"))
    assert second["reused"] == 0 and second["tls"] == "", second


def test_many_connections_at_once(env):
    res = env.httpc("--parallel", 16, "--range", "bytes=0-99999",
                    env.url("good", "/f/game.pkg"))
    assert len(res) == 16, res
    assert all(r["rc"] == 0 and r["sha256"] == sha(env.pkg[:100000]) for r in res), res


def test_posting_a_form(env):
    res = env.httpc("--header", f"Authorization: Bearer {TOKEN}", "--form",
                    "link=http%3A%2F%2Fhoster.test%2Fpkg%2Fgame.pkg",
                    env.url("chunked", "/rd/rest/1.0/unrestrict/link"))[0]
    assert res["rc"] == 0 and res["status"] == 200 and res["chunked"] == 1, res
    assert res["length"] == -1 and res["body"] > 50, res


def test_addresses_that_cannot_be_asked_for(env):
    for url in ("ftp://example.test/x", "http://user:pw@127.0.0.1/x",
                "http://127.0.0.1:99999/x", "http:///x", "https://[::1/x"):
        res = env.httpc(url)[0]
        assert res["rc"] == -9, (url, res)


def test_nothing_listening(env):
    res = env.httpc(f"http://127.0.0.1:{free_port()}/x")[0]
    assert res["rc"] == -3 and "cannot connect" in res["err"], res


class Scripted:
    """A server that answers every connection with fixed bytes, in pieces,
    then closes it or holds it open."""

    def __init__(self, pieces, hold=False, pause=0.0, repeat_last=False):
        self.pieces, self.hold, self.pause = pieces, hold, pause
        self.repeat_last = repeat_last
        self.sock = socket.socket()
        self.sock.bind(("127.0.0.1", 0))
        self.sock.listen(16)
        self.port = self.sock.getsockname()[1]
        self.url = f"http://127.0.0.1:{self.port}/x"
        self.conns = []
        self.heads = []    # what each client sent
        threading.Thread(target=self.accept, daemon=True).start()

    def accept(self):
        while True:
            try:
                conn = self.sock.accept()[0]
            except OSError:
                return
            self.conns.append(conn)
            threading.Thread(target=self.serve, args=(conn,), daemon=True).start()

    def serve(self, conn):
        try:
            data = b""
            while b"\r\n\r\n" not in data:
                more = conn.recv(4096)
                if not more:
                    break
                data += more
            self.heads.append(data)
            for piece in self.pieces:
                conn.sendall(piece)
                time.sleep(self.pause)
            while self.repeat_last:
                conn.sendall(self.pieces[-1])
                time.sleep(self.pause)
            if not self.hold:
                conn.close()
        except OSError:
            pass

    def close(self):
        self.sock.close()
        for conn in self.conns:
            try:
                conn.close()
            except OSError:
                pass


def scripted(env, pieces, *args, **kw):
    server = Scripted(pieces, **kw)
    try:
        return env.httpc(*args, server.url)[0]
    finally:
        server.close()


OK = b"HTTP/1.1 200 OK\r\n"


def test_bodies_in_every_framing(env):
    body = os.urandom(50000)
    # a length, the body arriving in the same packet as the head
    res = scripted(env, [OK + b"Content-Length: 50000\r\n\r\n" + body])
    assert res["rc"] == 0 and res["sha256"] == sha(body), res
    # no length: the body ends with the connection
    res = scripted(env, [OK + b"\r\n", body[:100], body[100:]], pause=0.02)
    assert res["rc"] == 0 and res["length"] == -1 and res["sha256"] == sha(body), res
    # chunked, cut into pieces at awkward places
    chunked = b""
    for i in range(0, len(body), 7001):
        piece = body[i:i + 7001]
        chunked += b"%X;ext=1\r\n%s\r\n" % (len(piece), piece)
    chunked += b"0\r\nTrailer: x\r\n\r\n"
    wire = OK + b"Transfer-Encoding: chunked\r\n\r\n" + chunked
    res = scripted(env, [wire[i:i + 997] for i in range(0, len(wire), 997)])
    assert res["rc"] == 0 and res["chunked"] and res["sha256"] == sha(body), res
    res = scripted(env, [wire[:3], wire[3:40], wire[40:41], wire[41:]], pause=0.02)
    assert res["rc"] == 0 and res["sha256"] == sha(body), res
    # an interim answer first
    res = scripted(env, [b"HTTP/1.1 100 Continue\r\n\r\n", OK +
                         b"Content-Length: 3\r\n\r\nabc"])
    assert res["rc"] == 0 and res["status"] == 200 and res["body"] == 3, res
    # bare line feeds
    res = scripted(env, [b"HTTP/1.0 200 OK\nContent-Length: 3\n\nabc"])
    assert res["rc"] == 0 and res["body"] == 3 and res["keep_alive"] == 0, res
    # nothing to read after these
    res = scripted(env, [b"HTTP/1.1 204 No Content\r\n\r\n"], hold=True)
    assert res["rc"] == 0 and res["status"] == 204 and res["read"] == 0, res


def test_answers_that_are_cut_or_wrong(env):
    # shorter than its Content-Length
    res = scripted(env, [OK + b"Content-Length: 100\r\n\r\n" + b"x" * 40])
    assert res["rc"] == 0 and res["read"] == -7 and res["body"] == 40, res
    # chunked, cut inside a chunk and before the last one
    res = scripted(env, [OK + b"Transfer-Encoding: chunked\r\n\r\n10\r\nabc"])
    assert res["read"] == -7, res
    res = scripted(env, [OK + b"Transfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n"])
    assert res["read"] == -7 and res["body"] == 3, res
    # not chunked coding at all
    for bad in (b"zz\r\nabc", b"3x\r\nabc\r\n0\r\n\r\n", b"3\r\nabcd\r\n0\r\n\r\n"):
        res = scripted(env, [OK + b"Transfer-Encoding: chunked\r\n\r\n" + bad])
        assert res["read"] == -8, (bad, res)
    # heads this client does not take
    for head in (b"HELLO\r\n\r\n",
                 b"HTTP/2 200\r\n\r\n",
                 OK + b"Content-Length: 5\r\nContent-Length: 6\r\n\r\n",
                 OK + b"Content-Length: -5\r\n\r\n",
                 OK + b"Content-Length: 99999999999999999999\r\n\r\n",
                 OK + b"Transfer-Encoding: gzip, chunked\r\n\r\n",
                 OK + b"Content-Range: bytes 5-2/10\r\n\r\n",
                 OK + b"Broken header line\r\n\r\n",
                 OK + b"X: " + b"a" * 20000 + b"\r\n\r\n",
                 b"HTTP/1.1 101 Switching Protocols\r\n\r\n",
                 b"HTTP/1.1 100 Continue\r\n\r\n" * 8 + OK + b"\r\n"):
        res = scripted(env, [head])
        assert res["rc"] == -8, (head[:60], res)
    # the connection closed before any answer
    res = scripted(env, [])
    assert res["rc"] == -7, res


def test_waits_end(env):
    # no answer at all
    res = scripted(env, [], "--io-ms", 300, hold=True)
    assert res["rc"] == -6 and res["wall"] < 3, res
    # a body that stops arriving
    res = scripted(env, [OK + b"Content-Length: 100\r\n\r\nabc"], "--io-ms", 300,
                   hold=True)
    assert res["rc"] == 0 and res["read"] == -6 and res["body"] == 3, res
    # a server that trickles for ever: the limit on the whole exchange
    res = scripted(env, [OK + b"Content-Length: 100000\r\n\r\n", b"x"],
                   "--io-ms", 5000, "--total-ms", 600, pause=0.05,
                   repeat_last=True)
    assert res["rc"] == 0 and res["read"] == -6 and res["wall"] < 3, res
    # a TLS handshake that never gets an answer
    hole = Scripted([], hold=True)
    try:
        res = env.httpc("--connect-ms", 400,
                        f"https://127.0.0.1:{hole.port}/x")[0]
    finally:
        hole.close()
    assert res["rc"] == -6 and res["wall"] < 3, res


def test_abort_from_another_thread(env):
    # while waiting for the answer
    res = scripted(env, [], "--abort-ms", 300, hold=True)
    assert res["rc"] == -7 and res["wall"] < 3, res
    # in the middle of a body
    res = scripted(env, [OK + b"Content-Length: 100\r\n\r\nabc"], "--abort-ms",
                   300, hold=True)
    assert res["rc"] == 0 and res["read"] == -7 and res["wall"] < 3, res
    # during a TLS handshake
    hole = Scripted([], hold=True)
    try:
        res = env.httpc("--abort-ms", 300, f"https://127.0.0.1:{hole.port}/x")[0]
    finally:
        hole.close()
    assert res["rc"] == -7 and res["wall"] < 3, res


def test_a_hostile_content_range(env):
    # A range as long as the address space must not become a negative
    # length: that turned the read limit into 2^64 and the body ran past
    # the caller's buffer.
    for span in (b"0-18446744073709551614/*", b"0-18446744073709551615/*",
                 b"0-9223372036854775807/*", b"5-9223372036854775812/*"):
        head = b"HTTP/1.1 206 Partial Content\r\nContent-Range: bytes " + span + b"\r\n\r\n"
        res = scripted(env, [head + b"A" * 9000, b"B" * 100000], pause=0.05)
        assert res["rc"] == -8, (span, res)
    # the largest length that still fits is taken for what it is
    res = scripted(env, [b"HTTP/1.1 206 Partial Content\r\nContent-Range: "
                         b"bytes 0-9223372036854775806/*\r\n\r\nabc"])
    assert res["rc"] == 0 and res["body_length"] == 9223372036854775807, res
    assert res["body"] == 3 and res["read"] == -7, res


def test_a_206_delivers_its_range_whatever_the_framing(env):
    def chunked(body):
        return (b"HTTP/1.1 206 Partial Content\r\nContent-Range: bytes 0-9/100\r\n"
                b"Transfer-Encoding: chunked\r\n\r\n%x\r\n%s\r\n0\r\n\r\n"
                % (len(body), body))
    res = scripted(env, [chunked(b"0123456789")], "--range", "bytes=0-9")
    assert res["rc"] == 0 and res["read"] == 0 and res["body"] == 10, res
    assert res["body_length"] == 10, res
    res = scripted(env, [chunked(b"01234")], "--range", "bytes=0-9")
    assert res["read"] == -8 and res["body"] <= 5, res     # ends early
    res = scripted(env, [chunked(b"0123456789abc")], "--range", "bytes=0-9")
    assert res["read"] == -8 and res["body"] <= 10, res    # goes on


def test_a_206_must_be_the_range_asked_for(env):
    def answer(span, n=10):
        return [b"HTTP/1.1 206 Partial Content\r\nContent-Range: bytes " + span +
                b"\r\nContent-Length: %d\r\n\r\n" % n + b"x" * n]
    res = scripted(env, answer(b"500-509/1000"), "--range", "bytes=500-509")
    assert res["rc"] == 0 and res["body"] == 10, res
    for asked, span in (("bytes=0-9", b"500-509/1000"), ("bytes=0-9", b"0-8/1000"),
                        ("bytes=0-9", b"1-10/1000"), ("bytes=5-", b"6-999/1000"),
                        ("bytes=5-", b"5-99/1000")):
        res = scripted(env, answer(span), "--range", asked)
        assert res["rc"] == -8 and "range" in res["err"], (asked, span, res)
    # a 206 without Content-Range does not say what it is
    res = scripted(env, [b"HTTP/1.1 206 Partial Content\r\nContent-Length: 3\r\n\r\nabc"],
                   "--range", "bytes=0-2")
    assert res["rc"] == -8, res
    # the file ends before the last byte asked for: the server says so
    res = scripted(env, answer(b"990-999/1000"), "--range", "bytes=990-2000")
    assert res["rc"] == 0 and res["last"] == 999, res
    res = scripted(env, answer(b"5-14/15"), "--range", "bytes=5-")
    assert res["rc"] == 0, res
    res = scripted(env, answer(b"5-14/*"), "--range", "bytes=5-")
    assert res["rc"] == 0, res
    # the last bytes of the file
    res = scripted(env, answer(b"990-999/1000"), "--range", "bytes=-10")
    assert res["rc"] == 0, res
    res = scripted(env, answer(b"980-989/1000"), "--range", "bytes=-10")
    assert res["rc"] == -8, res


def test_a_trickled_head_has_one_deadline(env):
    # A byte every 100 ms would keep a wait for "the next bytes" alive for
    # ever; the whole head has io_ms.
    head = OK + b"X-Slow: " + b"a" * 300 + b"\r\nContent-Length: 0\r\n\r\n"
    res = scripted(env, [head[i:i + 1] for i in range(len(head))], "--io-ms", 500,
                   pause=0.1)
    assert res["rc"] == -6 and res["wall"] < 3, res


def test_an_empty_header_is_no_header(env):
    server = Scripted([OK + b"Content-Length: 0\r\n\r\n"])
    try:
        res = env.httpc("--header", "", "--range", "", server.url)[0]
        assert res["rc"] == 0, res
        head = server.heads[0]
    finally:
        server.close()
    assert head.count(b"\r\n\r\n") == 1 and head.endswith(b"\r\n\r\n"), head
    assert b"Range" not in head and b"\r\n\r\n" not in head[:-4], head


def test_close_wins(env):
    for head in (OK + b"Connection: close\r\nConnection: keep-alive\r\nContent-Length: 0\r\n\r\n",
                 OK + b"Connection: keep-alive, close\r\nContent-Length: 0\r\n\r\n",
                 b"HTTP/1.0 200 OK\r\nConnection: keep-alive\r\nContent-Length: 0\r\n\r\n"):
        res = scripted(env, [head], "--keep", hold=True)
        assert res["rc"] == 0 and res["keep_alive"] == 0 and res["reusable"] == 0, (head, res)
    res = scripted(env, [OK + b"Connection: keep-alive\r\nContent-Length: 0\r\n\r\n"],
                   "--keep", hold=True)
    assert res["keep_alive"] == 1 and res["reusable"] == 1, res


TESTS = [v for k, v in list(globals().items()) if k.startswith("test_")]


def main():
    if len(sys.argv) != 3:
        print(__doc__)
        return 2
    env = Env(sys.argv[1], sys.argv[2])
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
        env.close()
    print(f"{len(TESTS) - failed}/{len(TESTS)} passed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
