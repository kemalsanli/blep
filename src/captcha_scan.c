/* blep - captcha: finds a hoster's link in raw memory; see captcha.h. No
   system calls: tested and fuzzed on its own.

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#include <stdio.h>
#include <string.h>

#include "captcha.h"
#include "util.h"


static int
hex(unsigned char c) {
  return c >= '0' && c <= '9' ? c - '0' :
    c >= 'a' && c <= 'f' ? c - 'a' + 10 :
    c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

static int
alnum(char c) {
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
    (c >= 'A' && c <= 'Z');
}

/* Copies the text at b up to the first byte a link cannot hold, with
   JSON's "\/" as "/". */
static void
copy_text(const unsigned char *b, size_t len, char *out, size_t outsz) {
  size_t i, n = 0;

  for(i = 0; i < len && n + 1 < outsz; i++) {
    unsigned char c = b[i];

    if(c == '\\' && i + 1 < len && b[i + 1] == '/') {
      c = b[++i];
    }
    if(c <= ' ' || c >= 0x7F || c == '"' || c == '<' || c == '>' ||
       c == '\\') {
      break;
    }
    out[n++] = (char)c;
  }
  out[n] = 0;
}

/* The length of s's start that reads file once its %XX are decoded, or 0. */
static size_t
match_name(const char *s, const char *file) {
  size_t i = 0;

  if(!file[0]) {
    return 0;
  }
  for(; *file; file++) {
    unsigned char c = (unsigned char)s[i];
    int hi, lo;

    if(!c) {
      return 0;
    }
    if(c == '%' && (hi=hex((unsigned char)s[i + 1])) >= 0 &&
       (lo=hex((unsigned char)s[i + 2])) >= 0) {
      c = (unsigned char)(hi << 4 | lo);
      i += 2;
    }
    i++;
    if(c != (unsigned char)*file) {
      return 0;
    }
  }
  return i;
}

/* Reads <origin>/d/<id>/<file> at the start of b. */
static int
read_link(const unsigned char *b, size_t len, const char *origin,
          const char *file, char *out, size_t outsz) {
  size_t ol = strlen(origin), i, name;

  copy_text(b, len, out, outsz);
  if(strncmp(out, origin, ol) || strncmp(out + ol, "/d/", 3)) {
    return 0;
  }
  for(i = ol + 3; alnum(out[i]); i++) {
  }
  if(i - ol - 3 < 4 || i - ol - 3 > 40 || out[i] != '/') {
    return 0;
  }
  i++;
  if(!(name=match_name(out + i, file))) {
    return 0;
  }
  out[i + name] = 0;   /* bytes of something else can follow in memory */
  return 1;
}

int
captcha_scan(const unsigned char *b, size_t len, const char *const *origins,
             const char *file, captcha_found_t *fn, void *ctx) {
  int count = 0;

  for(; *origins; origins++) {
    const char *host = strstr(*origins, "://");
    size_t hl, i = 0;

    if(!host) {
      continue;
    }
    host += 3;
    hl = strlen(host);
    while(i + hl <= len) {
      const unsigned char *p = memchr(b + i, host[0], len - hl - i + 1);
      size_t at, back = (size_t)(host - *origins);
      char link[CAPTCHA_LINK_MAX];

      if(!p) {
        break;
      }
      at = (size_t)(p - b);
      i = at + 1;
      if(memcmp(p, host, hl)) {
        continue;
      }
      /* In JSON the two slashes before the host are "\/\/". */
      if(at >= 2 && p[-1] == '/' && p[-2] == '\\') {
        back += 2;
      }
      if(at >= back && read_link(p - back, len - at + back, *origins, file,
                                 link, sizeof(link))) {
        fn(link, ctx);
        count++;
      }
    }
  }
  return count;
}
