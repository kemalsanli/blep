/* libFuzzer harness for src/http_parse.c (make fuzz): everything http.c
   reads from a server before it trusts it.

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "http.h"

static void
check_text(const char *s, size_t cap) {
  if(strnlen(s, cap) >= cap) {
    abort();
  }
}

/* The head parser on bytes that are not terminated: the sanitizer sees
   any read past len. */
static void
fuzz_head(const uint8_t *data, size_t size) {
  char *head = malloc(size ? size : 1);
  http_answer_t a;
  size_t end;

  if(!head) {
    return;
  }
  memcpy(head, data, size);
  end = http_head_end(head, size);
  if(end > size) {
    abort();
  }
  memset(&a, 0xA5, sizeof(a));
  if(end && !http_parse_head(head, end, &a)) {
    if(a.status < 100 || a.status > 999 || a.length < -1) {
      abort();
    }
    if(a.has_range && (a.first > a.last ||
                       (a.has_total && a.last >= a.total))) {
      abort();
    }
    check_text(a.etag, sizeof(a.etag));
    check_text(a.last_modified, sizeof(a.last_modified));
    check_text(a.location, sizeof(a.location));
  }
  /* A head cut anywhere is refused or parsed, never read past. */
  http_parse_head(head, size, &a);
  free(head);
}

/* Decodes all of in, feeding it and taking output in pieces whose sizes
   come from sizes (cycled). Returns the last result; the body goes to out
   (cap bytes), its length to *made, the input used to *used. */
static int
decode(const uint8_t *in, size_t size, const uint8_t *sizes, size_t nsizes,
       uint8_t *out, size_t cap, size_t *made, size_t *used) {
  http_chunked_t c;
  size_t k = 0;
  int rc = 0;

  memset(&c, 0, sizeof(c));
  *made = *used = 0;
  while(rc == 0 && *used < size) {
    size_t n_in = nsizes ? (size_t)sizes[k++ % nsizes] + 1 : size;
    size_t n_out = nsizes ? (size_t)sizes[k++ % nsizes] + 1 : cap;
    size_t give, room;

    if(n_in > size - *used) {
      n_in = size - *used;
    }
    if(n_out > cap - *made) {
      n_out = cap - *made;
    }
    give = n_in;
    room = n_out;
    rc = http_chunked_step(&c, in + *used, &give, out + *made, &room);
    if(give > n_in || room > n_out) {
      abort();
    }
    *used += give;
    *made += room;
    if(rc == 0 && !give && !room && n_in && n_out) {
      abort();   /* no progress with input and room at hand */
    }
  }
  return rc;
}

/* A body decoded in one go and in arbitrary pieces is the same body. */
static void
fuzz_chunked(const uint8_t *data, size_t size) {
  size_t nsizes = size < 8 ? size : 8;
  const uint8_t *in = data + nsizes;
  size_t n = size - nsizes, made1, made2, used1, used2;
  uint8_t *copy = malloc(n ? n : 1), *out1, *out2;
  int rc1, rc2;

  out1 = malloc(n + 1);   /* decoding never makes more than it reads */
  out2 = malloc(n + 1);
  if(!copy || !out1 || !out2) {
    free(copy);
    free(out1);
    free(out2);
    return;
  }
  memcpy(copy, in, n);
  rc1 = decode(copy, n, NULL, 0, out1, n + 1, &made1, &used1);
  rc2 = decode(copy, n, data, nsizes, out2, n + 1, &made2, &used2);
  if(rc1 != rc2 || made1 != made2 || memcmp(out1, out2, made1) ||
     (rc1 >= 0 && used1 != used2) || made1 > n) {
    abort();
  }
  free(copy);
  free(out1);
  free(out2);
}

static void
fuzz_url(const uint8_t *data, size_t size) {
  char *text = malloc(size + 1), out[HTTP_URL_MAX], small[24];
  http_url_t u;
  char *location;

  if(!text) {
    return;
  }
  memcpy(text, data, size);
  text[size] = 0;
  if(!http_url_split(text, &u)) {
    size_t len = strlen(text);

    check_text(u.host, sizeof(u.host));
    if(!u.host[0] || u.port < 1 || u.port > 65535 || u.path < text ||
       u.path > text + len || u.path_len > (size_t)(text + len - u.path)) {
      abort();
    }
  }
  /* the first line is the address a redirect came from, the rest where
     it points */
  if((location=strchr(text, '\n'))) {
    *location++ = 0;
    if(!http_url_resolve(text, location, out, sizeof(out))) {
      check_text(out, sizeof(out));
      if(http_url_split(out, &u)) {
        abort();
      }
    }
    if(!http_url_resolve(text, location, small, sizeof(small))) {
      check_text(small, sizeof(small));
    }
  }
  free(text);
}

int
LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  fuzz_head(data, size);
  fuzz_chunked(data, size);
  fuzz_url(data, size);
  return 0;
}
