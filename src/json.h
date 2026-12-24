/* blep - json: walks through JSON of which only a few values are wanted.

   No allocation and no sockets; it is fuzzed. Each call takes a place in the
   text and where the text ends, and returns the place after what it read, or
   NULL when that is not JSON.

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#ifndef BLEP_JSON_H
#define BLEP_JSON_H

#include <stddef.h>

/* Past white space; never NULL. */
const char *json_space(const char *p, const char *end);

/* Past the string at p, which starts with a quote. out gets it as clean
   UTF-8, or "" when it is too long; out may be NULL. After NULL out is
   still a string, but holds only what came before the mistake. */
const char *json_string(const char *p, const char *end, char *out,
                        size_t outsz);

/* Past any value. */
const char *json_skip(const char *p, const char *end);

/* The value of a member of the object at p, or NULL. */
const char *json_member(const char *p, const char *end, const char *key);

/* The character v as UTF-8 (at most 4 bytes and the end) in out. -1 for
   control characters and what is no character. */
int utf8_put(unsigned long v, char out[8]);

#endif
