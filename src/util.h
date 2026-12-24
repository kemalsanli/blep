/* blep: string helpers for URLs and JSON.

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#ifndef BLEP_UTIL_H
#define BLEP_UTIL_H

#include <stddef.h>
#include <stdint.h>

/* A bounded text buffer: appends never write past cap, and the text stays
   terminated. Once something did not fit, full is set and later appends are
   dropped, so a truncated JSON document can be detected. */
typedef struct sbuf {
  char *buf;
  size_t cap;
  size_t len;
  int full;
} sbuf_t;

void sb_init(sbuf_t *sb, char *buf, size_t cap);
void sb_printf(sbuf_t *sb, const char *fmt, ...)
  __attribute__((format(printf, 2, 3)));

/* Appends s as JSON string content (no quotes). */
void sb_json(sbuf_t *sb, const char *s);

/* base64url without padding. encode returns the length written, or 0 when
   out is too small; decode returns the length, or -1 on bad input. */
size_t b64url_encode(const char *in, size_t len, char *out, size_t outsz);
long b64url_decode(const char *in, size_t len, char *out, size_t outsz);

/* Clears len bytes in a way the compiler may not drop, for buffers that
   held a secret. */
void wipe(void *buf, size_t len);

/* Milliseconds from a clock that never goes backwards. */
int64_t now_ms(void);

/* Finds "key": "value" anywhere in a JSON text and decodes the value.
   Returns 1 when found. */
int json_get_string(const char *json, const char *key, char *out,
                    size_t outsz);

/* 1 when the JSON text holds "key": false (or true). */
int json_is_false(const char *json, const char *key);
int json_is_true(const char *json, const char *key);

/* Calls fn for each string in the array "key": [ ... ]. Returns the
   number of strings, or -1 when fn returned non-zero. */
int json_each_string(const char *json, const char *key,
                     int (*fn)(const char *s, void *ctx), void *ctx);

/* The same for a JSON text that is itself an array of strings. */
int json_array_each_string(const char *json,
                           int (*fn)(const char *s, void *ctx), void *ctx);

/* Finds "key": <integer>. Returns 1 when found. */
int json_get_int(const char *json, const char *key, long *out);

/* Decodes %XX escapes; with plus set, '+' becomes a space (forms). */
void url_decode(const char *in, size_t len, char *out, size_t outsz,
                int plus);

/* 0 when url is an http:// or https:// link blep can pass on, or a
   reason. */
const char *url_check(const char *url);

/* The file name in a URL, decoded, without query or fragment. */
void url_file_name(const char *url, char *out, size_t outsz);

/* The server of a link, without a user or password: all of it that may be
   written down, since the rest can hold a key. */
void url_host(const char *url, char *out, size_t outsz);

/* Removes leading and trailing whitespace in place. */
char *trim(char *s);
/* Put back as %XX every byte a link cannot hold as it is: space, controls,
   0x7F and up. */
void link_encode(const char *in, char *out, size_t outsz);
/* Make s valid UTF-8 in place: a byte of an invalid sequence becomes '_',
   a sequence cut off at the end is dropped. */
void utf8_clean(char *s);

/* This device's address on the LAN: the first IPv4 address of an interface
   that is up and not loopback. Returns 0, or -1 when there is none. */
int lan_address(char *out, size_t outsz);

#endif
