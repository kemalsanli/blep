/* blep: string helpers for URLs and JSON.

   The JSON helpers read the few request shapes blep accepts; they are
   not a general parser.

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include "util.h"


void
sb_init(sbuf_t *sb, char *buf, size_t cap) {
  sb->buf = buf;
  sb->cap = cap;
  sb->len = 0;
  sb->full = 0;
  if(cap) {
    buf[0] = 0;
  }
}

void
sb_printf(sbuf_t *sb, const char *fmt, ...) {
  va_list ap;
  int n;

  if(sb->full || sb->len + 1 >= sb->cap) {
    sb->full = 1;
    return;
  }
  va_start(ap, fmt);
  n = vsnprintf(sb->buf + sb->len, sb->cap - sb->len, fmt, ap);
  va_end(ap);
  if(n < 0 || (size_t)n >= sb->cap - sb->len) {
    sb->buf[sb->len] = 0;   /* drop the partial piece */
    sb->full = 1;
    return;
  }
  sb->len += (size_t)n;
}

void
sb_json(sbuf_t *sb, const char *s) {
  for(; *s && !sb->full; s++) {
    unsigned char c = (unsigned char)*s;

    if(c == '"' || c == '\\') {
      sb_printf(sb, "\\%c", c);
    } else if(c < 0x20 || c == 0x7F) {
      sb_printf(sb, "\\u%04x", c);
    } else {
      sb_printf(sb, "%c", c);
    }
  }
}

static const char B64URL[] =
  "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

size_t
b64url_encode(const char *in, size_t len, char *out, size_t outsz) {
  const unsigned char *p = (const unsigned char *)in;
  size_t i, n = 0;

  if((len + 2) / 3 * 4 + 1 > outsz) {
    return 0;
  }
  for(i = 0; i + 2 < len; i += 3) {
    out[n++] = B64URL[p[i] >> 2];
    out[n++] = B64URL[((p[i] & 3) << 4) | (p[i + 1] >> 4)];
    out[n++] = B64URL[((p[i + 1] & 15) << 2) | (p[i + 2] >> 6)];
    out[n++] = B64URL[p[i + 2] & 63];
  }
  if(len - i == 1) {
    out[n++] = B64URL[p[i] >> 2];
    out[n++] = B64URL[(p[i] & 3) << 4];
  } else if(len - i == 2) {
    out[n++] = B64URL[p[i] >> 2];
    out[n++] = B64URL[((p[i] & 3) << 4) | (p[i + 1] >> 4)];
    out[n++] = B64URL[(p[i + 1] & 15) << 2];
  }
  out[n] = 0;
  return n;
}

long
b64url_decode(const char *in, size_t len, char *out, size_t outsz) {
  unsigned acc = 0;
  int bits = 0;
  size_t i, n = 0;

  for(i = 0; i < len; i++) {
    const char *hit = in[i] ? strchr(B64URL, in[i]) : NULL;

    if(!hit) {
      return -1;
    }
    acc = (acc << 6) | (unsigned)(hit - B64URL);
    bits += 6;
    if(bits >= 8) {
      bits -= 8;
      if(n + 1 >= outsz) {
        return -1;
      }
      out[n++] = (char)((acc >> bits) & 0xFF);
    }
  }
  if(bits >= 6 || (acc & ((1u << bits) - 1))) {
    return -1;   /* a lone character, or bits that encode nothing */
  }
  out[n] = 0;
  return (long)n;
}

void
wipe(void *buf, size_t len) {
  volatile unsigned char *p = buf;

  while(len--) {
    *p++ = 0;
  }
}

