/* blep - listing: see listing.h.

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "json.h"
#include "listing.h"
#include "util.h"

typedef struct parser {
  const char *url;           /* of the listing */
  int (*fn)(const listing_entry_t *e, void *ctx);
  void *ctx;
  int given;
  int stop;
  listing_entry_t last;      /* the entry that is next to be given: many
                                pages link a file twice, by its icon and by
                                its name */
  int has_last;
} parser_t;


/* ---- addresses ----------------------------------------------------------- */

/* The next byte of a path, with %XX decoded; an encoded slash is not one. */
static int
path_byte(const char **p) {
  const char *s = *p;
  int c = (unsigned char)*s;

  if(c == '%' && isxdigit((unsigned char)s[1]) &&
     isxdigit((unsigned char)s[2])) {
    char hex[3] = { s[1], s[2], 0 };

    c = (int)strtol(hex, NULL, 16);
    *p += 3;
    return c == '/' || !c ? 256 + c : c;
  }
  *p += 1;
  return c;
}

const char *
listing_below(const char *dir, const char *url) {
  const char *p, *q, *end, *s;
  http_url_t d, u;

  if(http_url_split(dir, &d) || http_url_split(url, &u) || d.tls != u.tls ||
     d.port != u.port || strcasecmp(d.host, u.host)) {
    return NULL;
  }
  end = d.path;
  for(s = d.path; *s && *s != '?' && *s != '#'; s++) {
    if(*s == '/') {
      end = s + 1;
    }
  }
  p = d.path;
  q = u.path;
  if(end == p) {             /* http://nas is http://nas/ */
    return *q == '/' ? q + 1 : NULL;
  }
  while(p < end) {
    if(!*q || *q == '?' || *q == '#' || path_byte(&p) != path_byte(&q)) {
      return NULL;
    }
  }
  return q;
}

static int
same_host(const char *a, const char *b) {
  http_url_t x, y;

  return !http_url_split(a, &x) && !http_url_split(b, &y) &&
         !strcasecmp(x.host, y.host);
}

/* 1 when both name the same path, whatever their queries. */
static int
same_path(const char *a, const char *b) {
  size_t n = strcspn(a, "?#"), m = strcspn(b, "?#");

  return n == m && !strncmp(a, b, n);
}

static int
path_ends(const char *url, const char *end) {
  size_t n = strcspn(url, "?#"), m = strlen(end);

  return n > m && !strncasecmp(url + n - m, end, m);
}

static int
is_image(const char *url) {
  return path_ends(url, ".png") || path_ends(url, ".jpg") ||
         path_ends(url, ".jpeg") || path_ends(url, ".webp");
}

/* The last part of url's path, decoded. */
static void
last_name(const char *url, char *out, size_t outsz) {
  size_t end = strcspn(url, "?#"), start;

  if(end && url[end - 1] == '/') {
    end--;
  }
  for(start = end; start && url[start - 1] != '/'; start--) {
  }
  url_decode(url + start, end - start, out, outsz, 0);
  utf8_clean(out);
}


/* ---- entries ------------------------------------------------------------- */

static void
give_last(parser_t *ps) {
  if(ps->has_last && !ps->stop) {
    ps->has_last = 0;
    ps->given++;
    ps->stop = ps->fn(&ps->last, ps->ctx);
  }
}

/* Takes an entry whose url, title, icon and size are set. folder: the
   server says that it is one. named: the name that a JSON list gives, or
   ""; NULL in a page. */
