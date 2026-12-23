/* blep - fast: the parser for the Range header of a relay request. It
   reads what the installer (or anything else on the console) sends, so it
   lives apart from the sockets and is fuzzed (tests/fuzz/fuzz_range.c).

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#include <string.h>
#include <strings.h>

#include "fast.h"

static const char *
skip_blank(const char *p) {
  while(*p == ' ' || *p == '\t') {
    p++;
  }
  return p;
}

/* Decimal digits at *p. 1 when there is at least one and the number fits;
   0 when there is none; -1 when it does not fit. */
static int
number(const char **p, uint64_t *out) {
  const char *s = *p;
  uint64_t v = 0;

  if(*s < '0' || *s > '9') {
    return 0;
  }
  while(*s >= '0' && *s <= '9') {
    unsigned d = (unsigned)(*s - '0');

    if(v > (UINT64_MAX - d) / 10) {
      return -1;
    }
    v = v * 10 + d;
    s++;
  }
  *p = s;
  *out = v;
  return 1;
}

int
fast_range_parse(const char *value, uint64_t total, uint64_t *first,
                 uint64_t *last) {
  const char *p = value ? skip_blank(value) : "";
  uint64_t a = 0, b = 0;
  int has_a, has_b;

  *first = 0;
  *last = total ? total - 1 : 0;
  if(!*p) {
    return FAST_RANGE_NONE;
  }
  if(strncasecmp(p, "bytes", 5)) {
    return FAST_RANGE_OTHER;
  }
  p = skip_blank(p + 5);
  if(*p != '=') {
    return FAST_RANGE_OTHER;
  }
  p = skip_blank(p + 1);
  if((has_a=number(&p, &a)) < 0) {
    return FAST_RANGE_OTHER;
  }
  p = skip_blank(p);
  if(*p != '-') {
    return FAST_RANGE_OTHER;
  }
  p = skip_blank(p + 1);
  if((has_b=number(&p, &b)) < 0) {
    return FAST_RANGE_OTHER;
  }
  p = skip_blank(p);
  if(*p || (!has_a && !has_b)) {
    return FAST_RANGE_OTHER;   /* more ranges, or nothing */
  }
  if(!total) {
    return FAST_RANGE_UNSAT;
  }
  if(!has_a) {
    /* bytes=-n: the last n bytes */
    if(!b) {
      return FAST_RANGE_UNSAT;
    }
    *first = b >= total ? 0 : total - b;
    *last = total - 1;
    return FAST_RANGE_OK;
  }
  if(has_b && b < a) {
    return FAST_RANGE_OTHER;   /* not a range: servers ignore the header */
  }
  if(a >= total) {
    return FAST_RANGE_UNSAT;
  }
  *first = a;
  *last = has_b && b < total ? b : total - 1;
  return FAST_RANGE_OK;
}
