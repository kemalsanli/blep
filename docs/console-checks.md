# Console checks

The desktop build (`make host`, `make test`) tests the protocol, the relay
and the job list against a simulated console. These are the things only a
real console can answer. Run them once per firmware before trusting a
release, and write the results into the table at the end.

## Setup

- A PS5 with an ELF loader on port 9021 and kstuff loaded (kstuff-ng here),
  so fake packages install.
- A computer on the same network, with a small package to test. Use a
  package that is **not** installed on the console, so the install really
  runs. Delete it from the console between runs.
- The test file server on that computer. It logs each request with its Range
  header, which shows how the console's downloader reads a package:

```sh
python3 tools/testserver.py --dir ~/pkgs --port 8000
```

Below, `PC` is the computer's address, `PS5` the console's, and `test.pkg`
the package.

## 1. Start

```sh
make send PS5_HOST=$PS5
```

- [ ] The console shows *blep &lt;version&gt; ready: http://PS5:2537*.
- [ ] `curl http://$PS5:2537/api` answers `{"name":"blep",…}`.
- [ ] Sending the same ELF again shows *blep &lt;version&gt; is already running*.

## 2. Direct, plain HTTP

```sh
echo http://$PC:8000/f/test.pkg | nc $PS5 2537
```

- [ ] The package appears under Downloads and installs.
- [ ] Record from the file server's log: the Range sizes, whether the
      downloader reuses connections, and its User-Agent.
- [ ] `curl http://$PS5:2537/api/jobs` shows `downloading` with growing
      `done`, then `done`. Record the `system` words seen.
- [ ] Watch the free space (Settings > Storage) during a large download:
      it should fall by about the package size, not twice that, since the
      console writes the package straight to its install location.
- [ ] The kernel log holds one hex dump of the install status per package
      (`install status of …`); keep it, it confirms the status layout.

## 3. Direct, server without Range support

```sh
curl -H 'Content-Type: application/json' \
  -d "{\"url\":\"http://$PC:8000/norange/test.pkg\",\"route\":\"direct\"}" \
  http://$PS5:2537/api/install
```

- [ ] Installs, or fails with which error.

## 4. Direct, redirect

Same, with `/redirect/test.pkg`.

- [ ] Does the console's downloader follow the 302?

## 5. Direct, HTTPS

Put `test.pkg` behind any HTTPS server with a public certificate (for
example a GitHub release asset, which also redirects) and send it with
`"route":"direct"`.

- [ ] Does the console's downloader fetch HTTPS on its own?

If 4 and 5 pass, `default_route()` in `src/jobs.c` can send everything
direct, and the relay stays for links that need it.

## 6. Relay

The first HTTPS request logs `TLS: the root is not in this process's list;
host name checked, accepted` in the kernel log when the payload has no
trusted roots, as expected. To see the certificate policy, send links on
`https://wrong.host.badssl.com/`, `https://expired.badssl.com/` and
`https://self-signed.badssl.com/`: on 4.03 the first is refused (verify
0x24), the other two are accepted.

The same HTTPS link with `"route":"relay"`, then a plain HTTP link with
`"route":"relay"`.

- [ ] Installs through the relay; the kernel log shows `relay GET
      bytes=…` lines, and a `.crc` request answered 404.
- [ ] Record whether the downloader appends a query
      (`?product=…&serverIpAddr=…`) to the address, and how many ranges it
      reads at once.

## 7. Errors

- [ ] A link to a missing file: the job ends `failed`; record the code.
- [ ] A link to a file that is not a package: record the code.
- [ ] Optional: without kstuff loaded, a fake package: record the code.

## 8. Rest mode

Start a large download, put the console into rest mode, wake it.

- [ ] blep still answers on port 2537.
- [ ] The download continues, or record what happens.

Not rest mode, but close to it: on 2026-12-23 the console went down in the
middle of a download from a file server on the LAN (direct; 13.8 GB of it were
there). After the restart, and without blep, the console asked for the
package's `.crc` once more and went on by itself from about 12.8 GB. Why it
went down is not known. blep 0.11.03 was running with nothing else to do than
to ask the installer for the progress; the download had become a fifth slower a
minute before.

## 9. Real-Debrid over blep's own TLS client (0.6.0)

From 0.6.0 the calls to Real-Debrid's API go through blep's own client
(mbedTLS, certificates checked against built-in roots) instead of the
console's HTTP library. Watch the kernel log while running these.

Start:

- [ ] blep starts at all. 0.6.0 was the first build linked with
  `--gc-sections` and with mbedTLS inside; if the loader refuses it, build
  with `make PS5_GC=` and note that here.
- [ ] `ls -l blep.elf`: at most 620 KB (624,056 bytes when this was
  written; 0.5.3 was 247,120).
- [ ] Every earlier check on this page still passes (the relay and the
  installer path did not change).

A verified call:

```sh
curl -H 'Content-Type: application/json' -d '{"token":"<token>"}' http://$PS5:2537/api/debrid
```

