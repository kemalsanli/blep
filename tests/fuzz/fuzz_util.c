/* libFuzzer harness for src/util.c (make fuzz).

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "util.h"

/* Strict UTF-8: no overlong forms, no surrogates, nothing above U+10FFFF. */
static int
valid_utf8(const unsigned char *p) {
  while(*p) {
    unsigned c = *p;
    int need, k;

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
      return 0;
    }
    for(k = 1; k <= need; k++) {
      if((p[k] & 0xC0) != 0x80) {
        return 0;
      }
    }
    if((c == 0xE0 && p[1] < 0xA0) || (c == 0xED && p[1] > 0x9F) ||
       (c == 0xF0 && p[1] < 0x90) || (c == 0xF4 && p[1] > 0x8F)) {
      return 0;
    }
    p += need + 1;
  }
  return 1;
}

/* link_encode's output: only bytes a link holds as they are, it fits, and
   when cut short it is the start of the whole encoding, ending between two
   escapes. Inputs are at most 8192 bytes (-max_len). */
static void
check_link(const char *in, char *out, size_t outsz) {
  static char full[3 * 8192 + 1];
  size_t i, n, at = 0;

  link_encode(in, out, outsz);
  n = strlen(out);
  if(outsz && n >= outsz) {
    abort();
  }
  for(i = 0; i < n; i++) {
    unsigned char c = (unsigned char)out[i];

    if(c <= 0x20 || c >= 0x7F) {
      abort();
    }
  }
  link_encode(in, full, sizeof(full));
  if(strncmp(full, out, n)) {
    abort();
  }
  for(i = 0; in[i] && at < n; i++) {
    unsigned char c = (unsigned char)in[i];

    at += (c <= 0x20 || c >= 0x7F) ? 3 : 1;
  }
  if(at != n) {
    abort();
  }
}

static int
count(const char *s, void *ctx) {
  (void)s;
  (*(int *)ctx)++;
  return 0;
}

int
LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  char *text = malloc(size + 1);
  char out[4096], enc[8192], dec[4096], small[7];
  sbuf_t sb;
  int n = 0;
  long back;
  size_t elen;

  if(!text) {
    return 0;
  }
  memcpy(text, data, size);
  text[size] = 0;

  json_get_string(text, "url", out, sizeof(out));
  json_get_string(text, "url", small, sizeof(small));
  json_each_string(text, "urls", count, &n);
  json_is_false(text, "check");
  url_decode(text, size, out, sizeof(out), 1);
  url_decode(text, size, small, sizeof(small), 0);
  url_check(text);
  url_file_name(text, out, sizeof(out));
  url_file_name(text, small, sizeof(small));

  /* base64url must round-trip, and decode must survive anything */
  if((elen=b64url_encode((const char *)data, size, enc, sizeof(enc)))) {
    back = b64url_decode(enc, elen, dec, sizeof(dec));
    if(size < sizeof(dec) && (back != (long)size || memcmp(dec, data, size))) {
      abort();
    }
  }
  b64url_decode(text, size, dec, sizeof(dec));
  b64url_decode(text, size, small, sizeof(small));

  sb_init(&sb, small, sizeof(small));
  sb_json(&sb, text);
  sb_printf(&sb, "%s", text);
  if(strlen(small) != sb.len || sb.len >= sizeof(small)) {
    abort();
  }

  /* links put back as %XX, at every size */
  check_link(text, enc, sizeof(enc));
  check_link(text, small, sizeof(small));
  check_link(text, small, 1);

  /* names made valid UTF-8 in place, never longer */
  {
    char *copy = strdup(text);
    size_t before;

    if(copy) {
      before = strlen(copy);
      utf8_clean(copy);
      if(!valid_utf8((const unsigned char *)copy) || strlen(copy) > before) {
        abort();
      }
      free(copy);
    }
  }

  {
    long v;

    json_array_each_string(text, count, &n);
    json_get_int(text, "error_code", &v);
  }

  trim(text);
  free(text);
  return 0;
}
