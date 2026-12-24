# Your file server on the TV

Are your packages on a NAS or on a computer at home? Give blep the address of
the folder and it becomes a shelf: folders, pictures, names, sizes, a search,
and an **Install** button for each package that shows the progress in place.
It opens in any browser at `http://<console>:2537/library`, and on the TV from
a tile in the Media tab.

blep comes without any address, suggests none, and looks nowhere but at the
one you give it.

- [Set it up](#set-it-up)
- [Make a folder readable](#make-a-folder-readable): Caddy, nginx, Apache, IIS, a NAS
- [Pictures and names](#pictures-and-names)
- [The list as JSON](#the-list-as-json), for a server of your own
- [What blep reads](#what-blep-reads)
- [When it does not work](#when-it-does-not-work)

## Set it up

1. Open the folder in a browser on your phone or computer. You should see a
   list of your files. If not, see [below](#make-a-folder-readable).
2. On blep's page (`http://<console>:2537`) open **Your file server**, paste
   that address and tap **Save**. blep asks the server for its list and says
   how many packages and folders it found.
3. **Add it to Media**, if you want it on the TV: the tile has the name you
   gave the server.

The address must work from the console, so use the server's name or address on
your network, not `localhost`. `http://` and `https://` both work.

blep keeps one address: another one replaces it, and **Remove** forgets it.

## Make a folder readable

Any web server that lists a folder's files will do, as long as

- it asks for no password: the console's downloader cannot sign in, and
- it answers `Range` requests: the console reads a package in parts. Every
  server below does.

Everyone on your network can then read the folder. Do not open it to the
internet.

### Caddy

One program without an installer, for Windows, macOS, Linux and most NAS
systems. This is the shortest way from a folder to a list:

```sh
caddy file-server --browse --root /srv/games --listen :8080
```

The address is then `http://<that computer>:8080/`. In a Caddyfile:

```caddy
http://nas.local {
	root * /srv/games
	file_server browse
}
```

### nginx

```nginx
location /games/ {
	alias /srv/games/;
	autoindex on;
	autoindex_exact_size on;
	charset utf-8;
}
```

`autoindex_format json;` works too, but then browsers show the JSON.

### Apache

```apache
Alias /games /srv/games
<Directory /srv/games>
	Options +Indexes
	IndexOptions FancyIndexing NameWidth=* Charset=UTF-8
	Require all granted
</Directory>
```

### IIS

Turn on **Directory Browsing** for the folder, and add a MIME type for `.pkg`
(`application/octet-stream`): IIS answers 404 for file types that it does not
know.

### A NAS

A share (SMB, NFS, AFP) is not enough: blep speaks HTTP. Nearly every NAS runs
containers, and Caddy in one is enough. The folder is mounted read-only:

```sh
docker run -d --name games --restart unless-stopped -p 8080:80 \
  -v /volume1/games:/srv:ro caddy caddy file-server --browse --root /srv --listen :80
```

If the NAS has a web server of its own, its folder listing must be turned on.

### Python

`python3 -m http.server` lists a folder, and is good for a first look. It does
not answer `Range` requests, so do not install from it.

## Pictures and names

You need to do nothing: a package has its own name and picture inside, and
blep reads both when its card comes into view (some 60 KB and the picture),
one package at a time.

A picture of your own goes next to the package, under the same name:

```
Astro Explorer.pkg
Astro Explorer.png        or .jpg, .jpeg, .webp
```

It is used instead of the one inside, and shows at once. The console's
Downloads list shows it as well.

## The list as JSON

A server that makes its own answer can give blep a list as JSON: a file
manager, a download tool, or a file that you write by hand. It is an array of
entries, or an object with the array in `entries`:

```json
{
  "entries": [
    { "name": "Astro Explorer.pkg", "size": 1073741824 },
    { "name": "sp.pkg", "url": "/files/42/download", "title": "Space Puzzle", "icon": "covers/sp.webp" },
    { "name": "PS4", "dir": true },
    { "url": "homebrew.json", "title": "Homebrew", "dir": true }
  ]
}
```

| Field | Meaning |
|---|---|
| `name` | The file's name, as it is, not encoded. Without `url` it is also its address, next to the list. A picture with the same name but for its ending is its cover. |
| `url` | Its address: absolute, or relative to the list. |
| `title` | The name to show. Without it, blep shows the one inside the package. |
| `icon` | A picture's address, absolute or relative (PNG, JPEG or WebP; square looks best). |
| `size` | In bytes. |
| `dir` | `true`: a folder. |

Every entry needs a `name` or a `url`; the rest is optional. It is a package
when its `name` or the path of its `url` ends in `.pkg`; other files are left
out. Fields that blep does not know are ignored, so you can add your own, and an
answer that your server already gives may be enough as it is:

- `entries` can also be called `files` or `items`, `url` also `href`, `icon`
  also `cover`;
- instead of `"dir": true`, `"is_dir": true` or `"type": "directory"` (or
  `folder`, `dir`);
- `size` can be a text such as `"1.5 GB"`;
- `base`, when it starts with `name`, is the whole name (`serve` answers so).

What Caddy, nginx (`autoindex_format json`) and `serve` answer is understood.

**A folder's address** ends in `/`, or in `.json` for a list in a file. It is
directly below the folder of the list it is in. blep adds the missing `/` to
the name of a folder.

**One address for people and for blep.** blep asks with
`Accept: application/json, */*;q=0.5`. A server can answer this with JSON and
give browsers its page, both at the same address.

**By hand.** Put a `blep.json` into the folder and give blep its address
(`http://nas.local/games/blep.json`). That works on every web server, one that
does not list folders included.

## What blep reads

- From a page (HTML), only its links: those that end in `.pkg`, pictures, and
  folders directly below. Links up, for sorting, and to anywhere else are left
  out.
- Only entries on the same host as the address you gave; another port of it is
  fine. A list cannot send the console to another server, and neither can a
  redirect.
- Up to 5000 entries (pictures count), 4 MiB, and 1 MiB of names and addresses
  per folder. If a folder has more, the page says so; put some of it into
  folders of its own.
- A redirect of a folder is followed when it stays in that folder. When the
  address that you save redirects on the same host, blep keeps the one it leads
  to. When it leads to another host, blep names that host; enter it instead.
- blep asks when you open a folder, and never on its own. It stores the
  address and the name, nothing of the list.

Other websites cannot read the list through blep. Everyone on your network can
open `/library`, as they can open the file server itself.

## When it does not work

| blep says | Do this |
|---|---|
| blep reads http:// and https:// file servers only | A share's address (`smb://`, `\\nas\games`) does not work; [make the folder readable over HTTP](#a-nas) |
| the file server cannot be reached | Use an address that works from the console, not `localhost`; is the server on? |
| the file server does not show its folders (HTTP 403) | Turn the listing on (`autoindex on`, `Options +Indexes`, `browse`) or write a [`blep.json`](#the-list-as-json) |
| the file server asks for a password | Take the password off for this folder, or for the console's address |
| Saved, but there are no packages or folders in its list | The page makes its list with a script, or shows something else; write a `blep.json` |
| A package is there, but **Install** says no | See [what makes a link installable](integration.md#what-makes-a-link-installable) |