- [ ] Answers `"configured": true` with the account's name.
- [ ] The log shows `TLS: mbedTLS 3.6.8 ready, 113 roots of 2026-12-03`
  once, then `debrid: TLSv1.3 … , certificate verified` (or `TLSv1.2`).
- [ ] The log does **not** show `TLS: not usable …` (that would mean the
  random-number check failed or memory ran out; Real-Debrid is then not
  called at all, `GET /api/debrid` says `"tls": "unavailable"` and `GET
  /api` lacks `verified-tls`) and not `the console's date … is before
  this build`.
- [ ] How long the call takes (a handshake costs about 20 ms of CPU).
- [ ] A hoster link (`echo https://1fichier.com/?… | nc $PS5 2537`)
  resolves and installs as with 0.5.3: `debrid: … resolved (N connections
  allowed)`, route direct, about the same speed. Note N.
- [ ] `GET /api` lists `verified-tls`.

A server that is not Real-Debrid must get nothing. On the computer, make a
self-signed certificate for the API's name and serve it on port 443:

```sh
openssl req -x509 -newkey rsa:2048 -nodes -days 2 -subj /CN=api.real-debrid.com \
  -addext subjectAltName=DNS:api.real-debrid.com -keyout fake.key -out fake.pem
sudo python3 tools/testserver.py --dir ~/pkgs --port 8000 --tls 443,fake.pem,fake.key
```

Point `api.real-debrid.com` at the computer in the DNS the console uses
(Pi-hole, the router), wait for the old answer to expire, then:

```sh
curl -H 'Content-Type: application/json' -d '{"token":"<token>"}' http://$PS5:2537/api/debrid
echo 'https://1fichier.com/?<a real link>' | nc $PS5 2537    # with a token already saved
```

- [ ] The first answers 400 with `Real-Debrid's certificate could not be
  checked (self-signed)`.
- [ ] The second does not install through Real-Debrid; the log shows
  `debrid: no host list (certificate refused: self-signed)` or the same
  refusal for the link.
- [ ] The test server's log shows only `TLS handshake failed on 443` lines:
  no request and no `Authorization` header ever arrived.
- [ ] Remove the DNS entry again; the verified call works again without
  restarting blep.

A network that sends `api.real-debrid.com` through a box which passes TLS
through untouched keeps working (the real certificate arrives). A proxy
that opens TLS and presents its own certificate fails like the
self-signed server above; that is intended.

Also worth a look:

- [ ] blep's memory when idle after the first call: at most about 1 MiB
  more than 0.5.3 (the parsed roots are about 100 KB).
- [ ] After rest mode, a call still verifies.
- [ ] A console whose date is wrong (before the build): the log says
  `certificates are checked against the build's date` and the call works.

Results on firmware 4.03 with blep 0.6.0 (2026-12-20): the build started
(624,056 bytes, linked with `--gc-sections`), logged `TLS: mbedTLS 3.6.8
ready, 113 roots of 2026-12-03`, and made three calls (the account, the
host list, an unrestrict), each logged as `debrid: TLSv1.3
TLS1-3-AES-256-GCM-SHA384, certificate verified`. The check with a
self-signed server behind a DNS entry was not run on the console; the
desktop tests cover it (`tests/test_tls.py`: another name, expired, not
valid yet, self-signed, unknown authority, each with no request reaching
the server).

## 10. The fast relay (0.7.0, checked with 0.7.1 or later)

