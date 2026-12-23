/* blep - title: reading the parts of a package (see title.h).

   A PS4 package starts with its table (big-endian): how many entries at
   0x10, where they are at 0x18, the content id at 0x40; an entry has 32
   bytes: id, name, flags, flags, offset, size. A PS5 package has the same
   table further on, and says where at 0x58 (little-endian).

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#include <ctype.h>
#include <stdio.h>
#include <string.h>

#include "json.h"
#include "title.h"
#include "util.h"

#define ENTRIES_MAX  1024
#define PARAM_MAX    TITLE_PART
#define ENCRYPTED    0x80000000u

enum { ID_SFO = 0x1000, ID_ICON = 0x1200, ID_JSON = 0x2000 };


static uint32_t
be32(const unsigned char *p) {
  return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 |
         p[3];
}

static uint32_t
le32(const unsigned char *p) {
  return (uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 |
         p[0];
}

static uint32_t
le16(const unsigned char *p) {
  return (uint32_t)p[1] << 8 | p[0];
}

int
title_table_at(const unsigned char *head, size_t n, uint64_t *at) {
  if(n >= 4 && !memcmp(head, "\x7F" "CNT", 4)) {
    *at = 0;
    return 0;
  }
  if(n < 0x60 || memcmp(head, "\x7F" "FIH", 4)) {
    return -1;
  }
  *at = (uint64_t)le32(head + 0x5C) << 32 | le32(head + 0x58);
  return *at && *at < 1ULL << 50 ? 0 : -1;
}

int
title_table(const unsigned char *table, size_t n, uint64_t at,
            char content_id[TITLE_ID_MAX], title_place_t *sfo,
            title_place_t *json, title_place_t *icon) {
  uint32_t count, start, i;

  memset(sfo, 0, sizeof(*sfo));
  memset(json, 0, sizeof(*json));
  memset(icon, 0, sizeof(*icon));
  content_id[0] = 0;
  if(n < 0x80 || memcmp(table, "\x7F" "CNT", 4)) {
    return -1;
  }
  for(i = 0; i < TITLE_ID_MAX - 1; i++) {
    int c = table[0x40 + i];

    if(!isalnum(c) && c != '-' && c != '_') {
      break;
    }
    content_id[i] = (char)c;
  }
  content_id[i] = 0;
  count = be32(table + 0x10);
  start = be32(table + 0x18);
  if(count > ENTRIES_MAX || start > n || (size_t)count * 32 > n - start) {
    return -1;
  }
  for(i = 0; i < count; i++) {
    const unsigned char *e = table + start + i * 32;
    uint32_t id = be32(e), size = be32(e + 20);
    title_place_t *p = id == ID_SFO ? sfo : id == ID_JSON ? json :
                       id == ID_ICON ? icon : NULL;

    if(p && !p->size && !(be32(e + 8) & ENCRYPTED) &&
       size <= (p == icon ? TITLE_ICON_MAX : PARAM_MAX)) {
      p->at = at + be32(e + 16);
      p->size = size;
    }
  }
  return 0;
}

/* Header: magic, version, where keys and values start, how many; then 16
   bytes for each: key, type, length, room, value (little-endian). */
static void
sfo_value(const unsigned char *sfo, size_t n, const char *key, char *out,
          size_t outsz) {
  uint32_t keys, values, count, i;
  size_t key_len = strlen(key) + 1;

  out[0] = 0;
  if(n < 20 || memcmp(sfo, "\0PSF", 4)) {
    return;
  }
  keys = le32(sfo + 8);
  values = le32(sfo + 12);
  count = le32(sfo + 16);
  if(keys > n || values > n || count > (n - 20) / 16) {
    return;
  }
  for(i = 0; i < count; i++) {
    const unsigned char *e = sfo + 20 + i * 16;
    size_t k = le16(e), len = le32(e + 4), v = le32(e + 12);

    if(k > n - keys || n - keys - k < key_len ||
       memcmp(sfo + keys + k, key, key_len)) {
      continue;
    }
    if(v > n - values || len > n - values - v) {
      return;
    }
    len = strnlen((const char *)sfo + values + v, len);
    if(len >= outsz) {
      len = outsz - 1;
    }
    memcpy(out, sfo + values + v, len);
    out[len] = 0;
    return;
  }
}

static void
tidy(char *name) {
  char *p;

  for(p = name; *p; p++) {
    if((unsigned char)*p < 0x20 || *p == 0x7F) {
      *p = ' ';              /* some names have a line break */
    }
  }
  utf8_clean(name);
  p = trim(name);
  memmove(name, p, strlen(p) + 1);
}

void
title_from_sfo(const unsigned char *sfo, size_t n, char out[256]) {
  char category[8];
  size_t len;

  sfo_value(sfo, n, "TITLE", out, 256);
  tidy(out);
  sfo_value(sfo, n, "CATEGORY", category, sizeof(category));
  len = strlen(out);
  if(len && len < 240 && !strncmp(category, "gp", 2)) {
    snprintf(out + len, 256 - len, " (update)");   /* named as its game */
  }
}

/* { "localizedParameters": { "defaultLanguage": "en-US",
     "en-US": { "titleName": "..." }, ... } } */
void
title_from_json(const unsigned char *json, size_t n, char out[256]) {
  const char *p = (const char *)json, *end = p + strnlen(p, n), *names, *v;
  char language[16] = "";

  out[0] = 0;
  if(!(names=json_member(p, end, "localizedParameters"))) {
    return;
  }
  if((v=json_member(names, end, "defaultLanguage")) && *v == '"') {
    if(!json_string(v, end, language, sizeof(language))) {
      return;
    }
  }
  v = language[0] ? json_member(names, end, language) : NULL;
  if(!v) {
    v = json_member(names, end, "en-US");
  }
  if(v && (v=json_member(v, end, "titleName")) && *v == '"') {
    if(!json_string(v, end, out, 256)) {
      out[0] = 0;
    }
    tidy(out);
  }
}
