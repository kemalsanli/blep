/* blep - http: the parts that read what a server sent; see http.h.

   Nothing here touches a socket, and every function is bounded by the
   lengths it is given, so the fuzzer (tests/fuzz/fuzz_http.c) can run
   them on arbitrary bytes.

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "http.h"


/* ---- addresses ---------------------------------------------------------- */

int
http_url_split(const char *url, http_url_t *u) {
  const char *p, *end, *colon = NULL;
  size_t n, i;

  memset(u, 0, sizeof(*u));
  if(!strncasecmp(url, "https://", 8)) {
    u->tls = 1;
    p = url + 8;
  } else if(!strncasecmp(url, "http://", 7)) {
    p = url + 7;
  } else {
    return -1;
  }
  for(i = 0; url[i]; i++) {
    unsigned char c = (unsigned char)url[i];

    if(c <= 0x20 || c >= 0x7F) {   /* would break the request line */
      return -1;
    }
  }
  if(i >= HTTP_URL_MAX) {
    return -1;
  }
  n = strcspn(p, "/?#");
  end = p + n;
  if(memchr(p, '@', n)) {
    return -1;   /* user info: no credentials are sent from here */
  }
  if(*p == '[') {
    const char *close = memchr(p, ']', n);

    if(!close || (close[1] != ':' && close + 1 != end)) {
      return -1;
    }
    u->ipv6 = 1;
    colon = close[1] == ':' ? close + 1 : NULL;
    p++;
    n = (size_t)(close - p);
  } else {
    colon = memchr(p, ':', n);
    if(colon) {
      n = (size_t)(colon - p);
    }
  }
  if(!n || n >= sizeof(u->host)) {
    return -1;
  }
  for(i = 0; i < n; i++) {
    u->host[i] = (char)(p[i] >= 'A' && p[i] <= 'Z' ? p[i] + 32 : p[i]);
  }
  u->host[n] = 0;
  u->port = u->tls ? 443 : 80;
  if(colon) {
    long port = 0;
    const char *d;

    for(d = colon + 1; d < end; d++) {
      if(*d < '0' || *d > '9' || (port=port * 10 + (*d - '0')) > 65535) {
        return -1;
      }
    }
    if(d == colon + 1 || !port) {
      return -1;
    }
    u->port = (int)port;
  }
  u->path = end;
  u->path_len = strcspn(end, "#");
  return 0;
}

/* Removes "." and ".." segments in place (RFC 3986, 5.2.4). Percent
   escapes are left alone: "%2e" is not a dot here. */
static void
remove_dots(char *path) {
  char *in = path, *out = path;

  while(*in) {
    if(!strncmp(in, "../", 3)) {
      in += 3;
    } else if(!strncmp(in, "./", 2) || !strncmp(in, "/./", 3)) {
      in += 2;
    } else if(!strcmp(in, "/.")) {
      *out++ = '/';
      break;
    } else if(!strncmp(in, "/../", 4) || !strcmp(in, "/..")) {
      int last = !in[3];

      while(out > path && *--out != '/') {
      }
      if(last) {
        *out++ = '/';
        break;
      }
      in += 3;
    } else if(!strcmp(in, ".") || !strcmp(in, "..")) {
      break;
    } else {
      do {
        *out++ = *in++;
      } while(*in && *in != '/');
    }
  }
  *out = 0;
}

/* RFC 3986, 5.2, for http and https. The fragment is dropped: it is never
   sent to a server. */
