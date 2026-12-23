# One way to install from a link

A console, a web page, a file server and a phone app can only work together
when they agree on a few small things. This page is that agreement, for
everyone who wants to take part, with or without blep's code. It is short on
purpose: plain HTTP, JSON and HTML attributes, and no library is needed.

| You make | You implement | Then |
|---|---|---|
| A web page with packages on it | [Pages](#1-pages) | Every package gets a button that shows its progress |
| An app, a bot, a download tool, a console host | [Sending a link](#2-sending-a-link) | It installs with one request |
| A file server, a file manager, a NAS | [Lists](#3-lists) | Its folders are a shelf on the TV |
| A program that installs, on the console | [Installers](#4-installers) | All of the above work with it |

*Must*, *should* and *may* are meant as in RFC 2119. Recipes to copy are in
[INTEGRATION.md](INTEGRATION.md) and [LIBRARY.md](LIBRARY.md), every field is
in [API.md](API.md), and [openapi.json](openapi.json) is for programs.

## Principles

- **The link is the whole request.** A link to a `.pkg` file is enough;
  everything else (name, picture) is optional and found in the package.
- **One tap, in place.** A person taps once, stays on their page, and sees
  there what happens.
- **The answer says why.** A refusal comes at once, with a reason for people
  and a code for programs.
- **No middleman.** The console downloads from the server. There is no
  account, no directory of servers and no service on the internet, and an
  installer comes without any source built in.

## 1. Pages

A page marks its packages. Any script that knows these marks, such as
[`blep.js`](API.md#the-button-script-get-blepjs), does the rest.

- A link whose path ends in `.pkg` is a package. It needs no mark.
- Any other element is one when it has `data-blep-url`, the package's address.
  On a `<button>`, that button is used.
- `data-blep-name` and `data-blep-icon` may give a name and a picture. Leave
  out what you do not know better than the package does.
- `data-blep="off"` on a link means that it gets no button.

```html
<a href="/games/astro.pkg">Astro Explorer</a>
<button data-blep-url="/files/42/download">Install</button>
```

The script tells the page what happens: `data-blep-state` on the button, and
the event `blep:state` on the marked element, with the states in
[API.md](API.md#the-button-script-get-blepjs). A page must treat a state that
it does not know like `queued`.

## 2. Sending a link

The installer listens on TCP port **2537** of the console, over plain HTTP. In
the console's own browser its address is `http://127.0.0.1:2537`.

1. **Is it there?** `GET /api` answers with JSON that has `"api": 1` and a list
   of `features`. Look for a feature, not for a version number.
2. **Send:** `POST /api/install` with

   ```json
   { "url": "http://nas.local/games/astro.pkg" }
   ```

   The answer has `ok`, and `ids` with a job for the link; or `ok: false` with
   `error` (for people) and `code` (for programs).
3. **Follow:** `GET /api/jobs/<id>`, about once a second, until `state` is
   `done`, `handed` or `failed`. A 404 means that the job is no longer listed;
   the console has it.

A sender

- must send the address of the file itself, which the console can reach
  without a login and which answers `Range` requests;
- must not send the same link again because an answer was lost. Ask
  `GET /api/jobs` instead;
- should send `name` and `icon` only when it has better ones than the package;
- must ignore fields that it does not know, and treat a `code` that it does not
  know like `bad_request`.

Where only a link can go (a chat, a QR code, a page on `https://`), use
`http://<console>:2537/install?url=<encoded link>`. Opening it installs.

## 3. Lists

A file server takes part when a folder's address answers with a list of what
is in it, without a login:

- as **HTML**, the page that web servers make for a folder, with a link for
  each file and folder. Nothing has to be added; or
- as **JSON**, an array of entries or an object with the array in `entries`:

  ```json
  { "entries": [
      { "name": "Astro Explorer.pkg", "size": 1073741824, "icon": "astro.png" },
      { "name": "PS4", "dir": true } ] }
  ```

  Each entry must have a `name` or a `url`; one of them ends in `.pkg` for a
  package. `title`, `icon`, `size` and `dir` are optional. [LIBRARY.md](LIBRARY.md#the-list-as-json) has the details.

A server

- should answer JSON when the request's `Accept` header prefers
  `application/json`, and may show browsers a page at the same address;
- should put a picture next to a package under the same name
  (`astro.pkg`, `astro.png`) when it has one;
- must answer `Range` requests for the packages.

A reader of lists

- must only use entries on the list's own host, and folders directly below the
  list, so that a list cannot send a console anywhere else;
- must ignore fields that it does not know, and leave out an entry that it
  cannot use instead of refusing the list;
- must not come with a server's address built in.

## 4. Installers

Another program can do blep's part: on another console, or with other
features. Pages, apps and file servers then work with it as they are. It

- must answer `GET /api` with its own `name` and `version`, with `"api": 1`,
  and in `features` with [only what it really does](API.md#is-blep-running-get-api);
- must implement `POST /api/install`, `GET /api/jobs` and
  `GET /api/jobs/<id>` as in [API.md](API.md), with the same states and codes;
- must send `Access-Control-Allow-Origin: *` with these answers, so that
  buttons on other pages work;
- must check a link before it answers `ok: true`: the server answers, the file
  is a package, and it fits;
- should serve `/install?url=`, `/blep.js` and `/favicon.svg`: links, buttons
  and pages on `https://` need them;
- must come without any source of packages built in.

`tests/test_host.py` runs the whole protocol against blep's desktop build and
shows, as code, what a client may rely on.

## Changes

`"api": 1` stays while changes only add: a new field, endpoint, code, state or
feature. That is why everyone must ignore what they do not know. A change that
would break someone gets a new number, and the old one keeps working next to
it for as long as it can.

Something is missing for your page, server or app? Open an issue and say what
you want to build.
