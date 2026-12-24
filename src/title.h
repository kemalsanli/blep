/* blep - title: a package's own name and picture.

   Without them the console's Downloads list shows a file name. Both are in
   the package itself, near its start (PS4) or before its last part (PS5),
   and not encrypted: some 60 KB and the picture are read, not the package.

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#ifndef BLEP_TITLE_H
#define BLEP_TITLE_H

#include <stddef.h>
#include <stdint.h>

#define TITLE_PART      65536              /* of a package, read at a time */
#define TITLE_ICON_MAX  (1024 * 1024)
#define TITLE_ID_MAX    37                 /* a content id and its end */

typedef struct title {
  char name[256];                          /* "" when there is none */
  char content_id[TITLE_ID_MAX];
  int has_icon;                            /* there is a picture */
  unsigned char *icon;                     /* a PNG; the caller frees it */
  size_t icon_len;
} title_t;

/* Reads both from the package at url, within about ms milliseconds.
   want_icon 0: the name only. stay: redirects to other hosts are not
   followed, for a package that nobody has chosen yet. start is the file's first TITLE_PART bytes
   when the caller has them, else NULL. Returns 0 when at least one was
   found, or -1. */
int title_read(const char *url, int want_icon, int ms, int stay,
               const unsigned char *start, title_t *t);


/* ---- parsing (title_parse.c; no sockets, fuzzed) ------------------------- */

typedef struct title_place {
  uint64_t at;                             /* in the file */
  uint32_t size;                           /* 0: not there */
} title_place_t;

/* Where the package's table is, from its first n bytes: at the start for a
   PS4 package, elsewhere for a PS5 one. 0 or -1. */
int title_table_at(const unsigned char *head, size_t n, uint64_t *at);

/* Reads the table, whose first n bytes are given and which starts at at in
   the file. sfo and json hold the name (PS4, PS5). 0 or -1. */
int title_table(const unsigned char *table, size_t n, uint64_t at,
                char content_id[TITLE_ID_MAX], title_place_t *sfo,
                title_place_t *json, title_place_t *icon);

/* The name in a param.sfo or a param.json; "" when it has none. */
void title_from_sfo(const unsigned char *sfo, size_t n, char out[256]);
void title_from_json(const unsigned char *json, size_t n, char out[256]);

#endif