static void
take(parser_t *ps, listing_entry_t *e, int folder, const char *named) {
  const char *rest;
  size_t n;

  n = strcspn(e->url, "?#");
  if(folder && !path_ends(e->url, ".json") &&
     (!n || e->url[n - 1] != '/')) {
    if(n + 2 > sizeof(e->url)) {
      return;
    }
    e->url[n] = '/';         /* without its query, if it had one */
    e->url[n + 1] = 0;
    n++;
  }
  if(folder || (n && e->url[n - 1] == '/')) {
    e->url[n] = 0;
    if(!(rest=listing_below(ps->url, e->url)) || !*rest || *rest == '/' ||
       (strchr(rest, '/') && strchr(rest, '/')[1])) {
      return;                /* the way up, the folder itself, deeper */
    }
    e->kind = LISTING_FOLDER;
  } else if(path_ends(e->url, ".pkg")) {
    e->kind = LISTING_PACKAGE;
  } else if(named && strlen(named) > 4 &&
            !strcasecmp(named + strlen(named) - 4, ".pkg")) {
    e->kind = LISTING_PACKAGE;         /* .../files/42/download */
  } else if(is_image(e->url)) {
    e->kind = LISTING_IMAGE;
  } else {
    return;
  }
  if(!same_host(ps->url, e->url)) {
    return;
  }
  if(e->icon[0] && !same_host(ps->url, e->icon)) {
    e->icon[0] = 0;
  }
  if(named && named[0]) {
    snprintf(e->name, sizeof(e->name), "%s", named);
    utf8_clean(e->name);
    n = strlen(e->name);
    if(n > 1 && e->name[n - 1] == '/') {
      e->name[n - 1] = 0;
    }
  } else {
    last_name(e->url, e->name, sizeof(e->name));
  }
  if(!e->name[0] || !strcmp(e->name, ".") || !strcmp(e->name, "..")) {
    return;
  }
  if(!strncmp(e->title, e->name, strlen(e->name)) &&
     strspn(e->title + strlen(e->name), "/") ==
     strlen(e->title + strlen(e->name))) {
    e->title[0] = 0;         /* the file's name once more */
  }
  /* A page often links a file twice, its picture and its name. */
  if(ps->has_last && (named ? !strcmp(ps->last.url, e->url) :
                      same_path(ps->last.url, e->url))) {
    if(!ps->last.size) {
      ps->last.size = e->size;
    }
    return;
  }
  give_last(ps);
  ps->last = *e;
  ps->has_last = 1;
}


/* ---- sizes --------------------------------------------------------------- */

/* Reads "12", "3.0G", "9.6 GB" or "512 bytes" among the words of text; dates
   and times are none of these. A bare number counts only as the last word. */
static uint64_t
read_size(const char *text) {
  uint64_t size = 0;

  while(*text) {
    const char *start = text += strspn(text, " \t\r\n"), *unit;
    size_t n = strcspn(text, " \t\r\n");
    double value = 0, scale = 1;
    int shift = -1;

    if(!n) {
      break;
    }
    text += n;
    while(start < text && isdigit((unsigned char)*start) && value < 1e15) {
      value = value * 10 + (*start++ - '0');
    }
    if(start == text - n) {
      continue;              /* no number */
    }
    if(start < text && (*start == '.' || *start == ',')) {
      for(start++; start < text && isdigit((unsigned char)*start); start++) {
        scale /= 10;
        value += (*start - '0') * scale;
      }
    }
    unit = start;
    if(unit == text) {       /* the unit can be the next word */
      unit += strspn(unit, " \t\r\n");
    }
    n = strcspn(unit, " \t\r\n");
    if(n && n <= 3 && strchr("KMGTkmgt", unit[0]) &&
       (n == 1 || (n == 2 && (unit[1] == 'B' || unit[1] == 'b')) ||
        (n == 3 && unit[1] == 'i' && (unit[2] == 'B' || unit[2] == 'b')))) {
      switch(toupper((unsigned char)unit[0])) {
      case 'K': shift = 10; break;
      case 'M': shift = 20; break;
      case 'G': shift = 30; break;
      default:  shift = 40; break;
      }
    } else if((n == 1 && (*unit == 'B' || *unit == 'b')) ||
              (n == 5 && !strncasecmp(unit, "bytes", 5)) ||
              (!n && scale == 1)) {
      shift = 0;
    }
    if(shift >= 0 && value * (double)(1ULL << shift) < 1e17) {
      size = (uint64_t)(value * (double)(1ULL << shift) + 0.5);
    }
  }
  return size;
}


/* ---- HTML ---------------------------------------------------------------- */

/* One character of HTML text at p, as UTF-8 in out (at most 4 bytes and the
   end). Returns how far it goes. */