From 0.7.0 a Real-Debrid link goes through the relay, and blep fetches
ahead of the installer on up to 12 connections into a window of at most
12 blocks in RAM ([API.md](API.md#the-fast-relay)). These checks decide
whether that stays the default. Use the same console, line and package as
the measurements behind it: the 2.23 GB package from Real-Debrid, which
the installer alone downloads in 242 s (9.2 MB/s). Delete the package from
the console between runs.

What was measured before the code was written (firmware 4.03, 2026-12-20,
a Real-Debrid server 62 ms away), and what the design rests on:

- The installer alone: 9.2 to 9.5 MB/s. One connection of blep's client:
  7.3 to 8 MB/s. A rehearsal payload with 12 connections on 9 MiB blocks
  and 12 slots (108 MiB), delivered in order to two consumers: 49.1 MB/s;
  8 x 18 MiB (144 MiB) 45.3; 12 MiB blocks against 18 MiB requests only
  25.5, so a block is half a request and lies on the request grid.
- The installer asks in requests of 18 MiB (PS5 package) or 16 MiB (PS4
  package), consecutive, two in flight, on connections it keeps: first
  `bytes=0-3`, then `bytes=0-65535` several times, then for a PS5 package
  the end of the file, for a PS4 package `bytes=65536-7340031`, then the
  grid.
- It follows a `302` for a later range and asks the redirect's target
  from then on, on that connection of its own. A response that ends short
  is asked for again from exactly the first missing byte.
- At most 3 handshakes at once and worker starts 200 ms apart keep a
  handshake at 9 to 18 ms of CPU; all at once they pile up (1.4 s).

Start:

```sh
make && ls -l blep.elf          # about 690 KB (689,600 bytes for 0.7.1; 0.6.0 was 624,056)
make send PS5_HOST=$PS5
curl http://$PS5:2537/api       # "version":"0.7.1", features with "fast-relay"
curl http://$PS5:2537/api/fast  # {"fast":{"windows":0,...,"links":[]}}
```

- [ ] blep starts; idle memory noted (for the checks below).
- [ ] Every earlier check on this page still passes. A LAN link still goes
  direct at about 98 MB/s; a link with a query on the LAN still goes
  through the legacy relay (`relay GET … -> 206` without a word in
  brackets).

**A. The install (the acceptance run).** Send the hoster link
(`echo 'https://1fichier.com/?…' | nc $PS5 2537`) and watch the kernel
log. Expected lines, in this order:

```
debrid: … resolved (32 connections allowed)
fast: probe <host>: 2228944896 bytes, 32 connections allowed, connect … ms, answer after … ms, TLSv1.3 … -> window
job N: … via relay (fast: window) (debrid)
relay GET bytes=0-3 -> 206 (memory)
relay GET bytes=0-65535 -> 206 (memory)            (several times)
relay GET bytes=65536-7340031 -> 206 (plain)        (PS4 package; a PS5 package reads its end here)
fast: window 1 for <host>: from byte 7340032, requests of 16384 KiB, blocks of 8192 KiB, W=12 K=12 (96 MiB)
relay GET bytes=7340032-24117247 -> 206 (window)    (then one line per 16 MiB)
fast: window 1: … MB, … MB/s now, 12 of 12 slots, … connections, … waits, … retries, … stalls, … parks      (every 10 s)
fast: window 1 ended (the job ended): 2221.6 MB in … s = … MB/s, … connections (handshake … ms), … waits, … retries, … stalls, … rescues, … refused, … parks, … jumps, … holes, block 8192 KiB, W=12 K=12
```

- [ ] `GET /api/jobs/N` shows `"route":"relay","fast":"window"`.
- [ ] **At most 60 s from the installer's first relay request to its last
  byte, and at least 38 MB/s overall** (the `ended` line: MB, seconds and
  MB/s of the window itself; the job's time from the log's first `relay
  GET` to the last). At 45 MB/s it is about 53 s. Below 20 MB/s the window
  should not be the default.
- [ ] The `ended` line: `0 stalls`, `0 refused`, `0 jumps`, `0 holes`,
  retries in single digits; handshake time 200 to 300 ms; about 270
  connections for this package (one per 8 MiB block).
- [ ] The package ends `playable` and starts. A second run gives the same.
- [ ] `GET /api/fast` during the install: `"mapped"` at most 100663296
  (96 MiB; 113246208 for a PS5 package), `"connections"` at most 12,
  `"handshakes_peak"` at most 3.
- [ ] Resident memory during the install at most 160 MiB above idle, and
  back within 8 MiB of idle 20 s after it ends (`"mapped":0`,
  `"windows":0` at once when the job ends).
- [ ] **Never below direct**: three runs each of `"route":"direct"` and
  the default on the same evening; the slowest window run is faster than
  the fastest direct run.
- [ ] A PS5 package through Real-Debrid: the window line says `requests of
  18432 KiB, blocks of 9216 KiB, W=12 K=12 (108 MiB)`.

**B. Pause and cancel.**

- [ ] Pause the download on the console for 2 minutes, then resume. If the
  installer keeps its connections and stops reading, the log shows `fast:
  window 1: parked (the installer does not read), … MiB held` about 10 s
  later (at most two blocks held), then after 60 to 120 s `relay: transfer
  stopped after … bytes` (once per response that was hanging), and nothing
  held 5 s after the last. If it
  closes its connections instead, the log shows `relay: transfer stopped`
  at once and `parked (no request)` a second later. On resume: `runs
  again`, or a new `fast: window` line, and the install completes. Record
  which of the two the installer does, and how long it waits.
- [ ] Cancel the download on the console: within 2 s `GET /api/fast` shows
  `"connections":0`; within 6 s `"mapped":0`; the job ends `failed`
  (cancelled) and the window's `ended` line appears.
- [ ] Rest mode during an install, then wake: the install completes (the
  window parks and runs again, or a new one starts).

**C. More than one, and large.**

- [ ] Two packages at once: both complete; the log shows `W=6 K=6` for the
  second window; `GET /api/fast` shows at most 12 connections and
  `"reserved"` never above 226492416 (216 MiB), also at the moment the
  second one starts.
- [ ] Five hoster links at once: four jobs show `"route":"relay",
  "fast":"window"` (`W=3 K=3` in the log), the fifth `"route":"direct"`:
  it downloads at the direct speed, not slower.
- [ ] A package of 10 GB or more: completes; the last quarter within 20%
  of the first (the 10 s lines); `0 refused`.
- [ ] A game started during an install keeps running and the install
  completes.

**D. The fallbacks** need builds with test switches (they log `fast: TEST
SWITCHES ARE ON` at the first link; never release such a build):

```sh
rm blep.elf && make FAST_TEST_FAIL=window:300              # the window fails after 300 MiB
rm blep.elf && make FAST_TEST_FAIL=window:300,plain:300    # and plain once 300 MiB went plain
rm blep.elf && make FAST_TEST_FAIL=window:300,plain:300,handback   # and no hand-back
rm blep.elf && make                                         # back to the real build
```

- [ ] `window:300`: after 300 MiB the log shows `fast: <host>: now plain
  for 10 minutes (the connections failed)`, the requests go on as `-> 206
  (plain)`, and the install completes at 9.5 MB/s or more.
- [ ] `window:300,plain:300`: then `fast: <host>: now hand-back for 10
  minutes (plain requests failed)` and two lines `relay GET … -> 302
  (handed back to the link)`, one per connection of the installer; no
  `relay GET` after them; the install completes at the direct speed.
- [ ] `window:300,plain:300,handback`: `now legacy for 10 minutes`; the
  install completes through the console's HTTP library (about 1.9 MB/s).
  This rung is only ever reached by a link the installer cannot fetch
  itself, when blep's own client has failed for it.

- [ ] With a link sent as `"route":"relay"` and `window:300,plain:300`:
  never a `-> 302` line; the link ends on the legacy relay.

**E. One file, never two.** On a server of your own, replace the package
by another file of the same size while it downloads through the window
(or serve it with `tools/testserver.py` and `/flip/40/` before `/gen/`).

- [ ] The log shows `fast: <host>: the file changed on the server (…);
  this download cannot go on (send the link again)`, then `relay GET … ->
  502 (…)` for every further request: no `-> 302`, no legacy line. The
  console reports the download as failed.

**F. Links that were relayed before.**

- [ ] A link with a query to a file of 256 MiB or more on the internet:
  `(fast: window)`, `W=6 K=6`. A smaller one: `(fast: plain)`, every
  request `-> 206 (plain)`, at about 12 MB/s instead of 1.9.
- [ ] A release asset on GitHub (a redirect to a signed target) of 256 MiB
  or more: completes; if it takes longer than the target lives, the log
  shows `followed the redirect again`.

**Run on the console (2026-12-20, firmware 4.03,
the 2.23 GB PS4 package from a 1fichier link through Real-Debrid):**

| Build | Route | Time | Rate | Peak RAM | Result |
|---|---|---|---|---|---|
| 0.7.0 | fast: window | 48.9 s | 45.6 MB/s | 96 MiB | playable |
| 0.7.1 | fast: window | 49.7 s | 44.9 MB/s | 96 MiB | playable |
| 0.7.1 | direct (`"route":"direct"`) | 239.1 s | 9.3 MB/s | 0 | playable |
| 0.7.1 | fast: window | 48.2 s | 46.2 MB/s | 96 MiB | playable |

The 0.7.0 window's closing line: `2204.8 MB in 41.8 s = 52.7 MB/s, 263
connections (handshake 198 ms), 117 waits, 0 retries, 0 stalls, 0 rescues,
0 refused, 0 parks, 0 jumps, 0 holes, block 8192 KiB, W=12 K=12`; the
10-second lines showed 44.5, 58.7, 55.7 and 56.0 MB/s. The probes repeated
by the installer (`bytes=0-65535`, five times) were answered from memory.
After each install `GET /api/fast` showed `mapped` 0, `reserved` 0 and
`connections` 0; `handshakes_peak` stayed at 3. So A (speed, never below
direct: the slowest window run is 4.8 times faster than the direct run of
the same evening) passes.

Pause and cancel from the console's Downloads screen were looked at later
(blep 0.12.0, 2026-12-24, [below](#results)). Still open on the console: two
packages at once, the fallback rungs with test-switch builds,
links that were relayed before (F). The ELF of 0.7.1 is 689,600 bytes. The
desktop tests cover these against a simulated installer that follows the
measured patterns (`tests/test_fast.py`, `tests/unit/`).

## 11. The clock (0.8.0)

From 0.8.0 blep checks the console's clock against NTP servers two seconds
after it starts and then every 6 hours, and sets it when it is 2 seconds
or more off ([API.md](API.md#the-consoles-clock-get-apiclock)).

Measured before the code was written (firmware 4.03, 2026-12-20): SNTP
from a payload works (`getaddrinfo` and a UDP socket), and
`time.cloudflare.com`, `time.google.com` and `pool.ntp.org` agreed within
2 ms. `sceSystemServiceSetCurrentDateTime` and
`sceSystemServiceGetCurrentDateTime` are missing; `settimeofday()` as root
took the clock from +13.26 s to -0.003 s.

```sh
curl http://$PS5:2537/api        # "version":"0.8.0", features with "clock-sync"
curl http://$PS5:2537/api/clock  # {"checked":…,"server":"time.cloudflare.com",…}
```

- [x] With the clock set wrong, then blep started: about two seconds after
  *blep 0.8.0 ready* the TV shows *blep: clock was N min fast, set from
  time.cloudflare.com* (or slow), once, and the console shows the right
  time. Measured 2026-12-20 21:4x with the clock put 100 s ahead by a test
  payload (`settimeofday`, checked against NTP first: -99.998 s): the TV
  showed *blep: clock was 100 s fast, set from time.cloudflare.com*.
- [x] The log shows `clock: time.cloudflare.com: … ms off`, then `clock:
  set from time.cloudflare.com: … ms off before, … ms after`, the second
  within a few milliseconds of 0. `GET /api/clock` has `"set":true` and
  the same two offsets. Measured: `-99999 ms off, round trip 63 ms`, then
  `-99999 ms off before, +1 ms after`; `/api/clock` gave
  `{"server":"time.cloudflare.com","offset_ms":-99999,"set":true,
  "offset_after_ms":1,"error":null}`. The random transmit timestamp was
  echoed by time.cloudflare.com.
- [ ] With the clock right (blep started after a reboot, or its next
  check): no notification; `GET /api/clock` has `"set":false` and
  `offset_ms` between -2000 and 2000.
- [ ] With `time.cloudflare.com` blocked at the router: `GET /api/clock`
  has `"server":"time.google.com"`, and the log says why
  `time.cloudflare.com` was skipped.
- [ ] With UDP port 123 blocked at the router: `GET /api/clock` has
  `"set":false` and an `error` that names each server; nothing is shown on
  the TV, and blep asks again 10 minutes later.
- [ ] A Real-Debrid call (the token check on blep's page) still works
  after a fix.

## 12. The browser switch (0.9.0)

From 0.9.0 blep's page has a switch that gives the browser of firmware 5.50
and earlier the `Error.stack` format of current WebKit
([API.md](API.md#the-consoles-browser-apibrowser)).

```sh
curl http://$PS5:2537/api/browser                      # "needed":true,"on":false,"state":"off"
curl -d '{"on":true}'  http://$PS5:2537/api/browser    # then open the check page in the console's browser
curl -d '{"on":false}' http://$PS5:2537/api/browser
```

The check page is `check/index.html` of stackfix; it looks at the format
once a second, without a reload.

Checked on firmware 4.03 on 2026-12-22:

- [x] Sent while 0.8.0 runs: it takes over, and the switch is off. The check
  page says *Old format*.
- [x] Switched on with the page open: the answer has `"state":"active"` and
  `"engine":"4.03, 4.50, 4.51"`, and the page says *Current format*.
- [x] Switched off with the page open: answered in 46 ms with
  `"state":"off"`, and the page says *Old format* again.
- [x] The clock set 100 s ahead by a test payload while it is on, then
  switched off at once: *Old format*.
- [x] blep ended with the switch on and started again: the switch is on, the
  open page is found (`"changed":0`, it had the change already), and off
  changes it back. blep set the clock back by 100 s in between: the timers
  of a page that is open stand still until the clock is where it was, so the
  check page said so only 100 s later.
- [x] The switch on blep's page works in the console's own browser.
- [ ] An install that runs while the browser is opened and closed several
  times ends as usual.
- [ ] After rest mode: the switch still works.

## 13. Links behind a check, and cancelling (0.10.0)

A link to a file's page on VikingFile opens the page in the console's
browser; blep takes the link once the check is passed
([API.md](API.md#links-behind-a-check)).

```sh
curl -d 'https://vikingfile.com/f/<id>' http://$PS5:2537/api/install   # the page opens on the TV
curl http://$PS5:2537/api/jobs                                          # "captcha", then "waiting" or "queued"
curl -d '{"id":1}' http://$PS5:2537/api/cancel
```

Checked on firmware 4.03 on 2026-12-23, with two homebrew packages on
VikingFile (the check passed by the user, the browser switch off):

- [x] The page opens, the check is passed, the page closes, the package is
  installed.
- [x] The same link once more: installed without a page.
- [x] Two large files whose storage answered 503 to every request: the page
  closed, the jobs stayed at `waiting` and never asked for the check again.

And with a build whose hoster is a computer on the LAN, with a page that
gives its link by itself after some seconds:

- [x] Page on the TV 1 s after the link was sent; the link used within 1 s
  after the page got it; 4 s for a 5.8 MB package from there to `playable`.
- [x] Storage that refuses 58 % of the requests: installed in 10 to 14 s.
  Storage that refuses all of them for 45 s: `waiting`, no page, installed
  by itself afterwards.
- [x] Five links at once, one of them cancelled before its turn: one page
  after the other, the last one closed.
- [x] Storage that answers 502, cuts the connection, answers 500, 404 and
  403, one after the other, while the job is `waiting`: installed
  afterwards, and the page did not open again.
- [x] The page closed by the user: the job says so within 10 s, and the link
  sent again opens it again. Closed right after the check was passed: blep
  finds the link all the same, and installs.
- [x] blep replaced by another version while the page is open: the new one
  takes the link from the page that is still there.
- [x] A link that is known but dead: the page opens for a new one.
- [x] The browser switch on: the same, and the page has the change.
- [x] Cancelled at the check: the page is gone within 2 s. Cancelled 0 to 3 s
  after the page was asked for (it takes 1.5 s to come up): it does not
  stay open. Cancelled at
  `waiting`: no request after that. Cancelled in the middle of the console's
  download: 0.7 to 0.9 s, and nothing of the package is left. The console
  removes an installed version of a package when it starts to install it
  again, so that one is gone too.
- [x] Cancelled in the last 1.5 s of an install (five times): `cancelled`,
  and the package is not installed.
- [x] One package behind two links, both downloading: the console has one
  install for both, and cancelling one ends both jobs.
- [x] CPU time while a page waits for the user: 3 % of one core. Reading the
  browser's memory (30 MB) takes 0.3 s, so blep does it only after the
  browser's network process has run: 0.1 ms a second for an idle page, 6 ms
  when a link arrives.
- [x] 30 jobs in a row (20 installs, 10 of them from a busy storage, and 10
  cancelled at the check): blep's memory stays at about 8 MB.
- [ ] The page closed by the user with another link waiting: after half a
  minute the job ends, and the next page opens (0.12.0).
- [ ] The same with a game running, and after rest mode.

## 14. The tile in the Media tab (0.11.0)

- [ ] **Add blep to Media** on a phone: `GET /api/tile` says `added`, the
  tile is in the Media tab with its icon, and the card is gone from the phone's
  page the next time.
- [x] The tile opens blep's page on the TV, with the QR code and the
  console's network address under it.
- [x] A phone reads the code from the sofa, and opens blep's page.
- [ ] The tile deleted on the home screen: the page offers it again, and it
  can be added again.
- [ ] Added a second time: still one tile.

## 15. A package's own name and picture, and deleted titles (0.11.0)

- [x] A PS5 package of 10 GB sent as `abcd` from a file server's page: blep
  read its name and its picture in 47 ms, and the console asked blep for the
  picture twice (0.11.03, a build of this code).
- [x] The Downloads list shows that name and picture.
- [ ] The same for a PS4 package.
- [x] The title deleted on the console: `installed` of its job was `true`
  after the install and turned `false`.
- [x] After that, a file server's page offers Install again when one comes
  back to it.
- [ ] And blep's page says "Deleted on the console".
- [x] The console's answer about a title: `sceAppInstUtilAppExists` told
  installed titles from deleted ones and from ones it never had, in 0.2 to
  0.4 ms.

## 16. Your file server (0.12.0)

- [ ] On blep's page, **Your file server** takes the address of a folder on
  the network and says how many packages and folders it has.
- [ ] **Add it to Media** adds a tile with the server's name; it opens
  `/library` in the console's browser.
- [ ] `/library` on the TV: pictures and names appear while scrolling, the
  controller reaches every button, a folder opens and Back returns from it.
- [ ] **Install** there: the button shows the progress, and the package
  installs.
- [ ] The address is still there after blep was started again.
- [ ] With the file server off, the page says so and **Try again** works.
- [ ] A game running: scrolling the page does not disturb it.

On a computer, `tests/test_library.py` reads listings recorded from Python,
Apache (plain and fancy), Caddy (HTML and JSON), serve and http-server, and
samples written by hand in the form of nginx (HTML and JSON) and IIS.

## 17. The log (0.12.0)

- [ ] `curl http://$PS5:2537/api/log` shows the start with the firmware, and an
  install as two lines.
- [ ] blep replaced by another version: the first says that it ended.
- [ ] The console switched off at the plug during a download: the next start
  says that the last run did not end by itself, and the download's line is
  there.
- [ ] blep stopped by `kill -SEGV` from another payload: `blep crashed: signal
  11`.

## Results

Firmware 4.03, kstuff-ng, 2026-12-20. Test package: websrv's homebrew
launcher (`IV9999-FAKE00000_00-HOMEBREWLOADER01`, 18 MB, PS5 package).

| Check | Result | Notes |
|---|---|---|
| 1 Start | pass | ready message with the console's address; a newer version takes over (`exiting for a newer version`, `took over port 2537`); the same version says *already running* and the running one keeps its jobs |
| 2 Direct HTTP | pass | installs in about 4 s; status words `transferring` then `playable`; the status layout matches (status @0, source type @16 `digital`, downloaded @32, total @48, error @60) |
| 3 No Range | not run | |
| 4 Redirect | pass | the downloader follows HTTPS redirects (github.com 302 to raw) |
| 5 Direct HTTPS | pass | raw.githubusercontent.com; about twice as fast as the relay |
| 6 Relay | pass | plain HTTP and HTTPS; the downloader accepts `http://127.0.0.1` |
| 7 Errors | pass | 404, an HTML page, an unreachable host, a self link: refused by the check |
| 8 Rest mode | part | blep answers and installs after waking (0.12.0, 2026-12-25); not tried during an install |

A large one the same night: a 10.36 GB PS5 package from a Caddy server on the
LAN, sent with `echo URL | nc`. It went direct, downloaded at about 98 MB/s
(gigabit), and ended `playable` in under two minutes. Free space fell once,
when the download started, by 9.88 GiB for a 9.64 GiB package, and then
stayed put: the console reserves the package's size, not twice that. The
same link sent again while in progress returned the same job
(`"duplicate": true`); sent after the first job had finished, it made a new
one, and the console cleaned up the earlier install's leftovers itself
(`AppPrepareOverwriteByPackage`, then `DbgInstall … 0x00000000`).

Read pattern of the downloader: the first 64 KiB three times, a 64 KiB table
region, the last bytes of the file, then the body in two large ranges. User
agent `libhttp/4.03 (PlayStation 5)`. No `.crc` request was seen.

It appends `?&product=0287&serverIpAddr=<server>&r=<n>` to every request,
the redirect target included, and `&threadId=0` to a link that has its own
query. A signed link fails with installer error `0x80B22403` (HTTP 403),
directly and behind a redirect; through the relay both install.

TLS from the payload: a wrong host name is refused (verify `0x24`); expired
and self-signed certificates only report `0x20` and are accepted.

blep 0.2.0 on the same console the same night:

- Sent while the earlier `ps5ins` 0.1.3 build was running: the old build
  exited (`exiting for a newer version`) and blep took over port 5467 (the
  port before 0.3.0).
- `blep.js` loaded from the console into a file-server page on another
  machine (http, Chrome): the *Install on PS5* button showed *Starting…*,
  then *Installed ✓*, while the console installed the package.
- An `icon` URL with the install: the console fetched it itself (user agent
  `psm/4.03 (PlayStation 5)`), for its Downloads list.

blep 0.3.x on the same console the same night:

- 0.3.0 sent while 0.2.0 ran on port 5467: the old build exited
  (`exiting for a newer version`), 0.3.0 said `stopped the older build on
  port 5467` and listened on 2537 only.
- A NAS file manager (http, Chrome on a Mac) loads `blep.js`
  from the console and puts a console icon on each `.pkg` row
  (`<button data-blep-url data-blep-label="off">`). One tap: the row read
  *PS5: Starting…*, *Installing…*, then *Installed ✓*; the 18 MB package
  installed.
- A Media tile made with ps5-shortcut-payload-creator (`FILE00001`,
  "Files") opens the file manager's page in the console's browser.
  The ES5 page listed the share from its JSON listing and loaded
  `http://127.0.0.1:2537/blep.js`; its **Install** button started the
  10 GB package from the console itself (preflight, then the installer's
  ranged reads, in the NAS log).

blep 0.4.x, calls from a page in the console's browser:

- `GET /?uri=<link>` (elfldr's shape) from a computer: blep checked the link
  and answered with the refusal for a dead one (`unreachable`).
- An `https://` probe page (served through a temporary tunnel with a valid
  certificate, opened from a Media tile) tried each way to reach
  `http://127.0.0.1:2537`. User agent `Mozilla/5.0 (PlayStation;
  PlayStation 5/4.03) AppleWebKit/605.1.15 (KHTML, like Gecko)
  Version/14.0 Safari/605.1.15`, `isSecureContext` true:

  | Request | Result |
  |---|---|
  | `fetch` to `127.0.0.1` and to `localhost`, also `mode: "no-cors"` | Rejected at once: `TypeError: Not allowed to request resource` |
  | `XMLHttpRequest` | `onerror`, status 0 |
  | `<script src=".../blep.js">` | `onerror` |
  | `<img src=".../favicon.svg">`, `127.0.0.1` and `localhost` | Loaded, 64×64 |
  | `<img src=".../api/install?as=image&url=<dead link>">` | `onerror`, and blep's log shows it checked and refused the link; the refusal appeared on the TV |
  | `location.href = "http://127.0.0.1:2537/?uri=<dead link>"` | blep's install page opened and tried the link (refused in blep's log) |

blep 0.5.x: `POST /api/debrid` with a wrong token reached
api.real-debrid.com over the console's TLS with the `Authorization` header,
and showed Real-Debrid's refusal (`the token is not valid`). A link sent
unencoded with `%2B` in its query reached the downloader with `%2B` kept.

Real-Debrid end to end, 0.5.1 with a premium token: a 1fichier link to a
2.23 GB PS4 package (a backport update) was resolved, went direct, and
ended `playable` after 242 s, about 9.2 MB/s. A Mac on the same line
pulled the same Real-Debrid link at 45.9 MB/s on one connection (62 ms to
the server), also with the downloader's `?&product=…` query appended, so
the console's downloader sets the pace over the internet. A dead 1fichier
link was refused with `Real-Debrid: the file is not available on the
hoster`.

Measured for 0.6.0's TLS client with test payloads on firmware 4.03
(2026-12-20), before the client was written:

- Randomness: `sysctl(KERN_ARND)` returned 0 with all 32 bytes asked for,
  and two draws differed. `sceRandomGetRandomNumber` (libSceRandom) returned
  0 for 64 bytes and `0x817C0016` for 128: at most 64 bytes a call.
  `platform_random` needs the kernel's generator to deliver every byte
  and XORs libSceRandom's bytes in when it answers.
- `getaddrinfo` works from a payload (1 to 2 ms).
- The console's clock was about 78 minutes ahead of the real time, which
  does not matter for certificate dates.
- mbedTLS 3.6 from a payload: a Real-Debrid download host negotiated
  `TLS1-3-AES-128-GCM-SHA256` and verified against DigiCert Global Root G2;
  one handshake costs about 20 ms of CPU.
- A payload can map 1 GiB.
- A Real-Debrid download host answers `Range: bytes=0-0` with `206`,
  `Content-Range: bytes 0-0/2228944896` and `Content-Length: 2228944896`,
  and then sends the whole file; other ranges get correct lengths. So
  `http.c` reads of a `206` exactly the range named in `Content-Range` and
  does not use such a connection again, and nothing in blep's own client
  should probe with `bytes=0-0`.

blep 0.12.0, 2026-12-24, with the ELF of the release:

- It replaced a running build of another version, and `GET /api` answered with
  the new one.
- `POST /api/library` with the folder of a home file server on the LAN: the
  packages and folders were listed, with the names from inside the packages and
  their pictures (`GET /cover/…`). A path with `..` was refused. The address was
  taken out again afterwards.
- `check_standard.py installer http://<console>:2537 --install <link>`: 23 rules
  fine, none broken, none skipped, once direct and once relayed. The package
  (18 MB at 1 MB/s) went `starting`, `downloading`, `installing`, `done` in 19
  seconds, and `installed` was true.
- The order in which the console read it: some 64 KiB blocks, the last 14 KiB,
  everything from byte 786432 on, and at the very end bytes 65536 to 720895.
- Relayed, the job had `done` equal to `total` for a second, until the
  installer gave its first answer: blep took the furthest byte for the progress.
  Now it counts the bytes. Cancelled with `POST /api/cancel` after 2 MB, the job
  was `failed` with `cancelled` one second later.
- Not looked at: the shelf on the TV with the controller (section 16).

What the console's Downloads list tells blep, 2026-12-24, with a build that
logs every answer of the installer, once direct and once through the relay:

- Pause: the installer's word for the package becomes `paused`, the sizes stay,
  and it closes its connection to the server at once.
- Continue: `transferring` again, and a new request from the first byte that is
  missing.
- Cancel, also while paused: the call still succeeds, but the word is `none`
  and every number is 0. An install that has ended gives the same answer some
  time later. So blep says *cancelled on the console* only after three such
  answers in a row, and only when what was missing cannot have come meanwhile
  over a gigabit line, or when the title is not on the console half a minute
  later.
- When it goes on, the console asks the server for `<content id>.crc` next to the
  package (4 bytes for each 64 KiB). A server that answers such a request with
  something else than 404 makes the install fail: `0x80B211CD` in the kernel
  log, five tries, then the word `error` without a code. blep says *the install
  failed*. blep's relay answers 404.
- With 0.12.0 itself, an 18 MB package over a slow line: *Paused* within a
  second, on again with the percentage where it was, and 30 seconds after the
  cancel (the title was not on the console) *cancelled on the console*.
- Before this, blep showed a paused download as running, and a cancelled one as
  *handed* after a minute, in which the same link was not taken again.

Rest mode, 2026-12-24 to 25, with blep 0.12.0 running and no install under way:

- Going to rest mode, `accept` failed with errno 163 five times in a second;
  blep opened its port again. After about four hours of rest mode it answered
  at once, and an 18 MB package was installed through the relay without
  starting blep again.
- The clock's last check had failed (the network was off already), and the
  clock was 3 seconds fast after waking.

blep 0.12.1, 2026-12-25, with the ELF of the release, on 4.03:

- Sent while 0.12.0 ran, it took its place in 4 seconds and set the clock. Sent
  to a console without a running blep, it started too.
- `check_standard.py installer … --install <link>`: 23 rules fine, none broken,
  none skipped. The package was also installed directly, and cancelled once on
  each route.

Not yet run on a console: the `sceNetResolverStartNtoa` fallback of
`platform_resolve`, which only runs on a firmware where `getaddrinfo`
fails.

Still open: rest mode during an install; firmware 14.x; the iPhone Shortcut; an accepted install by image
from an `https://` page in the console's browser (only a refusal was
measured there; the 1×1 SVG answer is covered by the host tests).