int
http_url_resolve(const char *base, const char *location, char *out,
                 size_t outsz) {
  char path[HTTP_URL_MAX];
  const char *ref = location, *origin, *p, *query = NULL;
  size_t origin_len, path_len, query_len = 0, n;
  http_url_t b, check;
  int absolute, written;

  absolute = !strncasecmp(ref, "http://", 7) || !strncasecmp(ref, "https://", 8);
  if(!absolute) {
    /* Another scheme (ftp:, data:, ...) is not a path on this server. */
    if(ref[strcspn(ref, ":/?#")] == ':' || http_url_split(base, &b)) {
      return -1;
    }
  }
  if(absolute || (ref[0] == '/' && ref[1] == '/')) {
    /* scheme://authority, or //authority with the base's scheme */
    const char *authority = absolute ? strstr(ref, "://") + 3 : ref + 2;

    origin = ref;
    p = authority + strcspn(authority, "/?#");
    origin_len = (size_t)(p - ref);
    path_len = strcspn(p, "?#");
    if(path_len >= sizeof(path)) {
      return -1;
    }
    memcpy(path, p, path_len);
    path[path_len] = 0;
    p += path_len;
  } else {
    size_t base_path = strcspn(b.path, "?#");

    origin = base;
    origin_len = (size_t)(b.path - base);
    path_len = strcspn(ref, "?#");
    p = ref + path_len;
    if(!path_len) {
      /* No path: the base's, and its query unless the reference has one. */
      if(base_path >= sizeof(path)) {
        return -1;
      }
      memcpy(path, b.path, base_path);
      path[base_path] = 0;
      if(*p != '?' && b.path[base_path] == '?') {
        query = b.path + base_path + 1;
        query_len = strcspn(query, "#");
      }
    } else {
      size_t keep = 0;

      if(ref[0] != '/') {
        /* A relative path replaces what follows the base's last slash. */
        for(keep = base_path; keep && b.path[keep - 1] != '/'; keep--) {
        }
      }
      if(keep + path_len + 2 > sizeof(path)) {
        return -1;
      }
      memcpy(path, b.path, keep);
      n = keep;
      if(!keep && ref[0] != '/') {
        path[n++] = '/';
      }
      memcpy(path + n, ref, path_len);
      path[n + path_len] = 0;
    }
  }
  if(*p == '?') {
    query = p + 1;
    query_len = strcspn(query, "#");
  }
  remove_dots(path);
  if(absolute || origin == base) {
    written = snprintf(out, outsz, "%.*s%s%s%.*s", (int)origin_len, origin,
                       path, query ? "?" : "", (int)query_len,
                       query ? query : "");
  } else {
    written = snprintf(out, outsz, "%s:%.*s%s%s%.*s", b.tls ? "https" : "http",
                       (int)origin_len, origin, path, query ? "?" : "",
                       (int)query_len, query ? query : "");
  }
  if(written < 0 || (size_t)written >= outsz || http_url_split(out, &check)) {
    return -1;
  }
  return 0;
}


/* ---- the head of an answer ---------------------------------------------- */

size_t
http_head_end(const char *buf, size_t len) {
  size_t i;

  for(i = 0; i < len; i++) {
    if(buf[i] != '\n') {
      continue;
    }
    if(i + 1 < len && buf[i + 1] == '\n') {
      return i + 2;
    }
    if(i + 2 < len && buf[i + 1] == '\r' && buf[i + 2] == '\n') {
      return i + 3;
    }
  }
  return 0;
}

/* Digits only; -1 when there is anything else or the number is too large. */
static int
parse_number(const char *p, size_t n, uint64_t *out) {
  uint64_t v = 0;
  size_t i;

  if(!n) {
    return -1;
  }
  for(i = 0; i < n; i++) {
    unsigned d = (unsigned)(p[i] - '0');

    if(d > 9 || v > (UINT64_MAX - d) / 10) {
      return -1;
    }
    v = v * 10 + d;
  }
  *out = v;
  return 0;
}

static int
value_is(const char *v, size_t n, const char *word) {
  return strlen(word) == n && !strncasecmp(v, word, n);
}

/* 1 when the comma-separated list holds word. */
static int
list_has(const char *v, size_t n, const char *word) {
  size_t i = 0;

  while(i < n) {
    size_t start, end;

    while(i < n && (v[i] == ' ' || v[i] == '\t' || v[i] == ',')) {
      i++;
    }
    start = i;
    while(i < n && v[i] != ',') {
      i++;
    }
    end = i;
    while(end > start && (v[end - 1] == ' ' || v[end - 1] == '\t')) {
      end--;
    }
    if(value_is(v + start, end - start, word)) {
      return 1;
    }
  }
  return 0;
}

static void
keep_value(const char *v, size_t n, char *out, size_t outsz) {
  if(n >= outsz) {
    n = 0;   /* a cut value would compare as something it is not */
  }
  memcpy(out, v, n);
  out[n] = 0;
}