static size_t
html_char(const char *p, const char *end, char out[8]) {
  static const struct { const char *name, *text; } NAMES[] = {
    { "&amp;", "&" }, { "&lt;", "<" }, { "&gt;", ">" }, { "&quot;", "\"" },
    { "&apos;", "'" }, { "&nbsp;", " " }
  };
  size_t i, left = (size_t)(end - p);
  unsigned long v = 0;

  out[0] = *p;
  out[1] = 0;
  if(*p != '&') {
    return 1;
  }
  for(i = 0; i < sizeof(NAMES) / sizeof(NAMES[0]); i++) {
    size_t n = strlen(NAMES[i].name);

    if(left >= n && !strncasecmp(p, NAMES[i].name, n)) {
      snprintf(out, 8, "%s", NAMES[i].text);
      return n;
    }
  }
  if(left >= 4 && p[1] == '#') {
    int hex = p[2] == 'x' || p[2] == 'X';

    for(i = hex ? 3 : 2; i < left && i < 10; i++) {
      int c = (unsigned char)p[i];

      if(hex ? !isxdigit(c) : !isdigit(c)) {
        break;
      }
      v = v * (hex ? 16 : 10) +
          (unsigned long)(isdigit(c) ? c - '0' : (c | 32) - 'a' + 10);
    }
    if(i < left && p[i] == ';' && !utf8_put(v, out)) {
      return i + 1;
    }
  }
  return 1;
}

static int
starts(const char *p, const char *end, const char *word) {
  size_t n = strlen(word);

  return (size_t)(end - p) >= n && !strncasecmp(p, word, n);
}

/* 1 when a link begins at p. */
static int
is_link(const char *p, const char *end) {
  return end - p > 2 && *p == '<' && (p[1] == 'a' || p[1] == 'A') &&
         isspace((unsigned char)p[2]);
}

/* From p past the next occurrence of word, or end. */
static const char *
after(const char *p, const char *end, const char *word) {
  for(; p < end; p++) {
    if(starts(p, end, word)) {
      return p + strlen(word);
    }
  }
  return end;
}

/* Reads the attributes of a tag from p. href gets that one, decoded, or "".
   Returns the end of the tag. */
static const char *
read_tag(const char *p, const char *end, char *href, size_t hrefsz) {
  href[0] = 0;
  while(p < end && *p != '>') {
    const char *name = p;
    size_t n;
    int quote = 0, ours;

    while(p < end && !isspace((unsigned char)*p) && *p != '=' && *p != '>') {
      p++;
    }
    n = (size_t)(p - name);
    ours = n == 4 && !strncasecmp(name, "href", 4);
    while(p < end && isspace((unsigned char)*p)) {
      p++;
    }
    if(p >= end || *p != '=') {
      continue;
    }
    p++;
    while(p < end && isspace((unsigned char)*p)) {
      p++;
    }
    if(p < end && (*p == '"' || *p == '\'')) {
      quote = *p++;
    }
    n = 0;
    while(p < end && (quote ? *p != quote :
                      !isspace((unsigned char)*p) && *p != '>')) {
      char text[8];
      size_t m;

      p += html_char(p, end, text);
      m = strlen(text);
      if(ours && n + m < hrefsz) {
        memcpy(href + n, text, m);
        n += m;
        href[n] = 0;
      } else if(ours) {
        href[0] = 0;         /* too long to be of use */
        ours = 0;
      }
    }
    if(quote && p < end) {
      p++;
    }
  }
  return p < end ? p + 1 : end;
}

/* From inside a link past its end. The next link ends it too: a page of
   links that never end would else be read again and again. */
static const char *
link_end(const char *p, const char *end) {
  for(; p < end; p++) {
    if(*p == '<' && starts(p, end, "</a>")) {
      return p + 4;
    }
    if(is_link(p, end)) {
      return p;
    }
  }
  return end;
}

/* The text after a link, up to the next link, row or item, without tags. The
   next link ends it in any case, also in a tag that is not closed: the same
   text would else be read again for every link of a page. */
