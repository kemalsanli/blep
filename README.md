# <img src="web/blep.svg" alt="" width="40" height="40"> blep

Install PKG files on a jailbroken PS5 from a link: no USB drive, no FTP.

<img src="docs/images/tv.png" alt="blep's page on the TV" width="560">

blep is a payload you start on the console when you want it, like an ELF
loader. Give it a link to a `.pkg` file and the console downloads and
installs it on its own: the package shows up under Downloads, just like a
download from the store. blep comes without any package and without the
address of any. One tap, wherever the link is:

- **On your file server or NAS:** add one line to its page and every `.pkg`
  gets an *Install on PS5* button that shows the progress in place.
  ```html
  <script src="http://<console>:2537/blep.js"></script>
  ```
- **In a chat, an email, a note:** an install link,
  `http://<console>:2537/install?url=<link>`.
- **On an iPhone:** *Install on PS5* in the share sheet (a Shortcut).
- **From a terminal or a script:**
  `curl -d "<link>" http://<console>:2537/api/install`.
- **In any browser:** `http://<console>:2537`, paste the link.
- **From a shelf on the TV:** give blep the address of the folder on your NAS
  or computer, and its packages show up with their pictures at
  `http://<console>:2537/library` and, if you like, as a tile in the Media
  tab. See [docs/LIBRARY.md](docs/LIBRARY.md).
- **From the TV:** *Add blep to Media* on that page adds a tile to the
  console's Media tab. It opens the page on the TV, with a QR code that takes
  you to it on your phone.

| Your file server as a shelf | On a phone |
|---|---|
| ![Packages of a file server with their pictures](docs/images/shelf.png) | <img src="docs/images/phone.png" alt="blep's page on a phone" width="260"> |

Links to file hosters such as MEGA or 1fichier install too once a
Real-Debrid token is set on blep's page; only `.pkg` files, never archives.
Real-Debrid is only ever called over a connection whose certificate blep
has checked against its built-in root certificates; when that cannot be
done, it is not called.
Other debrid services (AllDebrid, TorBox, Premiumize, Debrid-Link, ...)
can be added the same way: a service that provides a test account for
the integration is welcome to open an issue.

The console's Downloads list shows the game's own name and picture: blep
reads both from the package, some 60 KB and the picture, before it hands
the link over.