/* "bytes first-last/total", "bytes first-last/(star)", "bytes (star)/total". */
static int
parse_content_range(const char *v, size_t n, http_answer_t *a) {
  const char *slash, *dash;
  size_t left;

  if(n < 6 || strncasecmp(v, "bytes", 5) || v[5] != ' ') {
    return -1;
  }
  v += 6;
  n -= 6;
  while(n && *v == ' ') {
    v++;
    n--;
  }
  if(!(slash=memchr(v, '/', n))) {
    return -1;
  }
  left = n - (size_t)(slash + 1 - v);
  if(left == 1 && slash[1] == '*') {
    a->has_total = 0;
  } else if(parse_number(slash + 1, left, &a->total)) {
    return -1;
  } else {
    a->has_total = 1;
  }
  n = (size_t)(slash - v);
  if(n == 1 && v[0] == '*') {
    a->has_range = 0;
    return a->has_total ? 0 : -1;
  }
  if(!(dash=memchr(v, '-', n)) ||
     parse_number(v, (size_t)(dash - v), &a->first) ||
     parse_number(dash + 1, n - (size_t)(dash + 1 - v), &a->last) ||
     a->first > a->last || (a->has_total && a->last >= a->total) ||
     /* The range's length, last - first + 1, must fit a signed 64-bit
        count: everything that reads the body counts with one. */
     a->last - a->first >= (uint64_t)INT64_MAX) {
    return -1;
  }
  a->has_range = 1;
  return 0;
}

int
http_parse_head(const char *head, size_t len, http_answer_t *a) {
  const char *p = head, *end = head + len, *eol;
  int minor, seen_length = 0, seen_coding = 0, seen_range = 0, close = 0;
  size_t n;

  a->status = 0;
  a->length = -1;
  a->chunked = a->has_range = a->has_total = 0;
  a->first = a->last = a->total = 0;
  a->etag[0] = a->last_modified[0] = a->location[0] = 0;
  a->accept_ranges = a->keep_alive = a->encoded = 0;

  if(len > HTTP_HEAD_MAX || memchr(head, 0, len)) {
    return -1;
  }
  /* "HTTP/1.x NNN", then a space and words, or the end of the line. */
  if(!(eol=memchr(p, '\n', len))) {
    return -1;
  }
  n = (size_t)(eol - p);
  if(n && p[n - 1] == '\r') {
    n--;
  }
  if(n < 12 || memcmp(p, "HTTP/1.", 7) || (p[7] != '0' && p[7] != '1') ||
     p[8] != ' ' || p[9] < '1' || p[9] > '9' || p[10] < '0' || p[10] > '9' ||
     p[11] < '0' || p[11] > '9' || (n > 12 && p[12] != ' ')) {
    return -1;
  }
  minor = p[7] - '0';
  a->status = (p[9] - '0') * 100 + (p[10] - '0') * 10 + (p[11] - '0');
  a->keep_alive = minor >= 1;

  for(p = eol + 1; p < end; p = eol + 1) {
    const char *colon, *v;
    size_t name, vn;

    if(!(eol=memchr(p, '\n', (size_t)(end - p)))) {
      return -1;
    }
    n = (size_t)(eol - p);
    if(n && p[n - 1] == '\r') {
      n--;
    }
    if(!n) {
      if(close) {
        a->keep_alive = 0;
      }
      return eol + 1 == end ? 0 : -1;   /* the blank line ends the head */
    }
    /* No folded lines, and no space before the colon (RFC 9112, 5.1). */
    if(p[0] == ' ' || p[0] == '\t' || !(colon=memchr(p, ':', n)) ||
       colon == p || colon[-1] == ' ' || colon[-1] == '\t') {
      return -1;
    }
    name = (size_t)(colon - p);
    v = colon + 1;
    vn = n - name - 1;
    while(vn && (*v == ' ' || *v == '\t')) {
      v++;
      vn--;
    }
    while(vn && (v[vn - 1] == ' ' || v[vn - 1] == '\t')) {
      vn--;
    }

    if(value_is(p, name, "Content-Length")) {
      uint64_t length;

      /* Two lengths that differ would let the body be read two ways. */
      if(parse_number(v, vn, &length) || length > (uint64_t)INT64_MAX ||
         (seen_length && a->length != (int64_t)length)) {
        return -1;
      }
      a->length = (int64_t)length;
      seen_length = 1;
    } else if(value_is(p, name, "Transfer-Encoding")) {
      if(seen_coding || !value_is(v, vn, "chunked")) {
        return -1;   /* only chunked, once, is understood */
      }
      a->chunked = seen_coding = 1;
    } else if(value_is(p, name, "Content-Range")) {
      if(seen_range || parse_content_range(v, vn, a)) {
        return -1;
      }
      seen_range = 1;
    } else if(value_is(p, name, "ETag")) {
      keep_value(v, vn, a->etag, sizeof(a->etag));
    } else if(value_is(p, name, "Last-Modified")) {
      keep_value(v, vn, a->last_modified, sizeof(a->last_modified));
    } else if(value_is(p, name, "Location")) {
      keep_value(v, vn, a->location, sizeof(a->location));
    } else if(value_is(p, name, "Accept-Ranges")) {
      a->accept_ranges = value_is(v, vn, "bytes");
    } else if(value_is(p, name, "Content-Encoding")) {
      a->encoded = a->encoded || (vn && !value_is(v, vn, "identity"));
    } else if(value_is(p, name, "Connection")) {
      /* close wins, wherever it stands; HTTP/1.0 never keeps. */
      close = close || list_has(v, vn, "close");
    }
  }
  return -1;   /* no blank line */
}