static void
text_after(const char *p, const char *end, char *out, size_t outsz) {
  size_t n = 0;

  while(p < end && n + 8 < outsz) {
    char text[8];

    if(*p == '<') {
      if(is_link(p, end) || starts(p, end, "</tr") ||
         starts(p, end, "<tr") || starts(p, end, "</li") ||
         starts(p, end, "<li") || starts(p, end, "</pre") ||
         starts(p, end, "<br")) {   /* IIS: a size is before its link */
        break;
      }
      for(p++; p < end && *p != '>' && !is_link(p, end); p++) {
      }
      if(p < end && *p == '>') {
        p++;
      }
      out[n++] = ' ';
      continue;
    }
    p += html_char(p, end, text);
    memcpy(out + n, text, strlen(text));
    n += strlen(text);
  }
  out[n] = 0;
}

static void
parse_html(parser_t *ps, const char *p, const char *end) {
  listing_entry_t e;
  char href[HTTP_URL_MAX], link[HTTP_URL_MAX * 3], text[256];

  while(p < end && !ps->stop) {
    if(*p != '<') {
      p++;
    } else if(starts(p, end, "<!--")) {
      p = after(p + 4, end, "-->");
    } else if(starts(p, end, "<script")) {
      p = after(p, end, "</script");
    } else if(starts(p, end, "<style")) {
      p = after(p, end, "</style");
    } else if(is_link(p, end)) {
      p = read_tag(p + 3, end, href, sizeof(href));
      link_encode(trim(href), link, sizeof(link));
      memset(&e, 0, sizeof(e));
      if(!link[0] || link[0] == '#' || link[0] == '?' ||
         http_url_resolve(ps->url, link, e.url, sizeof(e.url))) {
        continue;
      }
      text_after(link_end(p, end), end, text, sizeof(text));
      e.size = read_size(text);
      take(ps, &e, 0, NULL);
    } else {
      p++;
    }
  }
}


/* ---- JSON ---------------------------------------------------------------- */

/* A reference from JSON as an absolute address, or "". */
static void
resolve(const parser_t *ps, const char *ref, char *out, size_t outsz) {
  char link[HTTP_URL_MAX * 3];

  link_encode(ref, link, sizeof(link));
  if(!link[0] || http_url_resolve(ps->url, link, out, outsz)) {
    out[0] = 0;
  }
}

/* A file name as part of an address: everything else than letters, digits
   and -._~ is encoded. */
static void
encode_name(const char *in, char *out, size_t outsz) {
  size_t n = 0;

  for(; *in && n + 4 < outsz; in++) {
    unsigned char c = (unsigned char)*in;

    if(isalnum(c) || strchr("-._~", c) || (c == '/' && !in[1])) {
      out[n++] = (char)c;
    } else {
      n += (size_t)snprintf(out + n, outsz - n, "%%%02X", c);
    }
  }
  out[*in ? 0 : n] = 0;
}

/* One entry: { "name": ..., "url": ..., "dir": ..., "size": ... } and the
   other names servers use for these. Returns what follows, or NULL. */