int64_t
now_ms(void) {
  struct timespec ts;

  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void
put_utf8(char *out, size_t outsz, size_t *n, unsigned cp) {
  char buf[4];
  size_t k = 0, i;

  if(cp < 0x80) {
    buf[k++] = (char)cp;
  } else if(cp < 0x800) {
    buf[k++] = (char)(0xC0 | (cp >> 6));
    buf[k++] = (char)(0x80 | (cp & 0x3F));
  } else if(cp < 0x10000) {
    buf[k++] = (char)(0xE0 | (cp >> 12));
    buf[k++] = (char)(0x80 | ((cp >> 6) & 0x3F));
    buf[k++] = (char)(0x80 | (cp & 0x3F));
  } else {
    buf[k++] = (char)(0xF0 | (cp >> 18));
    buf[k++] = (char)(0x80 | ((cp >> 12) & 0x3F));
    buf[k++] = (char)(0x80 | ((cp >> 6) & 0x3F));
    buf[k++] = (char)(0x80 | (cp & 0x3F));
  }
  for(i = 0; i < k && *n + 1 < outsz; i++) {
    out[(*n)++] = buf[i];
  }
}

static int
hex4(const char *p, unsigned *v) {
  int i;

  *v = 0;
  for(i = 0; i < 4; i++) {
    if(!isxdigit((unsigned char)p[i])) {
      return -1;
    }
    *v = *v * 16 + (unsigned)(isdigit((unsigned char)p[i]) ? p[i] - '0' :
                              tolower((unsigned char)p[i]) - 'a' + 10);
  }
  return 0;
}

/* p points after the opening quote. Returns the position after the
   closing quote, or NULL when the string is not terminated. */
static const char *
read_string(const char *p, char *out, size_t outsz) {
  size_t n = 0;

  while(*p && *p != '"') {
    if(*p != '\\') {
      if(n + 1 < outsz) {
        out[n++] = *p;
      }
      p++;
      continue;
    }
    p++;
    switch(*p) {
    case 'b': put_utf8(out, outsz, &n, '\b'); break;
    case 'f': put_utf8(out, outsz, &n, '\f'); break;
    case 'n': put_utf8(out, outsz, &n, '\n'); break;
    case 'r': put_utf8(out, outsz, &n, '\r'); break;
    case 't': put_utf8(out, outsz, &n, '\t'); break;
    case 'u': {
      unsigned cp, lo;

      if(hex4(p + 1, &cp) || !cp) {
        return NULL;   /* \u0000 would cut the string short */
      }
      p += 4;
      if(cp >= 0xD800 && cp < 0xDC00 && p[1] == '\\' && p[2] == 'u' &&
         !hex4(p + 3, &lo) && lo >= 0xDC00 && lo < 0xE000) {
        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
        p += 6;
      }
      put_utf8(out, outsz, &n, cp);
      break;
    }
    case 0:
      return NULL;
    default:
      put_utf8(out, outsz, &n, (unsigned char)*p);
      break;
    }
    p++;
  }
  if(outsz) {
    out[n] = 0;
  }
  return *p == '"' ? p + 1 : NULL;
}

static const char *
skip_ws(const char *p) {
  while(*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
    p++;
  }
  return p;
}

/* Position after "key": , or NULL. */
static const char *
find_key(const char *json, const char *key) {
  size_t key_len = strlen(key);
  const char *p = json;

  while((p=strchr(p, '"'))) {
    p++;
    if(!strncmp(p, key, key_len) && p[key_len] == '"') {
      const char *q = skip_ws(p + key_len + 1);

      if(*q == ':') {
        return skip_ws(q + 1);
      }
    }
  }
  return NULL;
}

int
json_get_string(const char *json, const char *key, char *out,
                size_t outsz) {
  const char *p = find_key(json, key);

  if(!p || *p != '"') {
    return 0;
  }
  return read_string(p + 1, out, outsz) != NULL;
}

int
json_is_false(const char *json, const char *key) {
  const char *p = find_key(json, key);

  return p && !strncmp(p, "false", 5);
}

int
json_is_true(const char *json, const char *key) {
  const char *p = find_key(json, key);

  return p && !strncmp(p, "true", 4);
}

int
json_each_string(const char *json, const char *key,
                 int (*fn)(const char *s, void *ctx), void *ctx) {
  const char *p = find_key(json, key);

  return p ? json_array_each_string(p, fn, ctx) : 0;
}

int
json_get_int(const char *json, const char *key, long *out) {
  const char *p = find_key(json, key);
  char *end;

  if(!p || !(*p == '-' || (*p >= '0' && *p <= '9'))) {
    return 0;
  }
  *out = strtol(p, &end, 10);
  return end != p;
}

int
json_array_each_string(const char *json,
                       int (*fn)(const char *s, void *ctx), void *ctx) {
  const char *p = skip_ws(json);
  char value[4096];   /* larger than any accepted link, so a long one is
                         refused rather than cut short */
  int count = 0;

  if(*p != '[') {
    return 0;
  }
  p = skip_ws(p + 1);
  while(*p == '"') {
    if(!(p=read_string(p + 1, value, sizeof(value)))) {
      return count;
    }
    if(fn(value, ctx)) {
      return -1;
    }
    count++;
    p = skip_ws(p);
    if(*p != ',') {
      break;
    }
    p = skip_ws(p + 1);
  }
  return count;
}

void
url_decode(const char *in, size_t len, char *out, size_t outsz, int plus) {
  size_t i, n = 0;

  for(i = 0; i < len && n + 1 < outsz; i++) {
    if(in[i] == '%' && i + 2 < len && isxdigit((unsigned char)in[i + 1]) &&
       isxdigit((unsigned char)in[i + 2]) &&
       !(in[i + 1] == '0' && in[i + 2] == '0')) {   /* %00 stays as it is */
      char hex[3] = { in[i + 1], in[i + 2], 0 };
      unsigned v;

      sscanf(hex, "%x", &v);
      out[n++] = (char)v;
      i += 2;
    } else if(plus && in[i] == '+') {
      out[n++] = ' ';
    } else {
      out[n++] = in[i];
    }
  }
  if(outsz) {
    out[n] = 0;
  }
}

const char *
url_check(const char *url) {
  const char *host;
  size_t len = strlen(url);
  size_t i;

  if(!strncmp(url, "http://", 7)) {
    host = url + 7;
  } else if(!strncmp(url, "https://", 8)) {
    host = url + 8;
  } else {
    return "the link must start with http:// or https://";
  }
  if(!*host || *host == '/') {
    return "the link has no host";
  }
  if(len >= 2048) {
    return "the link is too long";
  }
  for(i = 0; i < len; i++) {
    unsigned char c = (unsigned char)url[i];

    if(c <= 0x20 || c == 0x7F) {
      const char *rest = url + i + strspn(url + i, " \t");

      if(!strncasecmp(rest, "http://", 7) ||
         !strncasecmp(rest, "https://", 8)) {
        return "put each link on its own line";
      }
      return "the link contains spaces or control characters";
    }
  }
  return NULL;
}

void
url_host(const char *url, char *out, size_t outsz) {
  const char *p = strstr(url, "://"), *at;
  size_t n;

  p = p ? p + 3 : url;
  n = strcspn(p, "/?#");
  while((at=memchr(p, '@', n))) {
    n -= (size_t)(at + 1 - p);
    p = at + 1;
  }
  snprintf(out, outsz, "%.*s", (int)(n > 255 ? 255 : n), p);
}

void
url_file_name(const char *url, char *out, size_t outsz) {
  const char *start = strstr(url, "://");
  const char *end, *slash;

  start = start ? start + 3 : url;
  end = start + strcspn(start, "?#");
  slash = NULL;
  for(const char *p = start; p < end; p++) {
    if(*p == '/') {
      slash = p;
    }
  }
  if(!slash || slash + 1 >= end) {
    out[0] = 0;
    return;
  }
  url_decode(slash + 1, (size_t)(end - slash - 1), out, outsz, 0);
}

void
link_encode(const char *in, char *out, size_t outsz) {
  static const char hex[] = "0123456789ABCDEF";
  size_t n = 0;

  for(; *in; in++) {
    unsigned char c = (unsigned char)*in;

    if(c <= 0x20 || c >= 0x7F) {
      if(n + 3 >= outsz) {
        break;
      }
      out[n++] = '%';
      out[n++] = hex[c >> 4];
      out[n++] = hex[c & 15];
    } else {
      if(n + 1 >= outsz) {
        break;
      }
      out[n++] = (char)c;
    }
  }
  if(outsz) {
    out[n] = 0;
  }
}

void
utf8_clean(char *s) {
  unsigned char *p = (unsigned char *)s;

  while(*p) {
    unsigned c = *p;
    int need, k, ok = 1;

    if(c < 0x80) {
      p++;
      continue;
    }
    if(c >= 0xC2 && c <= 0xDF) {
      need = 1;
    } else if(c >= 0xE0 && c <= 0xEF) {
      need = 2;
    } else if(c >= 0xF0 && c <= 0xF4) {
      need = 3;
    } else {
      *p++ = '_';
      continue;
    }
    for(k = 1; k <= need; k++) {
      if(!p[k]) {
        *p = 0;           /* cut off at the end */
        return;
      }
      if((p[k] & 0xC0) != 0x80) {
        ok = 0;
        break;
      }
    }
    /* overlong forms, UTF-16 surrogates, above U+10FFFF */
    if(ok && ((c == 0xE0 && p[1] < 0xA0) || (c == 0xED && p[1] > 0x9F) ||
              (c == 0xF0 && p[1] < 0x90) || (c == 0xF4 && p[1] > 0x8F))) {
      ok = 0;
    }
    if(ok) {
      p += need + 1;
    } else {
      *p++ = '_';
    }
  }
}

char *
trim(char *s) {
  size_t n;

  while(*s && isspace((unsigned char)*s)) {
    s++;
  }
  n = strlen(s);
  while(n && isspace((unsigned char)s[n - 1])) {
    s[--n] = 0;
  }
  return s;
}

int
lan_address(char *out, size_t outsz) {
  struct ifaddrs *list, *ifa;
  int rc = -1;

  if(getifaddrs(&list)) {
    return -1;
  }
  for(ifa = list; ifa && rc; ifa = ifa->ifa_next) {
    if(ifa->ifa_addr && ifa->ifa_addr->sa_family == AF_INET &&
       (ifa->ifa_flags & IFF_UP) && !(ifa->ifa_flags & IFF_LOOPBACK) &&
       inet_ntop(AF_INET, &((struct sockaddr_in *)ifa->ifa_addr)->sin_addr,
                 out, (socklen_t)outsz)) {
      rc = 0;
    }
  }
  freeifaddrs(list);
  return rc;
}