A link to a file's page on VikingFile installs without an account: blep
opens the page in the console's own browser, you pass the site's check
there, and blep takes the link the site then gives, closes the page and
installs. blep does not solve the check; see
[Links behind a check](docs/API.md#links-behind-a-check).

When something goes wrong, **Log** at the end of blep's page has a short
record of it, also after a crash of the console; see
[`GET /api/log`](docs/API.md#what-went-wrong-get-apilog).

blep also keeps the console's clock right, which the console cannot do
with PSN blocked: it asks public NTP servers when it starts and every 6
hours, and sets the clock when it is 2 seconds or more off (a wrong clock
breaks certificate dates and Cloudflare's checks); see
[`GET /api/clock`](docs/API.md#the-consoles-clock-get-apiclock).

On firmware 5.50 and earlier, blep's page has a switch for the console's
own browser: it gives the JavaScript engine of 2020 the error traces that
WebKit has written since 2021, which some sites look at. It is off until
you switch it on, and changes two bytes in the browser's memory and
nothing on the disk; see
[`/api/browser`](docs/API.md#the-consoles-browser-apibrowser).

## Install

Jailbreak the console and load kstuff (or kstuff-lite), which fake packages
need. Then start blep in one of these ways.

**With [Payload Manager](https://github.com/itsPLK/ps5-payload-manager).** This
repository is a source for it, so it also shows updates:

1. Open **Settings > Manage Sources > Add Source** and enter
   ```
   https://raw.githubusercontent.com/kemalsanli/blep/main/payloads.json
   ```
2. Download **blep** from the list and launch it. To have it after every
   jailbreak, add it to the autoload list after kstuff.

**By hand.** Get `blep_v0.12.0.elf` from
[Releases](https://github.com/kemalsanli/blep/releases) and send it to the ELF
loader:

```sh
nc -q0 <console> 9021 < blep_v0.12.0.elf     # or: socat -t 99999999 - TCP:<console>:9021 < blep_v0.12.0.elf
```

The console shows *blep 0.12.0 ready: http://&lt;console&gt;:2537*. Open that
address on your phone or computer. Give the console a fixed address in your
router, so links keep working.

To update, start the new version: it replaces the running one.

**Keep it in your network.** blep has no password. Whoever is on your network,
and every web page that you open there, can ask it to install a package; the
console shows each one under Downloads. Do not forward port 2537 to the
internet.

## Use and integrate

- [docs/INTEGRATION.md](docs/INTEGRATION.md): recipes for file servers (http
  and https), your own pages, phones, apps and scripts, the bookmarklet.
- [docs/LIBRARY.md](docs/LIBRARY.md): your file server as a shelf: how to make
  a folder readable, pictures, and the list as JSON.
- [docs/STANDARD.md](docs/STANDARD.md): what pages, apps, file servers and
  other installers agree on, so that they work together.
- [docs/API.md](docs/API.md): every endpoint, field and error code;
  [docs/openapi.json](docs/openapi.json) for programs (the console also
  serves it at `/api/openapi.json`). blep also accepts the request shape of
  flatz's Remote Package Installer.

Links can be `http://` or `https://`. The console downloads most links
itself, with the system's own certificate checks. A link with a query or one
that redirects (signed cloud links, GitHub release assets) goes through
blep instead, because the console's downloader adds its own query to every
request and breaks such links; see [docs/API.md](docs/API.md).

Before anything is installed, blep checks the link: the server must
answer, the file must be a PS4 or PS5 package, and it must fit in the free
space. Otherwise the answer says why, e.g.
`ERR not enough space: needs 45.6 GB, 30.1 GB free`.

## How it works

The console's installer service (`sceAppInstUtilInstallByPackage`) accepts a
URL as well as a file path. blep passes it the link and then follows the
installer's progress with `sceAppInstUtilGetInstallStatus`. It does not
download or store the package itself: the console downloads it straight to
where it installs, so a package needs its own size in free space, not
twice that. For a link that needs the relay, the console downloads from
blep on `127.0.0.1`, and blep fetches the requested byte ranges from the
original link.

Real-Debrid links are fetched through that relay as well, because it is
several times faster: the installer alone gets about 9.5 MB/s from a
server 60 ms away, and blep fetches ahead of it on up to 12 connections
into a bounded window in RAM (108 MiB for a PS5 package, 96 MiB for a PS4
package; 49 MB/s in a rehearsal on the console). The installer still
drives and installs while it downloads; nothing goes to disk; when it
pauses or cancels, blep stops and frees the window. If the window cannot
work, the link falls back step by step and never ends up slower than
without blep. [docs/API.md](docs/API.md#the-fast-relay) has the details.

## Status

blep is new, and tested on one console so far: a PS5 with firmware 4.03 and
kstuff-lite (2026-12-20 to 2026-12-23).

Works there:

- installs over plain HTTP and HTTPS, directly and through the relay: links
  that redirect, signed links, a 10 GB game at gigabit speed;
- every refusal of the check, and a newer version that replaces a running one;
- the *Install on PS5* button on a file server's page and in a NAS file
  manager, also in the console's own browser;
- Real-Debrid through the fast relay: 45 MB/s, against 9 MB/s without it;
- links behind a check, cancelling at every stage, and 30 jobs in a row;
- the clock, the browser switch, and a package's own name and picture.

Not tried yet: other firmwares, rest mode during an install, a game running
beside one, and most of the shelf of your file server on the TV.
[docs/console-checks.md](docs/console-checks.md) lists every check with its
result, and what is still open. On a computer, `make test` runs the whole
protocol against a simulated console.

If you try it on another firmware, an issue with the firmware, the version of
blep and what happened helps, whether it worked or not. [CHANGELOG.md](CHANGELOG.md)
has what each version brought.

## Build

Needs the [PS5 Payload SDK](https://github.com/ps5-payload-dev/sdk) (v0.50)
and LLVM with lld. On macOS: `brew install llvm lld`; the Makefile finds
Homebrew's LLVM by itself.

```sh
export PS5_PAYLOAD_SDK=/path/to/ps5-payload-sdk
make                          # blep.elf
make send PS5_HOST=<console>  # send it to the ELF loader on port 9021
make release                  # release/blep_v<version>.elf, payloads.json, icons.json
```

The file of a release can be built again byte for byte with the same SDK and
LLVM: `make release RELEASE_DATE=<last_update in payloads.json>`.

mbedTLS 3.6, Mozilla's root certificates and stackfix (the change to the
console's browser) are in `third_party/`, each pinned by a manifest with its
sha256; the build downloads nothing. To update them see
`tools/vendor_mbedtls.py`, `tools/roots.py` and `tools/vendor_stackfix.py`.

Without a console:

```sh
make host     # ./blep-host <port>: the same server with a simulated installer
make test     # protocol tests against it
make sanitize # the same tests under ASan+UBSan and TSan
make fuzz     # fuzz the string helpers, the HTTP parsers and client (needs LLVM's clang)
make check-vendored   # third_party/ still matches its manifests
python3 tools/testserver.py --dir <folder> --port 8000   # serve packages, log requests
```

## Credits

blep stands on the work of others:

- John Törnblom: the [PS5 Payload SDK](https://github.com/ps5-payload-dev/sdk),
  and [websrv](https://github.com/ps5-payload-dev/websrv)'s PKGInstall, the
  smallest example of installing a package from a URL.
- [flatz](https://github.com/flatz/ps4_remote_pkg_installer): the Remote
  Package Installer API for the PS4, whose request shape blep accepts.
- [kursadrrr/ps5dl](https://github.com/kursadrrr/ps5dl): the installer's
  metadata block must be zeroed to 0x70 bytes, and the layout of the install
  status.
- [Loopayeh/pkg-sender](https://github.com/Loopayeh/pkg-sender): installing
  from LAN URLs on the PS5.
- [OpenOrbis](https://github.com/OpenOrbis/OpenOrbis-PS4-Toolchain): the
  `libSceHttp` function signatures.
- Gary Riches' [PS5_ArtSwap](https://github.com/griches/PS5_ArtSwap): HTTPS
  from a payload needs a certificate callback, since a payload does not get
  the console's trusted roots.
- itsPLK's [ps5-pkg-manager](https://github.com/itsPLK/ps5-pkg-manager): how
  the console's downloader reads a package (the `.crc` probe, `Date` and
  `Last-Modified`).
- [etaHEN](https://github.com/etaHEN/etaHEN)'s PKG write-up: the installer's
  status words and error codes.
- [Mbed TLS](https://github.com/Mbed-TLS/mbedtls) (Apache-2.0 or
  GPL-2.0-or-later): the TLS client that checks Real-Debrid's certificate.
  The root certificates are Mozilla's, as extracted by the
  [curl project](https://curl.se/docs/caextract.html) (MPL-2.0).
- Yusuke Suzuki's change to WebKit's `Error.stack`
  ([bug 221184](https://bugs.webkit.org/show_bug.cgi?id=221184)), which the
  browser switch gives to the console's older engine.
- mihawk-99's [PS5_PayloadSDK](https://github.com/mihawk-99/PS5_PayloadSDK)
  probes: threads get 64 KiB of stack unless they ask for more.
- [EchoStretch](https://github.com/EchoStretch/kstuff-lite) and the others
  behind kstuff, without which no fake package installs.
- itsPLK's [Payload Manager](https://github.com/itsPLK/ps5-payload-manager),
  which can offer blep and keep it up to date.
- Howard Hinnant's [date algorithms](https://howardhinnant.github.io/date_algorithms.html),
  for the times in the log.

## License

Copyright (C) 2026 Kemal Sanlı. blep is free software under the GNU General
Public License, version 3 or later; see [LICENSE](LICENSE). It comes with no
warranty.

Parts by others keep their own licenses, which are in their folders:

| Part | In | License |
|---|---|---|
| Mbed TLS 3.6 | [third_party/mbedtls](third_party/mbedtls) | Apache-2.0 or GPL-2.0-or-later |
| Mozilla's root certificates | [third_party/roots](third_party/roots) | MPL-2.0 |
| stackfix, the change to the console's browser | [third_party/stackfix](third_party/stackfix) | MIT |

blep is not made or endorsed by Sony. PlayStation and PS5 are trademarks of
Sony Interactive Entertainment. Install only what you have a right to:
homebrew, and copies of what you own.
