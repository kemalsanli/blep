# Changes

The newest version first. `api` in [`GET /api`](docs/API.md#is-blep-running-get-api)
is still 1: what worked with an earlier version works with this one.

## 0.12.1 (2026-12-25)

- **Knows firmware 14.23, 14.40 and 14.42.** 0.12.0 knew firmwares up to 14.22
  and ended without a word on newer ones: no notice on the TV, and nothing at
  port 2537. Tested on 4.03; on these new ones it waits for the first report.
- blep itself is the same as in 0.12.0; the change is in the start code of the
  PS5 Payload SDK.

## 0.12.0 (2026-12-24)

The first public release. blep installs PKG files on a jailbroken PS5 from a link.

- **A standard:** what pages, apps, file servers and installers agree on, so that
  they work together ([docs/STANDARD.md](docs/STANDARD.md)). With a program that
  checks whether yours follows it, and the smallest installer that does.
- **Installs from a link:** `http://` and `https://`, one or several, from a web
  page, an install link, a share sheet, a script or a button on your own page
  ([docs/INTEGRATION.md](docs/INTEGRATION.md)). Each link is checked first, and a
  refusal says why.
- **Your file server as a shelf:** give blep the address of a folder on your NAS
  or computer, and its packages show up with names and pictures, also as a tile
  on the TV ([docs/LIBRARY.md](docs/LIBRARY.md)). Off until you set an address;
  blep brings none.
- **Names and pictures:** the console's Downloads list shows what the package
  says it is, not a file name.
- **In step with the console's Downloads list:** a download that you pause,
  continue or cancel there shows as that on blep's page and on every button.
- **A tile in the Media tab** for blep's page, with a QR code for your phone.
- **File hosters** through your own Real-Debrid account, and links behind a
  check that you pass in the console's browser. Only `.pkg` files, no archives.
- **A fast relay** for links that the console's own downloader cannot open or
  downloads slowly.
- **The console's clock** set from public time servers, which it cannot do itself
  with PSN blocked.
- **A switch for the console's browser** (firmware 5.50 and earlier), off until
  you turn it on.
- **A log** of installs and errors, 64 KiB at most, that is still there after a
  crash.

Tested on a PS5 with firmware 4.03 and kstuff-ng. The
[status](README.md#status) says what was not tried yet.
