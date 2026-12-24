#!/usr/bin/env python3
"""Makes the documentation's website from docs/ and site/.

    python3 -m pip install markdown-it-py==4.4.0
    python3 tools/site.py build/site

.github/workflows/pages.yml puts the result on the branch gh-pages. Each page is
there as HTML and as the text it was made from; llms.txt lists them. A link to a
page, a heading or a picture that is not there stops it.
"""

import html
import os
import re
import shutil
import sys

from markdown_it import MarkdownIt

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
REPO = "https://github.com/kemalsanli/blep"
SITE = "https://kemalsanli.github.io/blep"
# file in docs/, name in the menu, what it is
PAGES = [
    ("STANDARD.md", "Standard", "The agreement: pages, senders, lists and installers that work together"),
    ("INTEGRATION.md", "Integrate", "Recipes: a button for your page or file server, phones, apps and scripts"),
    ("LIBRARY.md", "File server", "Your file server as a shelf on the TV, and the list as JSON"),
    ("API.md", "API", "Every request, field and code of blep"),
]
COPIED = ["openapi.json", "list.schema.json"]


def read(*name):
    with open(os.path.join(ROOT, *name), encoding="utf-8") as f:
        return f.read()


def slug(text, seen):
    """The name GitHub gives a heading."""
    name = re.sub(r"[^\w\- ]", "", text.strip().lower()).replace(" ", "-")
    n = seen.get(name, 0)
    seen[name] = n + 1
    return f"{name}-{n}" if n else name


def address(name):
    return name[:-3].lower() + ".html"


def page(title, about, current, body, extra=""):
    menu = "".join(f'<a href="{address(n)}"{" aria-current=page" if n == current else ""}>{label}</a>'
                   for n, label, _ in PAGES)
    return f"""<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<meta name="color-scheme" content="dark light">
<title>{html.escape(title)}</title>
<meta name="description" content="{html.escape(about)}">
<link rel="icon" href="blep.svg" type="image/svg+xml">
<link rel="stylesheet" href="style.css">
{extra}</head>
<body>
<a class="skip" href="#content">To the text</a>
<header class="top"><nav aria-label="Pages"><a class="home" href="./"><img src="blep.svg" alt="">blep</a>{menu}<a href="{REPO}">GitHub</a></nav></header>
{body}
<footer><p>blep is free software (GPL, version 3 or later); the standard is for everybody. Not made or endorsed by Sony. PlayStation and PS5 are trademarks of Sony Interactive Entertainment. Install only what you have a right to: homebrew, and copies of what you own.</p></footer>
</body>
</html>
"""


RULE = re.compile(r"^\| \*\*([ISLP]-\d+)\*\* \|", re.M)    # can be linked to: standard.html#i-6


class Doc:
    def __init__(self, name):
        self.name, self.text = name, read("docs", name)
        self.md = MarkdownIt("commonmark", {"html": False}).enable("table")
        self.tokens = self.md.parse(self.text)
        self.ids, self.toc, self.title = {n.lower() for n in RULE.findall(self.text)}, [], name
        seen = {}
        for n, t in enumerate(self.tokens):
            if t.type != "heading_open":
                continue
            inline = self.tokens[n + 1]
            text = "".join(c.content for c in inline.children if c.type in ("text", "code_inline"))
            where = slug(text, seen)
            t.attrSet("id", where)
            self.ids.add(where)
            if t.tag == "h1":
                self.title = text
            elif t.tag == "h2":
                self.toc.append((where, text))


def link(href, doc, docs, wrong, pictures):
    """Where a link of docs/ leads on the website."""
    if re.match(r"[a-z][a-z0-9+.-]*:", href, re.I):
        return href
    file, _, part = href.partition("#")
    if not file or file in docs:
        if part and part not in docs[file or doc.name].ids:
            wrong.append(f"{doc.name}: {href}: there is no such heading")
        return (address(file) if file else "") + ("#" + part if part else "")
    if file in COPIED:
        return file
    where = os.path.normpath(os.path.join("docs", file))
    if where.startswith("..") or not os.path.exists(os.path.join(ROOT, where)):
        wrong.append(f"{doc.name}: {href}: there is no such file")
    if where.lower().endswith((".png", ".svg", ".jpg")):
        pictures.add(where)
        return os.path.basename(where)
    return f"{REPO}/blob/main/{where}" + ("#" + part if part else "")


