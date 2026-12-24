/* libFuzzer harness for src/fast_parse.c (make fuzz): the Range header of
   a relay request, as the installer or anything else on the console may
   send it.

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "fast.h"

int
LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  uint64_t total = 0, first = 1, last = 0;
  char *value;
  size_t n = size < 8 ? size : 8;
  int rc;

  /* The first bytes choose the file's size, the rest is the header. */
  memcpy(&total, data, n);
  if(size > 8 && (data[8] & 3) == 0) {
    total >>= 40;   /* small files meet small numbers more often */
  }
  if(!(value=malloc(size - n + 1))) {
    return 0;
  }
  memcpy(value, data + n, size - n);
  value[size - n] = 0;

  rc = fast_range_parse(value, total, &first, &last);
  switch(rc) {
  case FAST_RANGE_NONE:
    /* the whole file */
    if(first != 0 || (total && last != total - 1)) {
      abort();
    }
    break;
  case FAST_RANGE_OK:
    /* a range inside the file, never empty */
    if(!total || first > last || last >= total) {
      abort();
    }
    break;
  case FAST_RANGE_UNSAT:
  case FAST_RANGE_OTHER:
    break;
  default:
    abort();
  }
  /* The same header for a file of one byte: only byte 0 can be asked. */
  if(fast_range_parse(value, 1, &first, &last) == FAST_RANGE_OK &&
     (first != 0 || last != 0)) {
    abort();
  }
  free(value);
  return 0;
}