/* ---- chunked bodies ----------------------------------------------------- */

enum {
  CH_SIZE,         /* hex digits of a chunk's size */
  CH_EXT,          /* the rest of the size line */
  CH_DATA,
  CH_DATA_END,     /* the line end after a chunk's data */
  CH_TRAILER,      /* at the start of a trailer line, after the last chunk */
  CH_TRAILER_LINE, /* inside a trailer line */
  CH_DONE,
};

#define CH_LINE_MAX    1024   /* a size line's extension, a trailer line */
#define CH_TRAILER_MAX 8192   /* all trailers together */

int
http_chunked_step(http_chunked_t *c, const unsigned char *in, size_t *in_len,
                  unsigned char *out, size_t *out_len) {
  size_t used = 0, made = 0, in_max = *in_len, out_max = *out_len;
  int rc = 0;

  while(rc == 0 && c->state != CH_DONE) {
    unsigned char ch;

    if(c->state == CH_DATA) {
      size_t n = in_max - used;

      if(n > out_max - made) {
        n = out_max - made;
      }
      if((uint64_t)n > c->left) {
        n = (size_t)c->left;
      }
      if(!n) {
        break;   /* no more input, or no more room */
      }
      memcpy(out + made, in + used, n);
      used += n;
      made += n;
      c->left -= n;
      if(!c->left) {
        c->state = CH_DATA_END;
        c->line = 0;
      }
      continue;
    }
    if(used == in_max) {
      break;
    }
    ch = in[used++];
    switch(c->state) {
    case CH_SIZE: {
      int v = ch >= '0' && ch <= '9' ? ch - '0' :
              ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 :
              ch >= 'A' && ch <= 'F' ? ch - 'A' + 10 : -1;

      if(v >= 0) {
        if(c->digits >= 16) {
          rc = -1;   /* more than 64 bits */
          break;
        }
        c->left = c->left << 4 | (uint64_t)v;
        c->digits++;
        break;
      }
      if(!c->digits || (ch != '\r' && ch != '\n' && ch != ';' &&
                        ch != ' ' && ch != '\t')) {
        rc = -1;
        break;
      }
      c->line = 0;
      c->state = CH_EXT;
    }
      /* fall through */
    case CH_EXT:
      if(ch == '\n') {
        c->digits = 0;
        c->state = c->left ? CH_DATA : CH_TRAILER;
      } else if(++c->line > CH_LINE_MAX) {
        rc = -1;
      }
      break;
    case CH_DATA_END:
      if(ch == '\n') {
        c->state = CH_SIZE;
      } else if(ch != '\r' || c->line++) {
        rc = -1;
      }
      break;
    case CH_TRAILER:
      if(ch == '\n') {
        c->state = CH_DONE;
        break;
      }
      c->line = 0;
      c->state = CH_TRAILER_LINE;
      /* fall through */
    case CH_TRAILER_LINE:
      if(++c->trailer > CH_TRAILER_MAX || ++c->line > CH_LINE_MAX) {
        rc = -1;
      } else if(ch == '\n') {
        c->state = CH_TRAILER;
      } else if(c->line == 1 && ch == '\r') {
        c->state = CH_TRAILER;   /* "\r\n" alone: still the line's start */
        c->line = 0;
      }
      break;
    default:
      rc = -1;
    }
  }
  *in_len = used;
  *out_len = made;
  if(rc < 0) {
    return -1;
  }
  return c->state == CH_DONE;
}
