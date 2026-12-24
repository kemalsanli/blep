/* blep - title: see title.h.

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "http.h"
#include "title.h"

typedef struct reader {
  http_t *h;
  char url[HTTP_URL_MAX];    /* where the first answer came from */
  int64_t until;
} reader_t;


static int64_t
now_ms(void) {
  struct timespec ts;

  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Reads n bytes of the file from at, fewer at its end. Returns how many, or
   -1. The server must be one that gives parts of a file. */
static long
read_part(reader_t *r, uint64_t at, unsigned char *buf, size_t n) {
  char range[64], err[160];
  http_answer_t a;
  size_t got = 0;
  int64_t left;
  long m;

  if((left=r->until - now_ms()) <= 0) {
    return -1;
  }
  http_time_left(r->h, (int)left);     /* of the time for all of it */
  snprintf(range, sizeof(range), "bytes=%llu-%llu", (unsigned long long)at,
           (unsigned long long)(at + n - 1));
  if(http_request(r->h, "GET", r->url, range, NULL, NULL, &a, err,
                  sizeof(err)) || a.status != 206 || a.encoded) {
    return -1;
  }
  snprintf(r->url, sizeof(r->url), "%s", a.url);
  while(got < n && (m=http_read(r->h, buf + got, n - got)) > 0) {
    got += (size_t)m;
    if(now_ms() >= r->until) {
      return -1;
    }
  }
  if(got == n) {             /* its end, so that the connection is kept */
    unsigned char more;

    http_read(r->h, &more, 1);
  }
  return got ? (long)got : -1;
}

/* A part that lies in what was read already, or is read into room. */
static const unsigned char *
part(reader_t *r, const title_place_t *p, const unsigned char *have,
     size_t have_len, uint64_t have_at, unsigned char *room) {
  if(p->at >= have_at && p->at - have_at <= have_len &&
     p->size <= have_len - (p->at - have_at)) {
    return have + (p->at - have_at);
  }
  return read_part(r, p->at, room, p->size) == (long)p->size ? room : NULL;
}

int
title_read(const char *url, int want_icon, int ms, int stay,
           const unsigned char *start, title_t *t) {
  http_opts_t opts = { .connect_ms = ms, .io_ms = ms, .total_ms = ms,
                       .max_redirects = 5, .same_host = stay,
                       .keep_alive = 1 };
  title_place_t sfo, json, icon;
  const unsigned char *p;
  unsigned char *buf, *room;
  uint64_t at;
  reader_t r;
  long n;

  memset(t, 0, sizeof(*t));
  snprintf(r.url, sizeof(r.url), "%s", url);
  r.until = now_ms() + ms;
  buf = malloc(TITLE_PART * 2);
  r.h = buf ? http_new(&opts) : NULL;
  if(!r.h) {
    free(buf);
    return -1;
  }
  room = buf + TITLE_PART;
  if(start) {
    memcpy(buf, start, TITLE_PART);
  }
  if((n=start ? TITLE_PART : read_part(&r, 0, buf, TITLE_PART)) > 0 &&
     !title_table_at(buf, (size_t)n, &at) &&
     (!at || (n=read_part(&r, at, buf, TITLE_PART)) > 0) &&
     !title_table(buf, (size_t)n, at, t->content_id, &sfo, &json, &icon)) {
    if(json.size && (p=part(&r, &json, buf, (size_t)n, at, room))) {
      title_from_json(p, json.size, t->name);
    } else if(sfo.size && (p=part(&r, &sfo, buf, (size_t)n, at, room))) {
      title_from_sfo(p, sfo.size, t->name);
    }
    t->has_icon = icon.size > 8;
    if(want_icon && t->has_icon && (t->icon=malloc(icon.size))) {
      if(read_part(&r, icon.at, t->icon, icon.size) == (long)icon.size &&
         !memcmp(t->icon, "\x89PNG\r\n\x1A\n", 8)) {
        t->icon_len = icon.size;
      } else {
        free(t->icon);
        t->icon = NULL;
      }
    }
  }
  http_close(r.h);
  free(buf);
  return t->name[0] || (want_icon ? t->icon != NULL : t->has_icon) ? 0 : -1;
}