static const char *
parse_entry(parser_t *ps, const char *p, const char *end) {
  char name[512] = "", base[512] = "", ref[HTTP_URL_MAX] = "", text[64];
  char icon[HTTP_URL_MAX] = "", encoded[512 * 3 + 8];
  listing_entry_t e;
  int folder = 0;

  memset(&e, 0, sizeof(e));
  p = json_space(p + 1, end);
  while(p < end && *p != '}') {
    char key[32];

    if(*p != '"' || !(p=json_string(p, end, key, sizeof(key))) ||
       (p=json_space(p, end)) >= end || *p++ != ':' ||
       (p=json_space(p, end)) >= end) {
      return NULL;
    }
    if(*p == '"') {
      char *out = NULL;
      size_t outsz = 0;

      text[0] = 0;
      if(!strcmp(key, "name")) {
        out = name;
        outsz = sizeof(name);
      } else if(!strcmp(key, "base")) {        /* serve: the whole name; its
                                                  name has no extension */
        out = base;
        outsz = sizeof(base);
      } else if(!strcmp(key, "url") || !strcmp(key, "href")) {
        out = ref;
        outsz = sizeof(ref);
      } else if(!strcmp(key, "icon") || !strcmp(key, "cover")) {
        out = icon;
        outsz = sizeof(icon);
      } else if(!strcmp(key, "title")) {
        out = e.title;
        outsz = sizeof(e.title);
      } else if(!strcmp(key, "type") || !strcmp(key, "size")) {
        out = text;
        outsz = sizeof(text);
      }
      if(!(p=json_string(p, end, out, outsz))) {
        return NULL;
      }
      if(!strcmp(key, "type")) {
        folder |= !strcasecmp(text, "directory") ||
                  !strcasecmp(text, "folder") || !strcasecmp(text, "dir");
      } else if(!strcmp(key, "size")) {
        e.size = read_size(text);
      }
    } else {
      if(!strcmp(key, "dir") || !strcmp(key, "is_dir")) {
        folder |= starts(p, end, "true");
      } else if(!strcmp(key, "size")) {
        const char *d = p;
        uint64_t v = 0;

        while(d < end && isdigit((unsigned char)*d) && v < 1ULL << 52) {
          v = v * 10 + (uint64_t)(*d++ - '0');
        }
        e.size = d < end && (isalnum((unsigned char)*d) || *d == '.') ? 0 : v;
      }
      if(!(p=json_skip(p, end))) {
        return NULL;
      }
    }
    if((p=json_space(p, end)) >= end) {
      return NULL;
    }
    if(*p == ',') {
      p = json_space(p + 1, end);
    } else if(*p != '}') {
      return NULL;
    }
  }
  if(p >= end) {
    return NULL;
  }

  if(name[0] && !strncmp(base, name, strlen(name))) {
    memcpy(name, base, sizeof(name));
  }
  if(ref[0]) {
    resolve(ps, ref, e.url, sizeof(e.url));
  } else {
    encode_name(name, encoded, sizeof(encoded));
    resolve(ps, encoded, e.url, sizeof(e.url));
  }
  if(folder) {
    e.size = 0;              /* of the folder's own entry on the disk */
  }
  if(icon[0]) {
    resolve(ps, icon, e.icon, sizeof(e.icon));
  }
  if(e.url[0]) {
    take(ps, &e, folder, name);
  }
  return p + 1;
}

/* An array of entries at p. Returns what follows, or NULL. */
static const char *
parse_entries(parser_t *ps, const char *p, const char *end) {
  p = json_space(p + 1, end);
  while(p < end && *p != ']' && !ps->stop) {
    p = *p == '{' ? parse_entry(ps, p, end) : json_skip(p, end);
    if(!p || (p=json_space(p, end)) >= end) {
      return NULL;
    }
    if(*p == ',') {
      p = json_space(p + 1, end);
    } else if(*p != ']') {
      return NULL;
    }
  }
  return p < end ? p + 1 : NULL;
}

static void
parse_json(parser_t *ps, const char *p, const char *end) {
  if(*p == '[') {
    parse_entries(ps, p, end);
    return;
  }
  p = json_space(p + 1, end);
  while(p && p < end && *p == '"' && !ps->stop) {
    char key[32];

    if(!(p=json_string(p, end, key, sizeof(key))) ||
       (p=json_space(p, end)) >= end || *p++ != ':' ||
       (p=json_space(p, end)) >= end) {
      return;
    }
    if(*p == '[' && (!strcmp(key, "entries") || !strcmp(key, "files") ||
                     !strcmp(key, "items"))) {
      p = parse_entries(ps, p, end);
    } else {
      p = json_skip(p, end);
    }
    if(!p || (p=json_space(p, end)) >= end || *p != ',') {
      return;
    }
    p = json_space(p + 1, end);
  }
}

int
listing_parse(const char *url, const char *data, size_t len,
              int (*fn)(const listing_entry_t *e, void *ctx), void *ctx) {
  const char *p, *end = data + len;
  parser_t ps;

  memset(&ps, 0, sizeof(ps));
  ps.url = url;
  ps.fn = fn;
  ps.ctx = ctx;
  if(len >= 3 && !memcmp(data, "\xEF\xBB\xBF", 3)) {
    data += 3;               /* a byte order mark */
  }
  p = json_space(data, end);
  if(p < end && (*p == '{' || *p == '[')) {
    parse_json(&ps, p, end);
  } else {
    parse_html(&ps, p, end);
  }
  give_last(&ps);
  return ps.given;
}
