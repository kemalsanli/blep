# blep API, version 1

blep runs on the console and listens on **TCP port 2537** (*BLEP* on a phone
keypad; no other PS5 payload is known to use it). Everything below
is relative to `http://<console>:2537`. The same API is described for
programs in [`openapi.json`](openapi.json), which the console also serves at
`GET /api/openapi.json`. For ready-made recipes (a button for your file
server, a phone shortcut, a script), see [INTEGRATION.md](integration.md).

- [Quick start](#quick-start)
- [The console's address](#the-consoles-address)
- [Is blep running? `GET /api`](#is-blep-running-get-api)
- [Install: `POST /api/install`](#install-post-apiinstall)
- [Install from a URL: `GET /api/install` and `GET /?uri=`](#install-from-a-url)
- [Refusals and error codes](#refusals-and-error-codes)
- [Jobs: `GET /api/jobs` and `GET /api/jobs/<id>`](#jobs)
- [Free space: `GET /api/space`](#free-space-get-apispace)
- [The console's clock: `GET /api/clock`](#the-consoles-clock-get-apiclock)
- [The console's browser: `/api/browser`](#the-consoles-browser-apibrowser)
- [A tile in the Media tab: `/api/tile`](#a-tile-in-the-media-tab-apitile)
- [Links behind a check](#links-behind-a-check)
- [File hosters through debrid: `/api/debrid`](#file-hosters-through-debrid)
- [The install page: `GET /install`](#the-install-page-get-install)
- [The button script: `GET /blep.js`](#the-button-script-get-blepjs)
- [Plain links over TCP](#plain-links-over-tcp)
- [What makes a link installable](#what-makes-a-link-installable)
- [Routes and the relay](#routes-and-the-relay), [the fast relay](#the-fast-relay)
- [Limits](#limits)
- [Browsers, CORS and trust](#browsers-cors-and-trust)
- [Compatibility](#compatibility)

## Quick start

```sh
# install
curl -d http://nas.local/PS5/game.pkg http://192.168.1.50:2537/api/install
# {"ok":true,"ids":[7],"results":[{"id":7,"size":10357127339}]}

# follow it
curl http://192.168.1.50:2537/api/jobs/7
# {"id":7,"state":"downloading","done":3070000000,"total":10346037248,...}
```

Or from a browser, a chat or a phone, open
`http://192.168.1.50:2537/install?url=http%3A%2F%2Fnas.local%2FPS5%2Fgame.pkg`:
the install starts at once and the page shows its progress.

## The console's address

blep has no discovery of its own yet. Give the console a fixed address in
your router (a DHCP reservation), or a name in your local DNS (Pi-hole,
your router), and use that everywhere. The start notification on the TV
shows the address: *blep 0.12.0 ready: http://192.168.1.50:2537*.

A script can also find consoles by asking `GET /api` on port 2537 of each
address in the local subnet; blep answers with `"name":"blep"`.

## Is blep running? `GET /api`

```json
{"name":"blep","version":"0.12.0","api":1,"address":"http://192.168.1.50:2537",
 "features":["install-page","job","error-codes","icon","openapi","blep-js","notify",
             "get-install","favicon","debrid","verified-tls","fast-relay","clock-sync",
             "browser-fix","captcha","cancel","media-tile","installed",
             "titles","library","log"]}
```

- `api` changes only when a change breaks clients.
- `address` is blep's address on the network, for other devices, also when the
  question came from the console itself (`127.0.0.1`); `null` without a network.
- `features` lists what this version offers; check for a feature rather than
  comparing version numbers.

| Feature | Meaning |
|---|---|
| `install-page` | `GET /install` exists |
| `job` | `GET /api/jobs/<id>` exists |
| `error-codes` | refusals carry `code` |
| `icon` | `POST /api/install` takes `icon` |
| `openapi` | `GET /api/openapi.json` exists |
| `blep-js` | `GET /blep.js` serves the [button script](integration.md#a-file-server-or-nas-page) |
| `notify` | `POST /api/install` takes `notify` |
| `get-install` | `GET /api/install` and `GET /?uri=` install too ([from a URL](#install-from-a-url)) |
| `favicon` | `GET /favicon.svg` serves blep's logo; a page that can load it as an image knows blep runs |
| `debrid` | [`/api/debrid`](#file-hosters-through-debrid) exists |
| `verified-tls` | Real-Debrid's certificate is [checked against built-in roots](#how-the-token-is-protected) before the token is sent. Listed only while blep's TLS client can be used; without it Real-Debrid is not called at all |
| `fast-relay` | The relay answers through blep's own client where it can, and Real-Debrid links are fetched [several times faster](#the-fast-relay); jobs carry `fast`, and `GET /api/fast` exists |
| `clock-sync` | blep [keeps the console's clock right](#the-consoles-clock-get-apiclock) from NTP servers, and `GET /api/clock` exists |
| `browser-fix` | [`/api/browser`](#the-consoles-browser-apibrowser) exists |
| `captcha` | A link to a VikingFile page installs once the user has [passed the site's check](#links-behind-a-check) on the console; jobs can have the states `captcha` and `waiting` |
| `cancel` | [`POST /api/cancel`](#jobs) exists |
| `media-tile` | [`/api/tile`](#a-tile-in-the-media-tab-apitile) and `address` above exist |
| `installed` | A `done` job says with `installed` whether the console still has the title |
| `titles` | Packages get [their own name and picture](#a-packages-own-name-and-picture) |
| `library` | [`/api/library`](#your-file-server-apilibrary) and the page `/library` exist |
| `log` | [`GET /api/log`](#what-went-wrong-get-apilog) exists |

## Install: `POST /api/install`

Send one or more links. The body can be any of:

| Body | Example |
|---|---|
| Plain links, one per line (any `Content-Type`) | `http://nas.local/PS5/a.pkg` |
| JSON, one link | `{"url": "http://nas.local/PS5/a.pkg", "name": "My Game", "icon": "http://nas.local/PS5/a.png"}` |
| JSON, several links | `{"urls": ["http://…/a.pkg", "http://…/b.pkg"]}` |
| JSON in the shape of flatz's Remote Package Installer | `{"type": "direct", "packages": ["http://…/a.pkg"]}`: the answer then also has `"status": "success"` and `"task_id"` (the first accepted job), which senders written for it look for |
| A form, fields in any order | `url=http%3A%2F%2Fnas.local%2FPS5%2Fa.pkg&name=My+Game` |

Optional JSON fields:

| Field | Meaning |
|---|---|
| `name` | Shown on the console and in the job list. Applies to `url` only. Leave it out, and [the package's own](#a-packages-own-name-and-picture) is used. |
| `icon` | An image URL; the console's Downloads list shows it as the cover. Applies to `url` only. Leave it out, and the package's own picture is used. |
| `route` | `direct` or `relay` (see [Routes](#routes-and-the-relay)). Leave it out. |
| `notify` | `true` also shows a refused link on the TV, with the reason. For senders that cannot show it themselves, such as a phone shortcut. Accepted links need no notice: the console announces every download. |
| `check` | `false` skips [the check](#what-makes-a-link-installable). Leave it out. |

A form takes `name`, `icon` and `notify=1` as well; `uri` is another name for
`url`, and both can repeat.

Before a link reaches the console's installer, blep checks it: the server
must answer, the file must start like a PS4 or PS5 package, and it must fit
in the free space. **The answer comes after the check**, so it says at once
whether the install will start:

```json
{"ok": true, "ids": [7, 8],
 "results": [{"id": 7, "size": 48318382080},
             {"id": 8, "duplicate": true},
             {"error": "not enough space: needs 45.6 GB, 30.1 GB free",
              "code": "no_space", "needed": 48964190208, "free": 32319381504}],
 "error": "not enough space: needs 45.6 GB, 30.1 GB free", "code": "no_space",
 "needed": 48964190208, "free": 32319381504}
```

- `ids`: the accepted jobs. `results`: one entry per link, in the order sent.
- `size`: the package size in bytes, when the server said.
- `duplicate`: the link was still in progress; `id` is the job that has it.
  The same link is never installed twice at once.
- When some links were refused, the top level repeats the first refusal
  (except its `status` in the Remote Package Installer shape, where that
  key is `"success"`; the refused link's own result keeps it).
- When no link was accepted, the status is 400 and the body is a
  [refusal](#refusals-and-error-codes).

### A package's own name and picture

Without a `name` and an `icon` the console's Downloads list would show a file
name. A package carries both, so blep reads them from it when the install
starts: some 60 KB and the picture, not the package.

- A `name` that is only the file's name, with or without `.pkg`, counts as
  none. Any other `name`, and any `icon`, stays as it was sent.
- The job has the file's name until then. Once the picture is there the job
  says so with `"cover": "/cover/<content id>.png"`, a path on blep itself,
  which other sites may load as well. blep keeps the last 8 of them, in
  memory.
- An update of a PS4 game is named as the game is; blep adds `(update)`.
- It is an extra: a server that does not answer within 4 seconds, or does not
  serve parts of a file, costs the install nothing but that time, and the
  file's name stays.

## Install from a URL

For callers that can only load a URL: an `<img>` on an `https://` page, a
page that sends payloads to elfldr, a QR code.

`GET /api/install?url=<link>` takes the fields of a form body in the query:
`url` or `uri` (repeat it for several), `name` and `icon` for the first
link, and:

| Parameter | Meaning |
|---|---|
| `as=image` | Answer as an image: a 1×1 SVG when a link was taken, status 400 when not, so an `<img>`'s `onload` and `onerror` tell which. A refused link is also shown on the TV, with the reason. Requests whose `Accept` starts with `image/` get this without the parameter. |
| `notify=1` | Show a refused link on the TV. |

Without `as=image` the answer is the JSON of `POST /api/install`.
When a link that blep follows leads back to this address, blep answers itself
with 403: a server cannot have it install something else that way.

Encode the link with `encodeURIComponent`. A link sent as it is (its
value starts with `http://` or `https://`) is taken without decoding, so
its own escapes such as `%2B` and `%20` stay; it still breaks at an `&` of
its own, such as in a signed link's query. An encoded value is decoded
once. A value that keeps `http://` readable but escapes the rest
(`encodeURI`, or Python's `quote(link, safe=":/")`) is taken as it is, so
use `encodeURIComponent`.

```html
<img src="http://127.0.0.1:2537/api/install?as=image&url=http%3A%2F%2Fnas.local%2FPS5%2Fgame.pkg"
     onload="taken()" onerror="refusedOrNotRunning()">
```

`GET /?uri=<link>` does the same in the shape in which elfldr, the payload
loader on port 9021, takes payloads: a page that sends payloads with
`fetch("http://127.0.0.1:9021/?uri=" + encodeURIComponent(link))` installs a
package with the same call on port 2537. When a browser opens that URL as a page (`Accept:
text/html`), blep answers `303 See Other` with
[`/install?uri=…`](#the-install-page-get-install), and that page installs
and shows the progress; the redirect itself installs nothing, so the link
is installed once.

## Refusals and error codes

```json
{"ok": false, "error": "the server answered HTTP 404", "code": "http_status", "status": 404}
```

`error` is a reason for people, in English. `code` is for programs:

| `code` | Meaning | Extra fields |
|---|---|---|
| `bad_url` | Not an `http://` or `https://` link, too long, or a link to blep itself | |
| `bad_request` | No link in the request, or a bad `route` or `icon` | |
| `unreachable` | The console could not connect to the server | |
| `http_status` | The server answered with an error | `status` |
| `not_package` | The file is not a PS4 or PS5 package (often a download page) | |
| `no_space` | The package does not fit | `needed`, `free` (bytes) |
| `too_many` | More than 16 links in one request, or 32 jobs in progress | |
| `not_found` | `GET /api/jobs/<id>`: no such job; `POST /api/cancel`: no such job in progress | |
| `debrid` | The link could not be resolved through Real-Debrid, or the token was not kept; `error` says why | |
| `installer` | `POST /api/cancel`: the console's installer did not let go of the package; cancel it under Downloads | |
| `tile` | The [tile](#a-tile-in-the-media-tab-apitile) could not be added; `error` says why | |
| `library` | The [file server](#your-file-server-apilibrary) gave no list; `error` says why | |
| `library_unset` | No file server is set | |
| `own_page` | A page of another site asked for something that is only for [blep's own page](#for-bleps-own-page), with status 403 | |
| `browser` | The [switch for the console's browser](#the-consoles-browser-apibrowser) could not be set; `error` says why | |

New codes may be added; treat an unknown code like `bad_request`.

### For blep's own page

Any page can install a link, follow the jobs and cancel them. The settings, the
log and your file server are not for every site that you visit: `/api/debrid`,
`/api/browser`, `/api/tile`, `/api/log` and `/api/library` with all below it carry
no CORS headers, and a request that a page of another site made (`Origin`,
`Sec-Fetch-Site`, or a public name in `Host`) is refused with status 403 and code
`own_page`. blep's own page, opened by the console's address, and programs such
as `curl` are not affected.

## Jobs

`GET /api/jobs/<id>` returns one job; `GET /api/jobs` returns
`{"jobs": [...]}` with the last 32, newest first.

```json
{"id": 7, "name": "game.pkg", "url": "http://nas.local/PS5/game.pkg", "icon": "",
 "route": "direct", "state": "downloading", "content_id": "EP0001-PPSA00001_00-0000000000000001",
 "system": "transferring", "done": 3070000000, "total": 10346037248,
 "error": null, "message": "", "created": 1797733918}
```

| `state` | Meaning |
|---|---|
| `captcha` | The link is [behind a check](#links-behind-a-check) that the user must pass in the console's browser. `message` says what is awaited. |
| `waiting` | blep has the link, but the server that keeps the file does not give it now: mostly it is too busy (HTTP 429 or 503). blep asks it again every 30 seconds at most, for an hour. The user has nothing to do. |
| `queued` | Accepted; not yet handed to the console's installer. |
| `starting` | Handed over; no progress reported yet. |
| `downloading` | `done` and `total` are bytes. |
| `installing` | Downloaded; the console is installing it. |
| `done` | Installed. **Final.** |
| `handed` | The installer stopped reporting the package before blep saw it finish; check Downloads on the console. **Final.** |
| `failed` | `error` holds the console's error code as `"0x…"`, `message` a reason. **Final.** |

- `system` is the installer's own word: `transferring`, `paused`,
  `promoting`, `playable` (done), `error`, `none`.
- `paused` is there, and `true`, only while the user has paused the download
  under Downloads on the console. The job stays `downloading`; it goes on when
  the user continues it there.
- `cover` is there once blep has [the package's own
  picture](#a-packages-own-name-and-picture).
- `installed` is there only for a `done` job, once blep has asked the console:
  `true` while the console has the title, `false` when the user has deleted
  it. Offer the package again then. It speaks of the whole title: an update
  or an add-on deleted on its own is not noticed.
- `fast` is there only for a job with `"route": "relay"` whose requests the
  [fast relay](#the-fast-relay) answers. It names what served the relay's
  last request of a mebibyte or more for the job: `"window"` or `"plain"`
  (also for a link on the window rung whose request was answered plain).
  It goes away when the legacy relay answers or the link was handed back
  to the installer.
- To follow a job, ask `GET /api/jobs/<id>` once a second until the state is
  final. A job dropped from the list answers 404 `not_found`; treat that as
  `handed`. Numbers start at 1 again when blep does, so compare `url` as well
  before you follow a number that you kept.
- `POST /api/cancel` with `{"id": <job>}` ends a job at any stage: a page
  that waits for the user is closed, and the console's installer is asked to
  drop a package it is downloading. The console keeps one install per
  package: other jobs in progress with the same `content_id` end with it.
  The job stays in the list as `failed`
  with `"cancelled": true` and the message `cancelled`. While the installer
  is still looking at the link the job says `cancelling` first; should the
  installer then not let go of it, the job goes on and `message` says so.
  404 `not_found`: no such job is in progress. 409 `installer`: the console's
  installer did not let go of it, or blep does not know it there
  (`handed`); cancel it under Downloads.
- A download that the user cancels under Downloads on the console ends the
  same way: `failed` with `"cancelled": true`, and the message `cancelled on
  the console`. That takes a few seconds, or half a minute when less than some
  200 MB were missing: the console says the same of an install that has ended,
  so blep then looks whether the title is there. When it was there before
  (an update, say), blep cannot tell, and the job ends as `handed`. Sending the
  link again is a new install.
- `POST /api/clear` removes the finished jobs from the list.

Installer error codes blep explains in `message`:

| `error` | `message` |
|---|---|
| `0x80A30002`, `0x80B21104` | not enough free space |
| `0x80A30004`, `0x80A3000A`, `0x80A30017` | install the base game first |
| `0x80A3000C` | close the game first |
| `0x80A3000D` | the console's system software is too old |
| `0x80A30016` | already installed |
| `0x80B22xxx` | the server answered HTTP xxx (e.g. `0x80B22403`: 403) |

## Free space: `GET /api/space`

```json
{"free": 335371370496, "total": 673865203712, "path": "/user"}
```

The most free space among the console storage (`/user`) and an extended
storage drive (`/mnt/ext0`, `/mnt/ext1`).

## The console's clock: `GET /api/clock`

A jailbroken console's clock drifts: the console sets it through PSN,
which is usually blocked. A wrong clock breaks the dates of certificates
and checks such as Cloudflare's Turnstile. So blep keeps it right: two
seconds after it starts, and then every 6 hours, it asks
`time.cloudflare.com`, `time.google.com` and `pool.ntp.org`, in that
order, over SNTP (UDP port 123) and takes the first valid answer. When the
clock is 2 seconds or more off, blep sets it, asks the same server again
to see that the time took, and shows it once on the TV: *blep: clock was
78 min fast, set from time.cloudflare.com*. When no server answers, it
asks again 10 minutes later.

```json
{"checked": 1797733918, "server": "time.cloudflare.com", "offset_ms": -4680412,
 "set": true, "offset_after_ms": 1, "error": null}
```

| Field | Meaning |
|---|---|
| `checked` | When the last check ended, in seconds since 1970, by the clock after it. `null` until the first check is over; every other field is `null` then too, and `set` is `false`. |
| `server` | The server whose answer was used; `null` when none answered. |
| `offset_ms` | How far the true time was ahead of the console's clock: negative when the clock was fast. `null` when no server answered. |
| `set` | The check set the clock. |
| `offset_after_ms` | With `set`: the offset when the same server was asked again, two seconds later. `null` otherwise, or when that answer did not come. |
| `error` | `null`, or why no server answered (each server's reason: `"no server answered: time.cloudflare.com: no answer in 2 s; …"`), or why the clock could not be set, or that it was set but is still 2 s or more off. |

An answer counts when it is 48 bytes long, comes from a server (mode 4)
that is synchronized (leap indicator not 3) at stratum 1 to 15, carries
the request's transmit timestamp back as its originate timestamp, and has
a transmit timestamp of its own. Each server gets 2 seconds. One valid
answer is enough: servers are not compared with each other.

## What went wrong: `GET /api/log`

The kernel's log is gone after a crash. blep keeps a short record of its own in
`/data/blep/log`, also behind **Log** at the end of its page:

```
2026-12-23 20:13:40 blep 0.12.0 started, firmware 4.03
2026-12-23 20:13:58 job 1: Astro Explorer, 10.31 GB from nas.local, direct
2026-12-23 20:16:41 job 1 installed
2026-12-23 20:18:02 refused a link to nas.local: the server answered HTTP 404
2026-12-23 20:18:09 (the same 3 more times)
2026-12-23 20:31:25 the last run did not end by itself: the console went off or crashed, or blep was stopped
```

- An install takes two lines. Beyond that only errors are written, and the
  start and end of blep. If blep itself crashes, a line says where.
- The file never gets larger than 64 KiB: its older half goes when it is full.
- Links are not in it, only their servers, because links can hold keys.
  Tokens are not in it either. Names of packages are.
- Times are UTC, by the console's clock.

Like [your file server](#your-file-server-apilibrary), it is not for pages of
other sites. When you report a problem, add it.

## The console's browser: `/api/browser`

The browser of firmware 5.50 and earlier writes the lines of JavaScript's
`Error.stack` in a form that WebKit gave up in February 2021: a function
without a name is `https://…/a.js:3:14` there, and `@https://…/a.js:3:14`
in every WebKit since. Scripts that expect the current form misread the old
one. With this switch on, blep gives the browser the current form.

It is **off until someone switches it on**, here or on blep's page under
**The console's browser**, and stays as it was set when blep starts again.
What it does is two bytes in the memory of each web process (pages that
apps show inside themselves run in such processes too); nothing on the
console's disk changes. Off puts the two bytes
back, in the pages that are open too. The code is
[stackfix](https://github.com/kemalsanli/blep/blob/main/third_party/stackfix). It writes only where the 72 bytes
around the place are the expected ones.

`GET /api/browser`:

```json
{"ok": true, "needed": true, "on": true, "state": "active",
 "engine": "4.03, 4.50, 4.51", "changed": 3, "unsupported": 0, "failed": 0}
```

`POST /api/browser` with `{"on": true}` or `{"on": false}` sets the switch
and answers the same. On, the browser follows a moment later: `state` right
after the `POST` can still be `waiting`. Off is answered when the open pages
are as shipped again, or after a second.

| Field | Meaning |
|---|---|
| `needed` | `false` on firmware 6.00 and later, whose browser writes the current form already. The switch cannot be put on there. |
| `on` | The switch. |
| `state` | `off`; `restoring` (off, but an open page still has the change, because it could not be changed back; blep keeps trying until the page is closed, and one that is started again before that comes back switched on); `waiting` (on, and no page process is open or ready yet); `active` (the open ones have the change); `unsupported` (blep does not know this engine and left it alone); `failed` (an open one could not be changed; the next one is tried again); `not-needed`. |
| `engine` | The firmware versions that ship the engine found, `"found by search"` for an engine blep has no entry for but that has the same code, or `null` before one was seen. |
| `changed`, `unsupported`, `failed` | Web processes since blep started. The browser starts new ones often. One that had the change already is not in `changed`. |

A `POST` without a true or false `on` gets a
[refusal](#refusals-and-error-codes) with code `bad_request`. One that
cannot be done (not needed, or the setting could not be saved) gets status
409 and code `browser`, and nothing changes.

## A tile in the Media tab: `/api/tile`

`POST /api/tile`, or **Add blep to Media** on blep's page, puts a tile named
*blep* in the Media tab of the console's home screen. It opens
`http://127.0.0.1:2537/` in the console's browser. There, blep's page shows a
QR code of its address on the network, so a phone can go on from the TV.

The tile is only a link: it does not start blep. While blep does not run, the
browser says that it cannot connect. Delete it on the home screen like any
other app.

`GET /api/tile` and a `POST` that worked answer

```json
{"ok": true, "added": true}
```

`added` is `false` when the tile's files are not there or are those of another
version; a `POST` then writes them. It writes two files, in
`/user/app/BLEP00001/sce_sys`. When the console refuses the tile, the answer
is a [refusal](#refusals-and-error-codes) with status 409 and code `tile`, and
files that were not there before are removed again.

## Your file server: `/api/library`

blep can keep the address of one file server that you name, and show its
packages on the page `/library`. [LIBRARY.md](library.md) says how to set it
up and what blep reads. blep comes without any address.

These endpoints are [for blep's own pages](#for-bleps-own-page) and for
programs: what your server lists is not for every site you visit.

| Request | Answer |
|---|---|
| `GET /api/library` | `{"ok":true,"set":false}`, or the setting |
| `POST /api/library` with `{"url":"…","name":"…"}` | Asks the server for its list; keeps the address when that worked. `name` is optional. An empty `url` removes it |
| `GET /api/library/list?path=` | One folder. `path` is a folder's `path` from an earlier list; empty for the first folder |
| `GET /api/library/title?url=` | What the package itself says: `{"ok":true,"name":"…","content_id":"…","icon":true}`; an empty `name` when it does not say |
| `GET /api/library/cover?url=` | The picture inside the package (PNG) |
| `POST /api/library/tile` | Adds a tile with the server's name to the Media tab; it opens `/library` |

```json
{"ok":true,"set":true,"url":"http://nas.local/games/","name":"My games","tile":false,
 "folders":2,"packages":7}
```

`folders` and `packages` are there only in the answer to a `POST` that set the
address. A list:

```json
{"ok":true,"name":"My games","path":"",
 "folders":[{"name":"PS4","path":"PS4/"}],
 "packages":[{"name":"game.pkg","url":"http://nas.local/games/game.pkg","size":10307921510,
              "icon":"http://nas.local/games/game.png"}],
 "truncated":false}
```

`size`, `icon` and `title` are missing when the server does not tell them. To
install a package, send its `url` to [`POST /api/install`](#install-post-apiinstall).

| Status | When |
|---|---|
| 400 | The address cannot be used, or the `path` or `url` is not on the file server |
| 403 | Another site's page asked |
| 404 | No file server is set (`library_unset`), or the package has no picture |
| 502 | The file server gave no list; `error` says why |
| 500 | `POST`: the setting could not be saved on the console |
| 503 | blep is asking the server too many things already, and no turn came within 6 s; try again |

## Links behind a check

VikingFile gives the link to a file only to a person who passed a check on
the file's page (Cloudflare Turnstile). Send blep the address of that page,
`https://vikingfile.com/f/<id>`, like any other link:

1. blep asks the site's API for the file's name and size. A file that is
   gone, is not a `.pkg` or does not fit gets a
   [refusal](#refusals-and-error-codes) at once.
2. The job starts in the state `captcha`, and the page opens in the
   console's browser. The user passes the check there. Pressing Download on
   the page is not needed.
3. The page gets the link from the site. blep reads it from the memory of
   the browser's network process, about a second later, and checks that it
   leads to a package of the size the site named.
4. blep closes the page (the home screen comes up, as with the PS button)
   and the job goes on like any other.

blep does not solve the check or go around it, and changes nothing in the
browser or on the page: it only reads. When the site does not let the
console's browser pass, blep cannot help.

- Once blep has the link the user is not asked again. When the server that
  keeps the file is too busy, answers with an error of its own (HTTP 5xx) or
  not at all, the page closes and the job is `waiting`: blep asks again by
  itself. If that takes more than an hour the job fails; the page's address
  sent again later goes on without a check if the link works by then, or its
  server is only busy. Only a link that
  is of no use three times in a row (it is gone, or leads to another file)
  makes blep open the page again.
- blep remembers the links of the last 32 pages until it ends, and also
  takes a link that the browser still holds from before. Only when such a
  link no longer works does the page open.
- Several pages take turns: the next one opens when the link of the one
  before is there, or its job has ended. A job that is `waiting` holds up no
  other.
- When the page was closed, `message` says so. For half a minute blep still
  takes its link when it comes, and the same link sent again opens the page
  again (the answer has `"duplicate": true` and the same id). Then the job
  fails, and the next page opens. *Open the page again* and *Try again* on
  blep's page send the link again.
- After 10 minutes without a link the job fails and the page closes. When
  the page gave a link that is of no use, `message` says why.
- A link whose host Real-Debrid handles goes there instead, with no check.

## File hosters through debrid

With a Real-Debrid account set, a link whose host Real-Debrid handles
(MEGA, 1fichier, Rapidgator and the others in its
[list](https://api.real-debrid.com/rest/1.0/hosts/domains)) goes to
Real-Debrid first. The direct link it answers with is then checked and
installed like any other link, so it must still be a package: blep installs
`.pkg` files only, never archives. Links to any other host never go to
Real-Debrid.

`GET /api/debrid`:

```json
{"ok": true, "service": "real-debrid", "configured": true, "user": "name", "premium": true,
 "tls": "verified"}
```

`tls` is `"verified"` while blep's TLS client can be used. Otherwise it is
`"unavailable"`, `tls_reason` says why (`"out of memory"`, `"no usable
source of random numbers"`), and every call to Real-Debrid fails until it
is usable again; see [below](#how-the-token-is-protected).

`POST /api/debrid` with `{"service": "real-debrid", "token": "<API token>"}`
checks the token with Real-Debrid and keeps it on the console;
`{"token": ""}` removes it. The answer is the one of `GET`; a token
Real-Debrid refuses gets a [refusal](#refusals-and-error-codes) with code
`debrid`. No answer ever contains the token. blep's page has the same
setting under **File hosters**.

When Real-Debrid will not take a link (a direct Dropbox or MediaFire file
link, say, or the account cannot), blep tries the link itself; if that
fails too, the refusal carries Real-Debrid's reason. Links to an address,
a one-word host or a `.local`, `.lan`, `.home`, `.arpa` or `.internal` name
never go to Real-Debrid.

In the [job list](#jobs) a job that went through Real-Debrid has
`"debrid": true`, and its `url` is the link that was sent, not the direct
one. The same hoster link sent again while in progress gets the same job
without asking Real-Debrid again.

The package comes through [the fast relay](#the-fast-relay) where that can be
used: the console's own downloader gets some 9 MB/s from Real-Debrid, where the
relay got 45 MB/s on the same line (firmware 4.03).

### How the token is protected

blep talks to `api.real-debrid.com` with its own TLS client (mbedTLS 3.6,
TLS 1.2 and 1.3) and sends the token only after the server's certificate
passed every check: it chains to one of the root certificates built into
blep (Mozilla's list, 113 roots, dated in `third_party/roots/`), it names
`api.real-debrid.com`, and it is valid on the console's date. Someone who
redirects your traffic (DNS or ARP spoofing) gets no token: the call
fails, and the refusal says why, for example

```json
{"ok": false, "code": "debrid",
 "error": "Real-Debrid's certificate could not be checked (not issued by a trusted authority)"}
```

Other reasons: `self-signed`, `issued for another name`, `expired` and
`not valid yet` (both followed by the console's date). There is no
fallback to an unchecked connection after such a refusal.

Things to know:

- **A proxy that opens TLS** (a filtering router or security appliance
  that presents its own certificate for every site, with its own root
  installed on your computers) makes these calls fail: blep does not know
  that root, and it cannot be added. A proxy or DNS entry that passes the
  TLS connection through untouched is fine.
- **The console's date.** A date earlier than the moment blep was built
  (a timestamp stamped into it by the build) is certainly wrong; blep then
  checks certificates against that build timestamp, does not hold "not
  valid yet" against them, and a refusal says `checked against the build's
  date …` instead of `the console's date is …`. A date that is too far
  ahead makes certificates look expired: set the console's date, or let
  it sync.
- **The root list ages.** If Real-Debrid ever moves to an authority newer
  than this blep's list, hoster links stop until blep is updated.
- **If the TLS client cannot run** on a console (no source of random
  numbers, or no memory), Real-Debrid is not called at all: there is no
  unchecked way around it. blep finds this out when it starts, before it
  accepts anything, and nothing a server sends has a part in it. `GET
  /api` then lacks `verified-tls`, `GET /api/debrid` says `"tls":
  "unavailable"` with the reason, setting a token is refused, and hoster
  links are tried as they are. Out of memory is tried again after a
  minute; a random source that fails stays failed until blep is started
  again. The kernel log says `TLS: not usable …`.
- The token is stored on the console in `/data/blep/debrid`, readable by
  other payloads.
- This covers the calls to Real-Debrid's API. The package itself comes over
  [the fast relay](#the-fast-relay) or is downloaded by the console's installer.

## The install page: `GET /install`

A page on the console that installs at once and shows the progress. Link to
it from anywhere: a file server, a chat, a phone shortcut. Because opening
it is a plain navigation, it works in every browser, from `https://` pages
too, where a script could not call the API.

| Parameter | Meaning |
|---|---|
| `url` | The link to install. Repeat it for several (up to 16); all of them install. |
| `uri` | The same as `url` (elfldr's name for it). |
| `name` | Name for one link. |
| `icon` | Cover image for one link. |
| `job` | Comma-separated job ids: show their progress instead (the page switches to this after it installs, so a reload never installs again). |

```html
<a href="http://192.168.1.50:2537/install?url=http%3A%2F%2Fnas.local%2FPS5%2Fgame.pkg">Install on PS5</a>
```

`GET /?url=<link>` opens the main page with the link in the box instead.

## The button script: `GET /blep.js`

A script for pages that list packages: it adds an **Install on PS5** button
next to every `.pkg` link, installs with one tap, and shows the progress in
the button. It uses only the endpoints on this page. See
[INTEGRATION.md](integration.md#a-file-server-or-nas-page).

| Attribute | On | Effect |
|---|---|---|
| `data-console` | the `<script>` tag | blep's address: `host:port`, a URL, or a path behind a reverse proxy. Default: where the script came from. |
| `data-blep-url` | any element | Its package; a button appears next to it. On a `<button>` that button itself is used. |
| `data-blep-label="off"` | your `<button>` | Leave its content alone; the state goes to `title` and `aria-label`. |
| `data-blep-name`, `data-blep-icon` | a link or element | The name and cover the console shows. |
| `data-blep="off"` | a `.pkg` link | No button. |
| `data-blep-all` | a `<button>` | Installs every package on the page that is not installed yet. |

On every button blep sets `data-blep-state` (`idle`, `checking`, `queued`,
`starting`, `downloading`, `installing`, `done`, `handed`, `refused`,
`failed`, `captcha`, `waiting`, `unreachable`, `lost` when blep stopped
answering, and `link` where the page can reach blep neither
by call nor by image: a tap then opens blep's install page) and the CSS variable `--blep-progress` (`0%` to
`100%`), and fires `blep:state` on the link or element with
`detail = {state, text, detail, job}`. `window.Blep` has `version`, `base`,
`install(url, {name, icon})` and `enhance(root)`.

## Plain links over TCP

The first bytes of a connection decide the protocol: a link (`http:` or
`https:`, any case) means plain mode, anything else is HTTP. Send links,
one per line; each line gets one reply after the check:

```
OK <id>
ERR <reason>
```

```sh
echo http://nas.local/PS5/game.pkg | nc 192.168.1.50 2537
```

The connection closes 300 ms after the last whole line, so this returns at
once. A last line without a newline is taken when the client closes its
side or after 2 s. Up to 64 links per connection. A refused link is also
shown on the TV.

## What makes a link installable

- The console must reach it: a LAN address or a public server, not
  `localhost` on another machine.
- No login or cookies: the console cannot sign in. Use a share link or a
  token in the URL.
- The server must answer `Range` requests (most do): the console reads a
  package in pieces.
- It must be the file itself, not a page that leads to it.

## Routes and the relay

Measured on firmware 4.03: the console's downloader fetches `http://` and
`https://` links itself and follows redirects, but it appends
`?&product=0287&serverIpAddr=…&r=…` to every request, the redirect target
included. A signed link then fails (HTTP 403). So:

- **direct**: links without a query that do not redirect go straight to the
  console's downloader, with the system's own certificate checks.
- **relay**: links with a query, or that redirect (the check finds out),
  are downloaded by the console from
  `http://127.0.0.1:2537/relay/<link in base64url>/package.pkg`; blep fetches
  the requested ranges from the original link and passes them on.
- A **Real-Debrid link** goes through the relay too when the fast relay
  can serve it from a window (below); otherwise it stays direct.
- `"route": "direct"` always means direct, and `"route": "relay"` the relay.

A download belongs to the console, not to blep. A direct one goes on when blep
ends, and after a restart of the console it goes on by itself, close to where
it was, without blep (measured). A relayed one needs blep for its bytes: it
goes on when blep runs again, since its address holds the original link.

### The fast relay

Measured on a console (firmware 4.03, a Real-Debrid server 62 ms away): the
installer alone downloads at 9.2 to 9.5 MB/s, because the console gives a
connection a small receive buffer; the console's HTTP library, which the
relay used until 0.6, reaches 1.9 MB/s. blep's own client (raw sockets with
a 512 KB receive buffer, TLS by mbedTLS with the certificate checked
against built-in roots) reaches 7 to 8 MB/s on one connection and, in a
rehearsal on the console, 49 MB/s on twelve.

The installer keeps driving: it asks the relay for the package in requests
of 18 MiB (PS5 packages) or 16 MiB (PS4 packages), two at a time, and
installs while it downloads. From 0.7.0 the relay answers each request in
the first of these ways that works:

| | How | Speed (measured, same line) |
|---|---|---|
| **window** | blep fetches ahead of the installer: blocks of half a request (9 or 8 MiB), each on a connection of its own, up to 12 at once (one fewer than Real-Debrid's `chunks` allows), into at most 12 buffers in RAM. The installer's requests are answered from those in order. | 49 MB/s in the rehearsal |
| **plain** | one connection of blep's own for exactly the bytes of one request | about 12 MB/s (two requests at a time) |
| **hand-back** | `302` to the link itself: the installer fetches that range, and every later one on that connection of its own, from the link | 9.5 MB/s (direct) |
| **legacy** | the console's HTTP library, as before 0.7.0 | 1.9 MB/s |

Which links start where:

- A Real-Debrid link (no query, no redirect) starts on **window** if a
  probe through blep's own client passes: the first 64 KiB are asked for
  and the answer must be a `206` for exactly that range with the size the
  check saw, from a server on the internet, for a file of at least 256 MiB,
  and Real-Debrid must allow at least 4 connections. If not, the link stays
  **direct**, as before.
- A link that was relayed before (a query, or a redirect) starts on
  **window** when the file has at least 256 MiB (with 6 connections, since
  nothing says how many the server allows), else on **plain**. Its redirect
  is followed again when the target stops answering.
- A link to a server on the user's own network, a link whose server's
  certificate blep's client refuses, and every link while blep's TLS client
  cannot be used, are relayed the legacy way.
- Small requests (the installer's probes, the file's last 11 MiB, a PS4
  package's irregular first request) are answered plain; the first 64 KiB
  and up to three more ranges of at most 64 KiB are kept per link and
  answered from memory when asked again.

A link moves down when a rung fails, for ten minutes, and never to
something slower than it had without blep:

- A window that fails (a block failed five times in a row, the server
  refuses the connections, the installer does not read in order) leaves
  the link on plain.
- Plain fails when a request cannot be opened in three tries, or when the
  server cuts three bodies in a row. Then a link the installer can fetch
  itself is handed back to it; only a link it cannot fetch (a query, a
  redirect), or one that was sent with `"route": "relay"`, goes to the
  legacy relay. The same holds for a single request the fast relay cannot
  serve (no plain connection free, no memory): a `302` for the first
  kind of link, the legacy relay for the second.
- A rate guard watches both fast rungs of a link that can be handed back:
  a window that delivered under 10 MB/s for 30 s while the installer
  waited for bytes, or plain connections that brought under half of that
  each over 30 s of waiting for the server, hand the link back. (A link
  that cannot be handed back is not judged: the rung below would only be
  slower.)
- Of the hoster links that are sent at the same time, four get a window;
  the others stay direct, as without blep, because sharing two plain
  connections would be slower than the installer alone.

**One file, never two.** The probe notes the file's size and its `ETag`
and `Last-Modified`. Every later answer must be a `206` for exactly the
range asked, name the same size, and carry the same validators; one that
the probe saw and that is missing later counts as changed. When an answer
fails that test, no byte of it is passed on, and that download is over:
what the installer already has is the old file's, so neither a redirect to
the link nor the legacy relay may finish it. Every further request for
the link is answered `502` until its job has ended (it fails; send the
link again to start over). A response that merely cannot be completed
(a connection broke) ends short, and the installer asks for the rest from
the first missing byte (measured).

**Memory and traffic.** A window never holds more than its 12 blocks:
108 MiB for a PS5 package, 96 MiB for a PS4 package. All windows together
never hold more than 216 MiB: every buffer is counted before it is mapped,
and 12 slots and 12 connections are shared (two installs get 6 each, four
get 3). When another window starts, the ones that run give their highest
blocks up at once to make room. Nothing is written to disk. blep never
runs ahead of the installer by more than its window, and it follows the
installer:

| The installer… | blep |
|---|---|
| reads slower than the line | the window fills, then fetching follows the installer's rate |
| stops reading (connections open) | no request after the window is full; 10 s after the last byte went into the installer's sockets the window is parked: connections closed, memory freed but for the blocks under the responses that hang (at most two); it goes on, without fetching those again, when the installer reads again |
| closes its connections (cancel) | nothing new at once; connections closed after 1 s, memory freed after 5 s, the window gone after 15 s |
| finishes a request and asks nothing more | fetching stops after 3 s; the window is gone after 15 s |
| the job ends, fails or is cancelled | everything goes at once |

`GET /api/fast` shows what is held right now (diagnostic; fields may be
added):

```json
{"fast": {"windows": 1, "workers": 12, "connections": 12, "mapped": 100663296,
          "reserved": 100663296, "cached": 131072, "plain": 0,
          "handshakes": 1, "handshakes_peak": 3,
          "links": [{"host": "22-4.download.real-debrid.com", "total": 2228944896,
                     "mode": "window", "conns": 32, "hand_back": true,
                     "plain_bytes": 19005440,
                     "window_bytes": 905969664,
                     "window": {"id": 1, "state": "running", "block": 8388608,
                                "requests": 2, "waiting": 0, "sending": 1, "quiet_ms": 3,
                                "slots": 12, "workers": 12, "in_use": 12,
                                "mapped": 100663296, "next": 1027604480,
                                "fetched": 1004535808, "delivered": 905969664,
                                "connections": 124, "waits": 310, "retries": 0,
                                "stalls": 0, "rescues": 0, "refused": 0, "parks": 0,
                                "jumps": 0, "holes": 0}}]}}
```

`mapped` is the RAM the windows hold and `reserved` the number that is kept
under 216 MiB (it also counts buffers being mapped or given back at this
moment); `connections` is what the windows have open to servers. A link's
`mode` is `window`, `plain`, `hand-back`, `legacy` or `changed`, and
`hand_back` says whether it may be given back to the installer; a window's `requests` are the installer's requests it is
answering, of which `waiting` wait for bytes and `sending` are handing
bytes to the installer, and `quiet_ms` is how long ago the installer last
took a byte. It never shows a link's address, only its host. The kernel log has a line
per window when it starts and ends, with its counters, and one every ten
seconds while it runs.

**Certificates.** The fast relay reads `https://` through blep's own
client, which accepts a server only when its certificate chains to a
built-in root and names the host ([as for Real-Debrid](#how-the-token-is-protected)).
The legacy relay fetches through the console's own HTTP library, which a
payload cannot give the console's trusted roots: there, relayed HTTPS keeps
a download private and checks the host name, but does not prove the server
is genuine. Direct downloads use the system's own checks.

## Limits

| Limit | Value |
|---|---|
| Links per request | 16 |
| Links per plain connection | 64 |
| Jobs kept | 32 (finished ones are dropped first) |
| Request body | 64 KiB |
| Request head | 8 KiB |
| Link length | 2047 bytes |
| File server: a folder's list | 4 MiB read, 5000 entries, 1 MiB of names and addresses; `truncated` says that there was more |
| File server: questions at once | 3, of which 2 for single packages |
| Log | 64 KiB |
| Fast relay: RAM | 12 blocks: 108 MiB (PS5 package), 96 MiB (PS4 package); never more than 216 MiB over all windows |
| Fast relay: connections to servers | 12 for windows, 2 for plain requests |
| Fast relay: windows at once | 4 (further hoster links stay direct) |
| Fast relay: links known at once | 16 |

## Browsers, CORS and trust

Every response carries `Access-Control-Allow-Origin: *`, so pages on other
origins can call the API. The exceptions are the settings, the log and your
file server: they are [for blep's own page](#for-bleps-own-page).

From an `http://` page (a NAS, a file server, a host on your network),
`fetch` to blep works in every current browser, the PS5's included.

From an `https://` page, a call to `http://` is mixed content. Measured in
the PS5's own browser (firmware 4.03, `AppleWebKit/605.1.15 …
Version/14.0`), from an `https://` page to `http://127.0.0.1:2537`:

| Request | Result |
|---|---|
| `fetch` (also with `mode: "no-cors"`), `XMLHttpRequest` | Blocked: `Not allowed to request resource` |
| `<script src>` | Blocked |
| `<img src>` | Loads |
| Opening the URL (a link, `location.href`) | Works |

`localhost` behaves like `127.0.0.1`. So an `https://` page installs with an
image ([`as=image`](#install-from-a-url)) or by opening
[`/install`](#the-install-page-get-install). Desktop browsers block the
`fetch` too (Chrome asks for local network permission), and most of them
upgrade such image requests to `https://`, which blep does not serve: there
only the link works, or a call from your own server.

There is no authentication. Anyone on your network can send links, and a web
page can open an install link or load one as an image, just as anyone on it
can send code to the payload loader on port 9021. With a debrid token set,
they can also install hoster links through your account; no answer gives
the token back, and it only leaves the console for Real-Debrid's API over a
connection whose certificate blep checked
([how](#how-the-token-is-protected)). blep runs only while you have it
started.

## Compatibility

`api` stays 1 while changes only add: new fields, new endpoints, new codes,
new `features`. Clients must ignore fields they do not know.