def render(doc, docs, wrong, pictures):
    for t in doc.tokens:
        for c in t.children or []:
            if c.type == "link_open":
                c.attrSet("href", link(c.attrGet("href"), doc, docs, wrong, pictures))
            elif c.type == "image":
                c.attrSet("src", link(c.attrGet("src"), doc, docs, wrong, pictures))
    out = doc.md.renderer.render(doc.tokens, doc.md.options, {})
    out = out.replace("<table>", '<div class="wide"><table>').replace("</table>", "</table></div>")
    out = re.sub(r"<thead>(?=\s*<tr>(\s*<th></th>)+\s*</tr>)", '<thead class="empty">', out)
    out = re.sub(r"<td>(<strong>[ISLP]-\d+</strong>)</td>", r'<td class="rule">\1</td>', out)
    out = re.sub(r'<td class="rule"><strong>([ISLP]-\d+)<', lambda m: f'<td class="rule" id="{m.group(1).lower()}"><strong>{m.group(1)}<', out)
    out = re.sub(r'<h([23]) id="([^"]+)">(.*?)</h\1>',
                 r'<h\1 id="\2">\3<a class="at" href="#\2" aria-label="Link to this part">#</a></h\1>', out, flags=re.S)
    toc = "".join(f'<a href="#{i}">{html.escape(t)}</a>' for i, t in doc.toc)
    text = doc.name[:-3].lower() + ".md"
    return (f'<div class="page"><aside class="toc"><div><nav aria-label="On this page">{toc}</nav></div></aside>\n'
            f'<main id="content">\n{out}'
            f'<p class="source">This page as <a href="{text}">text</a>, or '
            f'<a href="{REPO}/blob/main/docs/{doc.name}">on GitHub</a>, where you can suggest a change.</p>\n</main></div>')


def main():
    if len(sys.argv) != 2:
        print(__doc__)
        return 2
    out = sys.argv[1]
    if os.path.exists(out) and not os.path.exists(os.path.join(out, ".nojekyll")):
        sys.exit(f"error: {out} is there, and not a website that this made")
    shutil.rmtree(out, ignore_errors=True)
    os.makedirs(out)
    docs = {name: Doc(name) for name, _, _ in PAGES}
    wrong, pictures = [], {"web/blep.svg", "site/style.css"}

    def write(name, text):
        with open(os.path.join(out, name), "w", encoding="utf-8") as f:
            f.write(text)

    for name, _, about in PAGES:
        doc = docs[name]
        body = render(doc, docs, wrong, pictures)
        text = name[:-3].lower() + ".md"
        write(address(name), page(f"{doc.title} · blep" if "blep" not in doc.title else doc.title, about, name, body,
                                  f'<link rel="alternate" type="text/markdown" href="{text}">\n'))
        # The text's own links lead to the other texts.
        write(text, re.sub(r"\]\((\w+)\.md(#[^)]*)?\)", lambda m: f"]({m.group(1).lower()}.md{m.group(2) or ''})",
                           re.sub(r"\]\(\.\./([^)]*)\)", rf"]({REPO}/blob/main/\1)", doc.text)))
    first = read("site", "index.html")
    for href in re.findall(r'href="([^"]+)"', first):
        file, _, part = href.partition("#")
        name = next((n for n in docs if address(n) == file), None)
        if name and part and part not in docs[name].ids or \
                not name and "://" not in href and file not in COPIED + ["llms.txt"]:
            wrong.append(f"site/index.html: {href}: is not there")
    write("index.html", page("blep: one way to install from a link", "An open standard for installing packages on a "
                             "jailbroken PS5 from a link, and the payload that does it", "",
                             f'<div class="first"><main id="content">\n{first}</main></div>'))
    write("llms.txt", "# blep\n\n> An open standard for installing packages (.pkg) on a jailbroken PS5 from a link, and the "
          "payload that does it. It listens on TCP port 2537 of the console.\n\n## Documentation\n\n" +
          "".join(f"- [{docs[n].title}]({SITE}/{n[:-3].lower()}.md): {about}\n" for n, _, about in PAGES) +
          f"\n## For programs\n\n- [OpenAPI]({SITE}/openapi.json): the requests\n"
          f"- [JSON schema]({SITE}/list.schema.json): a folder's list\n"
          f"- [check_standard.py]({REPO}/blob/main/tools/check_standard.py): checks a program, a list or a page\n"
          f"- [installer.py]({REPO}/blob/main/examples/installer.py): the smallest installer that follows the standard\n")
    write(".nojekyll", "")
    for name in COPIED:
        shutil.copy(os.path.join(ROOT, "docs", name), out)
    for name in sorted(pictures):
        shutil.copy(os.path.join(ROOT, name), out)
    for line in wrong:
        print("error: " + line, file=sys.stderr)
    print(f"{out}: {len(os.listdir(out))} files")
    return 1 if wrong else 0


if __name__ == "__main__":
    sys.exit(main())
