/* libFuzzer harness for src/title_parse.c and src/json.c (make fuzz): the
   parts of a package that name it, as any server may send them.

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "json.h"
#include "title.h"

static void
check_name(const char *name) {
  if(strlen(name) >= 256) {
    abort();
  }
  for(; *name; name++) {
    if((unsigned char)*name < 0x20 || *name == 0x7F) {
      abort();
    }
  }
}

int
LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  title_place_t sfo, json, icon;
  char name[256], id[TITLE_ID_MAX];
  unsigned char *part;
  uint64_t at;

  if(!size || !(part=malloc(size))) {
    return 0;
  }
  /* The first byte says what the rest is; most inputs get the start that
     the parser looks for. */
  memcpy(part, data, size);
  switch(data[0] & 3) {
  case 0:
    title_from_json(part + 1, size - 1, name);
    check_name(name);
    break;
  case 1:
    if(size > 5) {
      memcpy(part + 1, "\0PSF", 4);
    }
    title_from_sfo(part + 1, size - 1, name);
    check_name(name);
    break;
  case 2:
    if(size > 5) {
      memcpy(part + 1, "\x7F" "FIH", 4);
    }
    title_table_at(part + 1, size - 1, &at);
    break;
  default:
    if(size > 5) {
      memcpy(part + 1, "\x7F" "CNT", 4);
    }
    if(!title_table(part + 1, size - 1, 4096, id, &sfo, &json, &icon) &&
       (icon.size > TITLE_ICON_MAX || sfo.size > TITLE_PART ||
        json.size > TITLE_PART || strlen(id) >= TITLE_ID_MAX)) {
      abort();
    }
  }
  free(part);
  return 0;
}
