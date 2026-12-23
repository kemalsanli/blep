/* blep - json: see json.h.

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#include <ctype.h>
#include <stdio.h>
#include <string.h>

#include "json.h"
#include "util.h"

#define DEPTH_MAX 32         /* of values inside each other */


int
utf8_put(unsigned long v, char out[8]) {
  if(v < 0x20 || v == 0x7F || v > 0x10FFFF || (v >= 0xD800 && v <= 0xDFFF)) {
    return -1;
  }
  if(v < 0x80) {
    snprintf(out, 8, "%c", (int)v);
  } else if(v < 0x800) {
    snprintf(out, 8, "%c%c", (int)(0xC0 | v >> 6), (int)(0x80 | (v & 63)));
  } else if(v < 0x10000) {
    snprintf(out, 8, "%c%c%c", (int)(0xE0 | v >> 12),
             (int)(0x80 | (v >> 6 & 63)), (int)(0x80 | (v & 63)));
  } else {
    snprintf(out, 8, "%c%c%c%c", (int)(0xF0 | v >> 18),
             (int)(0x80 | (v >> 12 & 63)), (int)(0x80 | (v >> 6 & 63)),
             (int)(0x80 | (v & 63)));
  }
  return 0;
}

const char *
json_space(const char *p, const char *end) {
  while(p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) {
    p++;
  }
  return p;
}

static int
hex4(const char *p, const char *end) {
  int i, v = 0;

  if(end - p < 4) {
    return -1;
  }
  for(i = 0; i < 4; i++) {
    int c = (unsigned char)p[i];

    if(!isxdigit(c)) {
      return -1;
    }
    v = v * 16 + (isdigit(c) ? c - '0' : (c | 32) - 'a' + 10);
  }
  return v;
}

const char *
json_string(const char *p, const char *end, char *out, size_t outsz) {
  size_t n = 0;
  int fits = out != NULL;

  if(out) {
    out[0] = 0;              /* it has an end at every return below */
  }
  for(p++; p < end && *p != '"'; ) {
    char text[8] = { *p, 0 };
    size_t m;

    if(*p != '\\') {
      p++;
    } else {
      const char *from = "\"\\/bfnrt", *to = "\"\\/\b\f\n\r\t", *at;

      if(end - p < 2) {
        return NULL;
      }
      if(p[1] == 'u') {
        long v = hex4(p + 2, end);

        if(v < 0) {
          return NULL;
        }
        p += 6;
        if(v >= 0xD800 && v <= 0xDBFF && end - p >= 6 && p[0] == '\\' &&
           p[1] == 'u') {
          long low = hex4(p + 2, end);

          if(low >= 0xDC00 && low <= 0xDFFF) {
            v = 0x10000 + ((v - 0xD800) << 10) + (low - 0xDC00);
            p += 6;
          }
        }
        if(utf8_put((unsigned long)v, text)) {
          snprintf(text, sizeof(text), "_");   /* a control, half a pair */
        }
      } else {
        if(!(at=strchr(from, p[1])) || !p[1]) {
          return NULL;
        }
        text[0] = to[at - from];
        p += 2;
      }
    }
    m = strlen(text);
    if(!m) {
      return NULL;           /* a zero byte */
    }
    if(fits && n + m < outsz) {
      memcpy(out + n, text, m + 1);
      n += m;
    } else {
      fits = 0;
    }
  }
  if(out && !fits) {
    out[0] = 0;
  } else if(out) {
    utf8_clean(out);
  }
  return p < end ? p + 1 : NULL;
}

static const char *
skip(const char *p, const char *end, int depth) {
  char close;

  if((p=json_space(p, end)) >= end) {
    return NULL;
  }
  if(*p == '"') {
    return json_string(p, end, NULL, 0);
  }
  if(*p != '{' && *p != '[') {
    const char *start = p;

    while(p < end && (isalnum((unsigned char)*p) || *p == '-' || *p == '+' ||
                      *p == '.')) {
      p++;
    }
    return p > start ? p : NULL;
  }
  if(depth >= DEPTH_MAX) {
    return NULL;
  }
  close = *p == '{' ? '}' : ']';
  p = json_space(p + 1, end);
  while(p < end && *p != close) {
    if(close == '}') {
      if(*p != '"' || !(p=json_string(p, end, NULL, 0)) ||
         (p=json_space(p, end)) >= end || *p++ != ':') {
        return NULL;
      }
    }
    if(!(p=skip(p, end, depth + 1)) ||
       (p=json_space(p, end)) >= end) {
      return NULL;
    }
    if(*p == ',') {
      p = json_space(p + 1, end);
    } else if(*p != close) {
      return NULL;
    }
  }
  return p < end ? p + 1 : NULL;
}

const char *
json_skip(const char *p, const char *end) {
  return skip(p, end, 0);
}

const char *
json_member(const char *p, const char *end, const char *key) {
  char name[64];

  if((p=json_space(p, end)) >= end || *p != '{') {
    return NULL;
  }
  p = json_space(p + 1, end);
  while(p < end && *p == '"') {
    if(!(p=json_string(p, end, name, sizeof(name))) ||
       (p=json_space(p, end)) >= end || *p++ != ':' ||
       (p=json_space(p, end)) >= end) {
      return NULL;
    }
    if(!strcmp(name, key)) {
      return p;
    }
    if(!(p=json_skip(p, end)) || (p=json_space(p, end)) >= end || *p != ',') {
      return NULL;
    }
    p = json_space(p + 1, end);
  }
  return NULL;
}
