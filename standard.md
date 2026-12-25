# The blep standard, version 1

**One way to install a package on the console from a link.**

A link to a `.pkg` file is all it takes to install a package on a jailbroken
PS5. Getting that link from where it is (a file server, a page, a chat, a
phone) to the console is the part that everybody has built again: each
installer with a port and a request of its own, and each file manager,
download tool and host page with one piece of code per installer, or none.
So people copy links from one device to the next, or carry USB drives.

None of this is hard. It was only never agreed on. This page is a proposal for
that agreement:

- **one address** on the console,
- **one request** that installs,
- **one set of answers** that say what happens and why,
- **one mark** for packages on a page, and **one list** for folders.

What follows it works together, without knowing about each other. A page that
marks its packages once works with every installer, now and later. An
installer that follows it has every page, app and file server from its first
day. And whoever sits in front of the TV picks the ones they like.

It is plain HTTP, JSON and HTML attributes, short on purpose. Everybody may
follow it, in any program under any license, without blep's code and without
asking. What is worth copying may be copied: [`blep.js`](https://github.com/kemalsanli/blep/blob/main/web/blep.js) and the
[schema of a list](list.schema.json) are under the MIT license, the
[example of an installer](https://github.com/kemalsanli/blep/blob/main/examples/installer.py) is in the public domain.
[blep](https://github.com/kemalsanli/blep/blob/main/README.md) is the first program that does. Where this text
leaves a question open, [ask it](https://github.com/kemalsanli/blep/issues): the
answer goes into the text, not into blep.

## Who does what

| You make | The least you do | What you get | Check it with |
|---|---|---|---|
| A web page with packages on it | [Nothing](#1-pages), if the links end in `.pkg`; one line for buttons | Every package gets a button that shows its progress | `check_standard.py page` |
| An app, a bot, a download tool, a host page | [One request](#2-sending-a-link) | It installs, and you know what happened | |
| A file server, a file manager, a NAS | [The folder list](#3-lists) that most web servers can make | Your folders are a shelf on the TV | `check_standard.py list` |
| A program that installs, on the console | [Four requests](#4-installers) | All of the above work with it | `check_standard.py installer` |

*Must*, *should* and *may* are meant as in
[RFC 2119](https://www.rfc-editor.org/rfc/rfc2119). Each rule has a number, so
that you can talk about it. A **package** is a PS4 or PS5 package file: its first
four bytes are `7F 43 4E 54` (`\x7fCNT`), `7F 46 49 48` (`\x7fFIH`) or
`7F 4C 49 48` (`\x7fLIH`). Recipes to copy are in
[INTEGRATION.md](integration.md) and [LIBRARY.md](library.md). Every field that
blep has is in [API.md](api.md) and, for programs, in
[openapi.json](openapi.json).

## Principles

When a rule is missing, these decide.

- **The link is the whole request.** A link to a `.pkg` file is enough;
  everything else (name, picture) is optional and found in the package.
- **One tap, in place.** A person taps once, stays on their page, and sees
  there what happens.
- **The answer says why.** A refusal comes at once, with a reason for people
  and a code for programs.
- **No middleman.** The console downloads from the server. There is no
  account, no directory of servers and no service on the internet, and an
  installer comes without any source built in.
- **Only add.** What works today works with every later version 1.

## 1. Pages

A page marks its packages. Any script that knows these marks, such as
[`blep.js`](api.md#the-button-script-get-blepjs), does the rest.

```html
<a href="/games/astro.pkg">Astro Explorer</a>
<button data-blep-url="/files/42/download">Install</button>
```

| Rule | | |
|---|---|---|
| **P-1** | must | A link whose path ends in `.pkg` is a package. It needs no mark; `data-blep="off"` on it means that it gets no button. |
| **P-2** | must | Any other element is a package when it has `data-blep-url`, with the package's address: absolute, or relative to the page like a link's. On a `<button>`, that button is used. |
| **P-3** | must | The address works from the console: not `localhost`, unless the page itself is on the console, and no login. |
| **P-4** | should | The page loads a script that makes the buttons: `blep.js` from the installer (`<script src="http://<console>:2537/blep.js">`). A page on `https://` cannot load that; it hosts a copy of its own and names the console: `<script src="/blep.js" data-console="<console>:2537">`. |
| **P-5** | may | `data-blep-name` and `data-blep-icon` give a name and a picture. Leave out what you do not know better than the package does. |
| **P-6** | must | The script says the state in `data-blep-state` on the button, and in the event `blep:state` on the marked element with `detail.state`. It is one of the job's [states](#states), or `idle`, `checking` (sent, no answer yet), `refused`, `unreachable` (no installer answers), `lost` (it does not answer any more) or `link` (the page cannot call the installer; a tap opens its page). A page treats one that it does not know like `queued`. |

## 2. Sending a link

The installer listens on TCP port **2537** of the console (*BLEP* on a phone's
keypad), over plain HTTP. In the console's own browser its address is
`http://127.0.0.1:2537`.

1. **Is it there?** `GET /api` answers

   ```json
   { "name": "blep", "version": "0.12.1", "api": 1, "features": ["job", "error-codes"] }
   ```

2. **Send.** `POST /api/install`, with `Content-Type: application/json` and a
   `Content-Length` (not in chunks, as .NET's `PostAsJsonAsync` sends it):

   ```json
   { "url": "http://nas.local/games/astro.pkg" }
   ```

   The answer comes once the link has been looked at. Taken (200) or refused
   (400):

   ```json
   { "ok": true, "ids": [7] }
   ```
   ```json
   { "ok": false, "error": "the server answered HTTP 404", "code": "http_status", "status": 404 }
   ```

   Everything else than 200 with `"ok": true` is a refusal. One without a `code`
   counts as `bad_request`.

3. **Follow.** `GET /api/jobs/7`, about once a second, until `state` is `done`,
   `handed` or `failed`:

   ```json
   { "id": 7, "name": "Astro Explorer", "url": "http://nas.local/games/astro.pkg",
     "state": "downloading", "done": 307000000, "total": 1073741824,
     "error": null, "message": "" }
   ```

   `done` and `total` are bytes; `total` is 0 while it is not known. `message` is
   for people and may be empty. `error` is the console's own error number as a
   text, or `null`. Two more fields may be there: `"paused": true` while the
   download is paused on the console, and `"cancelled": true` on a job that
   `failed` because the user cancelled it.

| Rule | | |
|---|---|---|
| **S-1** | must | Send the address of the file itself, which the console can reach without a login and which answers `Range` requests. Send it encoded, as a browser does (`%20`, `%C3%A9`): then a job's `url` is the same text. |
| **S-2** | must | Look for a name in `features`, never compare version numbers. |
| **S-3** | must | When an answer was lost, ask `GET /api/jobs` whether the link is there before you send it again. |
| **S-4** | must | Ignore fields that you do not know. Treat a `code` that you do not know like `bad_request`, and a `state` like `queued`. |
| **S-5** | must | A 404 for a job that you had is an end that you did not see: say so, as for `handed`, and do not call it installed or failed. Numbers can start again when the installer does, so compare the job's `url` as well before you believe a number that you kept. |
| **S-6** | should | Add `name` and `icon` (a picture's address) only when you have better ones than the package. |
| **S-7** | should | Show the reason when a link is refused: `error` is written for people. |

Where only a link can go (a chat, a QR code, a page on `https://`), use
`http://<console>:2537/install?url=<encoded link>`. Opening it installs. An
installer has it when `features` says `install-page`.

## 3. Lists

A file server takes part when a folder's address answers with a list of what
is in it. Most web servers can; some need it turned on.

- As **HTML**: the page that web servers make for a folder, with a link for
  each file and folder. Nothing has to be added.
- As **JSON**: an array of entries, or an object with the array in `entries`
  ([schema](list.schema.json)):

  ```json
  { "entries": [
      { "name": "Astro Explorer.pkg", "size": 1073741824, "icon": "astro.png" },
      { "name": "PS4", "dir": true } ] }
  ```

A server:

| Rule | | |
|---|---|---|
| **L-1** | must | The list and the packages can be read without a login. |
| **L-2** | must | Every entry has a `name` or a `url` (relative to the list, or absolute); one of them ends in `.pkg` for a package. A `name` is the file's name as it is, not encoded. `title`, `icon` (an address like `url`), `size` (bytes) and `dir` (`true` for a folder) are optional, and right when they are there. |
| **L-3** | must | The address of a list, and so of every folder, ends in `/` or in `.json`, and has no `?`. A folder's `name` in the JSON may leave out the `/`. |
| **L-4** | should | Folders are directly below the list they are in, on the same host and port: `ps4/` or `ps4.json`, not `ps4/index.json`. Packages and pictures are on the same host. Readers leave out the others. |
| **L-5** | must | The packages answer `Range` requests: the console reads them in parts. |
| **L-6** | should | A request whose `Accept` prefers `application/json` gets JSON; browsers may get a page at the same address. |
| **L-7** | should | A picture next to a package has the same name: `astro.pkg`, `astro.png`. |
| **L-11** | should | An address where nothing is gives 404, not a page. When a paused download goes on, the console asks for `<content id>.crc` next to the package, and with something else in it the install fails. |

A reader of lists:

| Rule | | |
|---|---|---|
| **L-8** | must | Use only what L-4 allows, so that a list cannot send a console anywhere else. |
| **L-9** | must | An entry without `url` is next to the list: encode its `name` for the address, and add the `/` to a folder's. Ignore fields that you do not know, and leave out an entry that you cannot use instead of refusing the list. |
| **L-10** | must | Come without a server's address built in. |

[LIBRARY.md](library.md#the-list-as-json) has the details, the other names that
common servers use for these fields, and how to set up Caddy, nginx, Apache,
IIS and a NAS.

## 4. Installers

Another program can do blep's part: on another console, or with other
features. Do you have one with an API of its own? Keep it, and answer these
four requests on port 2537 next to it: `GET /api`, `POST /api/install`,
`GET /api/jobs` and `GET /api/jobs/<id>`. [`examples/installer.py`](https://github.com/kemalsanli/blep/blob/main/examples/installer.py)
is a complete one in one short file, to read and to start from.

| Rule | | |
|---|---|---|
| **I-1** | must | Listen on TCP port 2537 of the console, over plain HTTP. When another program has the port, say so and leave it alone. |
| **I-2** | must | `GET /api` answers with your program's `name` and `version`, `"api": 1`, and [`features`](#features): a list of names, with only what is really there. |
| **I-3** | must | Send `Access-Control-Allow-Origin: *` with every answer below, refusals and the one to `OPTIONS` included, and answer `OPTIONS` (any 2xx) with `Access-Control-Allow-Headers: Content-Type` as well. Otherwise buttons on other pages do not work. |
| **I-4** | must | `POST /api/install` takes a JSON object with `url`, and optionally `name` and `icon`. A link that is taken gives 200 with `"ok": true` and its job's number, a whole number from 1, in the list `ids`. |
| **I-5** | must | A link that is refused gives 400 with `"ok": false`, a reason for people in `error`, and a [`code`](#codes). Another 4xx, with the same three, is only for a request that is wrong as such (too large, the wrong method). |
| **I-6** | must | Look at the link before the answer: the server answers, the file is a package, and it fits. |
| **I-7** | must | `GET /api/jobs/<id>` gives a job as [above](#2-sending-a-link), with one of these [states](#states), until its end and for some time after, so that somebody who asks once a second sees it. When it failed, `message` or `error` says why. A job that you do not know gives 404 with `"ok": false`, an `error` and the code `not_found`. |
| **I-8** | must | `GET /api/jobs` gives `{"jobs": [...]}`, the newest first. |
| **I-9** | must | Ignore fields that you do not know. |
| **I-10** | must | A link that is still being installed is the same job when it is sent again. |
| **I-11** | should | Serve `/install?url=` (`install-page`), `/blep.js` (`blep-js`), `/favicon.svg` (`favicon`) and `/api/install?as=image&url=` (`get-install`): links, buttons and pages on `https://` need them. The last one installs like a link that is sent, and answers with a picture when it took it, or else with an error and the reason on the TV. |
| **I-12** | must | Come without any source of packages built in. |
| **I-13** | may | Take the other forms that blep takes: several links, plain text, a form. [API.md](api.md#install-post-apiinstall) has them. |
| **I-14** | should | A feature, a code or a state of your own has your program's name in front (`myapp-queue`), so that one name never means two things. |

### Features

| Name | It has |
|---|---|
| `job` | `GET /api/jobs/<id>`. Everything that follows version 1 has it |
| `error-codes` | A `code` in refusals. Everything that follows version 1 has it |
| `install-page` | `GET /install?url=`, a page that installs the link and shows how it goes |
| `blep-js` | `GET /blep.js`, the script that makes buttons |
| `get-install` | `GET /api/install?as=image&url=`, which installs the link and answers with a picture |
| `favicon` | `GET /favicon.svg`: a page that can load it as a picture knows that an installer runs |

blep has [more](api.md#is-blep-running-get-api). Those names are taken: use one
only for the same thing.

### States

| `state` | Meaning |
|---|---|
| `queued` | Taken, and not started yet |
| `starting` | Started, and nothing to report yet |
| `downloading` | `done` of `total` bytes are there |
| `installing` | Downloaded; the console is installing it |
| `done` | Installed. The end |
| `handed` | The console has it, and the installer cannot say how it went. The end |
| `failed` | It did not work. The end |
| `captcha`, `waiting` | Optional: the user must pass a site's check first; the server is busy and will be asked again |

### Codes

| `code` | The link was refused because |
|---|---|
| `bad_url` | it is not an `http://` or `https://` link |
| `bad_request` | there was no link, an empty one, or the request makes no sense |
| `unreachable` | the console could not connect to the server |
| `http_status` | the server answered with an error; `status` is its number |
| `not_package` | the file is not a package |
| `no_space` | it does not fit; `needed` and `free` are bytes |
| `too_many` | too many links at once |

`not_found` is the one for a job that is not there. The others that blep has are
in [API.md](api.md#install-post-apiinstall).

## Check yourself

[`tools/check_standard.py`](https://github.com/kemalsanli/blep/blob/main/tools/check_standard.py) is one file, needs only
Python, and names the rule for everything that it finds:

```sh
curl -O https://raw.githubusercontent.com/kemalsanli/blep/main/tools/check_standard.py
python3 check_standard.py installer http://192.168.1.50:2537
python3 check_standard.py list http://nas.local/games/
python3 check_standard.py page http://nas.local/index.html
```

It installs nothing: an installer gets only links that it has to refuse. Add
`--install <link>` to follow a real package to its end, and `--json` for the
result as JSON, for example in your own tests. What nobody can see from outside,
such as how a page treats a state that it does not know, is for you to check.

It also tells what it did not check, such as the install when there was no link
to try. Does it say *Follows the standard*? Then say so where people see it, for
example: *Works with [blep](https://github.com/kemalsanli/blep) links (standard,
version 1).*

## Trust

There is no password. Whoever is on the network can send a link, and so can
every web page that is opened there. That is why

- an installer is for a home network. Never forward port 2537 to the internet;
- an installer shows on the console what it installs, or lets the console show
  it;
- everything that is not about installing a link (settings, the user's file
  server) must not be open to other pages: refuse a request whose `Origin`,
  `Sec-Fetch-Site` or `Host` is not your own page's;
- a link is not a secret here. A page that is open in the house can read
  `GET /api/jobs`, with every link in it. It can also learn which addresses at
  home answer, as an installer looks at each link and says what it found. The
  buttons need both, so do not install from an address with a password or a
  long-lived key in it.

## Changes

`"api": 1` stays while changes only add: a new field, request, code, state or
feature. That is why everyone must ignore what they do not know. A change that
would break someone gets a new number, and the old one keeps working next to
it for as long as it can.

Something is missing for your page, server or app?
[Open an issue](https://github.com/kemalsanli/blep/issues) that says who needs
it, and the smallest thing that would do. It becomes part of the standard once
one program does it and a second one wants it. You do not have to be, or like,
blep to have a say.

| Version | |
|---|---|
| 1 (2026-12-24) | The first. |
