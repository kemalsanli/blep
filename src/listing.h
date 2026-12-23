/* blep - listing: reads the folder listing of a file server.

   Two kinds of answers are understood. JSON: an array of entries, or an
   object with one, as Caddy, nginx (autoindex_format json) and others write
   it; docs/LIBRARY.md has the fields. HTML: the page that nearly every
   server makes for a folder, of which only the links count. No sockets and
   no allocation here; it is fuzzed.

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#ifndef BLEP_LISTING_H
#define BLEP_LISTING_H

#include <stddef.h>
#include <stdint.h>

#include "http.h"

enum {
  LISTING_FOLDER,
  LISTING_PACKAGE,         /* its path ends in .pkg */
  LISTING_IMAGE            /* .png, .jpg, .jpeg or .webp */
};

typedef struct listing_entry {
  int kind;
  char url[HTTP_URL_MAX];  /* absolute; a folder's ends in / (or .json) */
  char name[256];          /* the last part of its path, decoded */
  char title[256];         /* only from JSON; else empty */
  char icon[HTTP_URL_MAX]; /* only from JSON, absolute; else empty */
  uint64_t size;           /* 0: not told. HTML often rounds it ("3.0G") */
} listing_entry_t;

/* Calls fn for each entry of the listing in data, which came from url, until
   fn returns non-zero. Given are only
   - folders directly below url's own folder, so neither the way up nor
     links to anywhere else,
   - packages and images on url's host.
   Returns how many were given. */
int listing_parse(const char *url, const char *data, size_t len,
                  int (*fn)(const listing_entry_t *e, void *ctx), void *ctx);

/* What of url comes after the folder that dir is in or names: "a/b.pkg" for
   http://nas/x/a/b.pkg and http://nas/x/. NULL when url is not below it.
   %41 and A are the same. */
const char *listing_below(const char *dir, const char *url);

#endif
