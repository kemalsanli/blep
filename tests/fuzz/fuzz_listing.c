/* libFuzzer harness for src/listing.c and src/json.c (make fuzz): the
   listing of a file server, as any server may send it.

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "listing.h"

typedef struct count {
  const char *url;
  int given, most;
} count_t;

/* What every caller relies on. */
static int
check(const listing_entry_t *e, void *ctx) {
  count_t *c = ctx;
  const char *below;
  http_url_t base, u;
  size_t n = strlen(e->url);

  if(http_url_split(c->url, &base) || http_url_split(e->url, &u) ||
     strcmp(base.host, u.host) || !e->name[0] ||
     strlen(e->name) >= sizeof(e->name) ||
     strlen(e->title) >= sizeof(e->title)) {
    abort();
  }
  if(e->icon[0] && (http_url_split(e->icon, &u) || strcmp(base.host, u.host))) {
    abort();
  }
  if(e->kind == LISTING_FOLDER) {
    /* one step down: "name/" or "name.json" */
    below = listing_below(c->url, e->url);
    if(!below || !*below || strcspn(below, "/") + 1 < strlen(below) ||
       strpbrk(e->url, "?#") ||
       (e->url[n - 1] != '/' && strncasecmp(e->url + n - 5, ".json", 5))) {
      abort();
    }
  } else if(e->kind != LISTING_PACKAGE && e->kind != LISTING_IMAGE) {
    abort();
  }
  return ++c->given >= c->most;
}

int
LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  static const char *const URLS[] = {
    "http://nas/", "http://nas.local:8080/a%20b/c/", "https://nas/x.json",
    "http://[fe80::1]/g/"
  };
  count_t c = { NULL, 0, 1000 };
  char *text;
  int n;

  if(!size || !(text=malloc(size))) {
    return 0;
  }
  c.url = URLS[data[0] & 3];
  c.most = data[0] & 4 ? 1000 : 2;
  memcpy(text, data + 1, size - 1);   /* no end mark: it needs none */
  n = listing_parse(c.url, text, size - 1, check, &c);
  if(n != c.given || n > c.most) {
    abort();
  }
  free(text);
  return 0;
}
