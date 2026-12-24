# Integrating blep

blep does one thing: it installs a package on the PS5 from a link. This page
shows how to put that one tap wherever people find their packages, with the
result shown right there: no detour to another page, no confirmation.

These are recipes for blep. What a page, an app, a file server or another
installer has to do to work with all the others, blep or not, is on one page:
[the standard](standard.md). `tools/check_standard.py` says whether yours does.
The reference
for every endpoint is [API.md](api.md); the machine-readable
version is [openapi.json](openapi.json) (also at `GET /api/openapi.json`).

| You have | Use |
|---|---|
| A file server or NAS page on plain `http://` | [One line of script](#a-file-server-or-nas-page) |
| A file server on `https://` | [A reverse proxy](#on-https) |
| A folder of packages on a NAS or a computer, and a TV | [Your file server as a shelf](library.md): nothing to add to the server |
| Your own page or web app | [`data-blep-url` and `Blep.install`](#your-own-page) |
| A link to share in a chat or an email | [The install link](#the-install-link) |
| A link to a file hoster (MEGA, 1fichier, …) | A Real-Debrid token on blep's page (**File hosters**); then [any of these](api.md#file-hosters-through-debrid) |
| An iPhone | [A Shortcut in the share sheet](#iphone-and-ipad) |
| An Android phone | [What works](#android) |
| An app, a script, a server | [The HTTP API](#apps-scripts-and-servers) |
| Any web page with .pkg links | [The bookmarklet](#the-bookmarklet) |
| The PS5's own browser | [It works there too](#the-ps5s-own-browser) |
| A page made for the PS5's browser: a jailbreak host, a homebrew store | [Two calls, from `http://` or `https://`](#hosts-and-stores) |

All examples use `192.168.1.50` for the console. Give yours a fixed address
in your router (a DHCP reservation) so links and shortcuts keep working;
blep shows its address on the TV when it starts.

## A file server or NAS page

Add one line to the page that lists your files:

```html
<script src="http://192.168.1.50:2537/blep.js"></script>
```

Every link whose path ends in `.pkg` gets an **Install on PS5** button next
to it. A tap installs, and the button itself shows what happens:

| Button | Meaning |
|---|---|
| Install on PS5 | Ready. |
| Checking… | blep is checking the link (reachable, a package, fits). |
| Queued / Starting… | Handed to the console's installer. |
| Downloading 34% | The button fills as a progress bar. |
| Paused 34% | Paused under Downloads on the PS5; continue it there. |
| Installing… | Downloaded; the console is installing. |
| Installed ✓ | Done. |
| Sent to PS5 ✓ | The console has it; follow it under Downloads on the PS5. |
| Check on the TV | The link is behind a check that you pass in the console's browser. |
| Server busy… | The server with the file is busy; blep asks it again by itself. |
| Not enough space | Red; the tooltip says how much is needed and free. A tap retries. |
| Not a package / Link answered 403 / PS5 can't reach the link | Red, with the reason in the tooltip. A tap retries. |
| Can't reach PS5 · Retry | blep is not running or not on this network. |
| Status unavailable | blep stopped answering; the PS5 goes on by itself. A tap asks again. |

Lists that the page builds later (from JSON, after a search) get buttons
too. After a reload, packages that are installing or were installed show
their state again. The PS5 itself shows a notification for every download.

To install several at once, add a button with `data-blep-all` anywhere on
the page. It counts the packages that are not installed yet and installs
them all with one tap:

```html
<button data-blep-all>Install all on PS5</button>
```

The script is plain ES5 of about 20 KB, with no dependencies.

### Host a copy

Loading the script from the console works only while blep runs, so when
blep is off the buttons do not appear at all. To keep them, and to explain
why a tap fails, host a copy of [`web/blep.js`](https://github.com/kemalsanli/blep/blob/main/web/blep.js) with your
page and say where the console is. It is under the MIT license, so it fits into
any project.

```html
<script src="/js/blep.js" data-console="192.168.1.50:2537"></script>
```

`data-console` takes `host:port`, a full URL, or a path on your own server
(see below).

### On https

Browsers will not let an `https://` page call `http://192.168.1.50:2537`
(mixed content: Safari and Firefox block it; Chrome asks first). If your
server can proxy, forward a path to the console and point the script at
it. The browser then only talks to your own server:

```caddy
# Caddyfile
handle_path /blep/* {
	reverse_proxy 192.168.1.50:2537
}
```

```nginx
# nginx
location /blep/ { proxy_pass http://192.168.1.50:2537/; }
```

```html
<script src="/js/blep.js" data-console="/blep"></script>
```

Without a proxy, the script still works where it can. Where the browser
blocks the call, a button installs through an image request, which the
PS5's own browser allows: the button then says **Sent to PS5 ✓**, or **Not
installed** while the TV shows why. Where images are blocked too (most
desktop browsers upgrade them to `https://`), the button turns into
**Install via blep ↗**: a tap opens blep's install page, which every
browser allows.

On an `https://` page, load the script from your own server
([a copy](#host-a-copy)): the browser blocks a script from an `http://`
console.

## Your own page

Mark any element with the package's URL; the button appears next to it:

```html
<span data-blep-url="http://nas.local/PS5/game.pkg"
      data-blep-name="Astro Explorer"
      data-blep-icon="http://nas.local/PS5/game.png">Astro Explorer</span>
```

- `data-blep-name`: the name the console shows. Leave it out unless you know a
  better one than the package's own, which blep reads from it.
- `data-blep-icon`: a cover image; the console's Downloads list shows it.
  Without it that is the package's own picture.
- `data-blep="off"`: no button for this `.pkg` link.

### Your own button

Put `data-blep-url` on a `<button>` of your page and blep uses that button
instead of adding one. It keeps your styles and changes only its text, its
`data-blep-state` attribute and the `--blep-progress` CSS variable, so your
stylesheet draws each state:

```html
<button class="install" data-blep-url="http://nas.local/PS5/game.pkg">Install</button>
```

```css
.install[data-blep-state="downloading"] {
  background: linear-gradient(to right, #6fb5a5 var(--blep-progress), #293c35 var(--blep-progress));
}
.install[data-blep-state="done"] { background: #2e9d6a; }
.install[data-blep-state="refused"], .install[data-blep-state="failed"] { background: #ef9b8f; }
```

For an icon button, add `data-blep-label="off"`: blep leaves its content
alone and puts the state in the tooltip and `aria-label` instead. A file
manager can then show the state wherever it likes from the `blep:state`
event. The states are `idle`, `checking`, `queued`, `starting`, `downloading`,
`installing`, `done`, `handed`, `refused`, `failed`, `unreachable`, `lost`,
`link`, `captcha` and `waiting`; treat one that you do not know like `queued`.

Pages that redraw their lists (sorting, filtering, a new folder) can throw
the old buttons away: when the same link is drawn again, its button shows
the last state at once.

**Example: a file manager.** One on a NAS adds a small
console icon next to each `.pkg` row. It loads `blep.js` from the console
only when the page opens; if blep is not running, the script does not load
and no icon appears. On `load` it redraws its rows with the icons, and a
`blep:state` listener writes "PS5: Downloading 34%" under the file name.

To draw your own UI, call the script and listen to its events:

```js
Blep.install("http://nas.local/PS5/game.pkg", { name: "Astro Explorer" })
  .then(function (answer) {
    // blep's answer from POST /api/install: answer.ok, answer.ids, answer.results
  });

document.addEventListener("blep:state", function (e) {
  // e.target is the link; e.detail.state is one of the states above;
  // e.detail.job is the job from blep, e.detail.detail a reason for people.
});

Blep.enhance(document.getElementById("results"));   // add buttons in a part of the page
```

## The install link

Anywhere a link can go (a chat, an email, a note, a QR code):

```
http://192.168.1.50:2537/install?url=http%3A%2F%2Fnas.local%2FPS5%2Fgame.pkg
```

Opening it installs at once and shows the progress. Repeat `url=` for
several packages; add `name=` and `icon=` for one. It works from every
browser, `https://` pages included, because it is a plain link. Chat apps
that fetch link previews do not run the page's script, so a preview never
installs anything.

## iPhone and iPad

A Shortcut puts **Install on PS5** in the share sheet of every app, so a
link in Safari, Messages or Mail is two taps away. Make it once in the
Shortcuts app:

1. New shortcut, named *Install on PS5*. In its details, turn on **Show in
   Share Sheet** and set it to receive **URLs**.
2. **Get Contents of URL**: `http://192.168.1.50:2537/api/install`, method
   **POST**, request body **JSON**, with the fields `url` = *Shortcut Input*
   and `notify` = **true** (Boolean).
3. **Get Dictionary Value** for `error` in *Contents of URL*.
4. **If** *Dictionary Value* **has any value**: **Show Notification** with
   *Dictionary Value*. **Otherwise**: **Show Notification** "Sent to PS5".

The phone shows "Sent to PS5" or the reason, and the TV shows the
console's own download notification; with `notify` set, a refused link is
also explained on the TV. The first run asks for permission to find devices
on your local network; allow it.

## Android

Android cannot add a share-sheet action without installing an app, and
blep's page cannot register as one (that needs `https`). What works:

- The buttons on your file server's page, in Chrome or any browser.
- The [bookmarklet](#the-bookmarklet): on Android Chrome, type its name in
  the address bar and pick it from the suggestions.
- Copy the link, open blep's page from a home-screen shortcut, paste.
- Apps that turn a share into an HTTP request (for example HTTP Shortcuts)
  can do what the iPhone Shortcut does: POST `{"url": "<shared link>",
  "notify": true}` to `/api/install`.

## Apps, scripts and servers

Send the link, then follow the job until its state is final (`done`,
`handed`, `failed`). The answer to the POST already says whether the
install will start, so you can show refusals at once.

```sh
#!/bin/sh
# usage: ps5-install URL
answer=$(curl -s -d "$1" http://192.168.1.50:2537/api/install)
echo "$answer"
```

```python
import json, time, urllib.request

BLEP = "http://192.168.1.50:2537"

def install(url, name=None):
    body = json.dumps({"url": url, "name": name} if name else {"url": url}).encode()
    req = urllib.request.Request(BLEP + "/api/install", body,
                                 {"Content-Type": "application/json"})
    try:
        answer = json.load(urllib.request.urlopen(req, timeout=60))
    except urllib.error.HTTPError as e:          # 400: refused
        answer = json.load(e)
    if not answer["ok"]:
        raise RuntimeError(f'{answer["code"]}: {answer["error"]}')
    job_id = answer["ids"][0]
    while True:
        try:
            job = json.load(urllib.request.urlopen(f"{BLEP}/api/jobs/{job_id}"))
        except urllib.error.HTTPError:           # 404: dropped from the list
            return "handed"
        print(job["state"], job["done"], "/", job["total"])
        if job["state"] in ("done", "handed", "failed"):
            return job["state"]
        time.sleep(1)
```

```js
// Node 18+ or a browser on an http:// page
const BLEP = "http://192.168.1.50:2537";

async function install(url) {
  const answer = await (await fetch(`${BLEP}/api/install`, {
    method: "POST", headers: { "Content-Type": "application/json" },
    body: JSON.stringify({ url }),
  })).json();
  if (!answer.ok) throw new Error(`${answer.code}: ${answer.error}`);
  for (;;) {
    const r = await fetch(`${BLEP}/api/jobs/${answer.ids[0]}`);
    if (r.status === 404) return "handed";
    const job = await r.json();
    if (["done", "handed", "failed"].includes(job.state)) return job.state;
    await new Promise((ok) => setTimeout(ok, 1000));
  }
}
```

- Check `GET /api` with a short timeout first to tell "blep is not
  running" apart from other problems.
- On iOS, an app needs the local network permission
  (`NSLocalNetworkUsageDescription`) and, for plain `http`, an App Transport
  Security exception for local networking (`NSAllowsLocalNetworking`).
- Do not resend a request whose answer was lost; ask `GET /api/jobs`
  instead. Resending the same link while it is in progress is harmless,
  though: blep answers with the job that already has it.

## The bookmarklet

blep's own page (**Send from other devices**) offers a bookmarklet with the
console's address built in. Drag it to the bookmarks bar; on any page with
.pkg links (a directory listing, a forum post), click it, and the page gets
the same buttons as above. Where the page's security policy forbids loading
the script, it adds plain **Install on PS5 ↗** links instead, which open
blep's install page.

## The PS5's own browser

Pages with blep's buttons work in the console's browser too: the buttons
call blep on the same console, and the system notification appears at once.
The script is written for that browser's older WebKit. On the console,
`data-console="127.0.0.1:2537"` also works, whatever the console's network
address.

That browser is old: on firmware 4.03 it is WebKit of the Safari 13 era, so
modern syntax such as `?.` and `??` stops a page's script entirely. A page
made for the console should be plain ES5, with large buttons for the
controller.

**Your packages on the TV.** blep has a page for this: give it the address of
your file server's folder and add its tile to the Media tab
([LIBRARY.md](library.md)). The rest of this section is for a page of your own.

**A tile on the home screen.** [ps5-shortcut-payload-creator](https://github.com/kemalsanli/ps5-shortcut-payload-creator)
builds a small payload that adds a tile to the Media tab; the tile opens a
URL in the console's browser. Point it at a page that lists your packages
with blep's buttons and the console gets its own "store" for your NAS:

```sh
make URL='http://nas.local/?view=ps5' TITLE_NAME=Files TITLE_ID=FILE00001 ICON=files.png
make send PS5_HOST=192.168.1.50
```

Such a page takes about 200 lines: it
reads the folder as JSON, shows folders and `.pkg` files only, gives each
package a `<button data-blep-url>` labelled **Install**, and loads
`http://127.0.0.1:2537/blep.js`. When blep is not running it says so and
asks to start it from the payload launcher.

blep's own page needs no such payload: **Add blep to Media** on it adds a
tile that opens it. On the TV it shows a QR code that takes you to the same
page on your phone.

### Hosts and stores

A page that runs in the console's browser (a jailbreak host, a homebrew
store, a game list) finds blep at `http://127.0.0.1:2537` on every console,
the way such pages send payloads to elfldr on port 9021. What the page may
call depends on how it is served (measured on firmware 4.03, see
[API.md](api.md#browsers-cors-and-trust)):

| The page is on | Install with | It learns |
|---|---|---|
| `http://` | `fetch` to [`POST /api/install`](api.md#install-post-apiinstall), or `GET /?uri=` | The whole answer: job ids or the refusal's code, then the progress from `/api/jobs/<id>` |
| `https://` (GitHub Pages and the like) | An image: [`GET /api/install?as=image`](api.md#install-from-a-url) | Taken or not; the console then shows the download, or the refusal on the TV |
| either | Opening `http://127.0.0.1:2537/install?url=…` | Nothing: blep's page installs and shows the progress |

A page that already sends payloads with
`fetch("http://127.0.0.1:9021/?uri=" + encodeURIComponent(link))` installs a
package with the same call on port 2537. Encode the link: one sent as it is
works too, unless it has an `&` of its own (a signed link's query).

These two functions work from both (ES5, for the console's older WebKit):

```js
/* done(true) when blep runs on this console. */
function blepRunning(done) {
  var img = new Image();
  img.onload = function () { done(true); };
  img.onerror = function () { done(false); };
  img.src = "http://127.0.0.1:2537/favicon.svg?t=" + new Date().getTime();
}

/* done(true) when blep took the link and the download is starting;
   done(false) when it refused it (the TV says why) or is not running. */
function blepInstall(url, name, done) {
  var img = new Image();
  img.onload = function () { done(true); };
  img.onerror = function () { done(false); };
  img.src = "http://127.0.0.1:2537/api/install?as=image&url=" + encodeURIComponent(url) +
    (name ? "&name=" + encodeURIComponent(name) : "") + "&t=" + new Date().getTime();
}
```

The answer comes after blep's [check](#what-makes-a-link-installable),
usually within a second or two. Call `blepRunning` first to tell a refusal
from a console without blep. A page with `.pkg` links can use `blep.js`
instead: on `https://`, from [your own server](#host-a-copy) with
`data-console="127.0.0.1:2537"`; its buttons install through an image by
themselves.

## What makes a link installable

- The console must reach it: use your NAS's LAN address or name, not
  `localhost`, and not an address only your computer can reach.
- No login or cookies: the console cannot sign in. Use a share link or a
  token in the URL; links with a query are handled.
- The server must answer `Range` requests (all common servers do).
- It must be the file, not a page that leads to it.

## Troubleshooting

| You see | Cause | Fix |
|---|---|---|
| Can't reach PS5 | blep is not running, or the console is on another network | Start blep (add it to the payload launcher's autoload); check the address |
| Install via blep ↗ on the button | An `https://` page cannot call `http://`, and this browser blocks the image fallback too (or blep is not running) | Use a [reverse proxy](#on-https), or tap it to open blep's page |
| Link answered 403 / 401 | The link needs a login | Use a public share link or a token in the URL |
| Not a package | The link leads to a web page | Link the file itself |
| PS5 can't reach the link | The console cannot connect to that server | Use an address the console can reach |
| Not enough space | The tooltip says how much | Free space on the console |
| Sent to PS5 ✓, then nothing | blep lost sight of the job | Follow it under Downloads on the PS5 |
