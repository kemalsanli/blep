/* blep - fast: the relay's own way to a link.

   The legacy relay fetches each installer request through the console's
   HTTP library, about 1.9 MB/s on a line 60 ms long. The fast relay uses
   blep's own client (http.c: raw sockets with a 512 KB receive buffer,
   certificates checked by tls.c) and answers a relay request in one of
   three ways:

   window     from blocks fetched ahead of the installer on up to
              WIN_WORKERS connections into a bounded amount of RAM
              (window.c);
   plain      on one connection of its own for exactly the bytes asked;
   hand-back  with a 302 to the link itself, so the installer goes on
              directly.

   A link moves down this ladder when a rung fails and never ends up slower
   than it was without blep; the legacy relay stays for links blep's own
   client cannot reach. Nothing is written to disk, and nothing is kept
   beyond a window's slots and four small ranges per link.

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#ifndef BLEP_FAST_H
#define BLEP_FAST_H

#include <stddef.h>
#include <stdint.h>

#include "http.h"
#include "util.h"

#define FAST_MIN_SIZE    (256ULL << 20)  /* smaller files get no window */
#define FAST_MIN_CHUNKS  4               /* a debrid link allowed fewer
                                            connections stays direct */
#define FAST_RCVBUF      (512 * 1024)    /* measured: 4x a default socket */
#define FAST_PLAIN_MAX   2               /* connections beside the windows */
#define FAST_PLAIN_WAIT_MS 30000
#define FAST_BAN_MS      600000          /* a failed rung is left alone */
#define FAST_LINKS_MAX   16
#define FAST_MEM_MAX     (216ULL << 20)  /* RAM of all windows' blocks */
#define FAST_TOTAL_MAX   (1ULL << 42)    /* no package is larger */
#define FAST_CACHE_RANGES 4              /* per link ... */
#define FAST_CACHE_BYTES 65536           /* ... of at most this size */
#define FAST_GUARD_FLOOR 10000000ULL     /* bytes/s: a window slower than
                                            this hands the link back */

enum { FAST_MODE_NONE, FAST_MODE_PLAIN, FAST_MODE_WINDOW };
#define FAST_MODE_SAME (-1)   /* fast_begin: this request says nothing about
                                 how the link is served (a few bytes from
                                 memory, a HEAD) */

/* What a job knows of a link, for whoever looks at the link. */
typedef struct fast_hint {
  int conns;       /* the debrid service's "chunks", 0: not known */
  int hand_back;   /* 1: the link may be given back to the installer (it
                      would have gone direct, and nobody asked for the
                      relay). 0 also when nothing is known */
  int job;         /* 1: a job that is not over has this link */
} fast_hint_t;

typedef struct fast_info {
  uint64_t total;
  char last_modified[64];   /* the server's, may be empty */
  int connect_ms;
  int conns;                /* connections at once the server allows, 0 when
                               unknown */
  char why[96];             /* with FAST_FAIL: what happened */
} fast_info_t;

/* Asks for the link's first 64 KiB through blep's own client and
   remembers the link. hint is what the job knows (NULL: nothing); with
   hint->job the entry belongs to that job until fast_forget, and a link
   that starts on the window rung takes one of the WIN_MAX places for a
   window now. size is the file size already known (0: unknown; a
   different answer fails the probe).

   Returns how the relay will serve the link as things are: FAST_MODE_WINDOW
   only when a window is reserved for it, FAST_MODE_PLAIN, or FAST_MODE_NONE
   with err when it cannot (private address, no usable TLS, no ranges, the
   link has left the fast rungs, ...). A probe that fails never disturbs a
   link that is being served. */
int fast_probe(const char *url, const fast_hint_t *hint, uint64_t size,
               fast_info_t *info, char *err, size_t errsz);

typedef struct fast_req fast_req_t;

enum {
  FAST_NO,        /* use the legacy relay for this request */
  FAST_OK,        /* *status is 200, 206 or 416; first/last/info are set */
  FAST_REDIRECT,  /* answer 302 to the link itself (hand-back) */
  FAST_FAIL,      /* answer with an error, by no other way: the server has
                     another file than the one this download began with
                     (info->why) */
};

/* For the relay. range is the request's Range value or "". hint is what
   a job knows of the link (used when the link has to be looked at again;
   NULL: nothing). With FAST_OK, *req is NULL for HEAD and 416; otherwise
   send the head and call fast_send, then fast_end. *mode says what serves
   the request: FAST_MODE_WINDOW, FAST_MODE_PLAIN, FAST_MODE_NONE (not the
   fast relay) or FAST_MODE_SAME. */
int fast_begin(const char *url, const char *range, int head_only,
               const fast_hint_t *hint, fast_req_t **req, int *status,
               uint64_t *first, uint64_t *last, fast_info_t *info,
               int *mode);

/* Sends the body to fd. Returns the bytes sent; *complete is 0 when the
   response had to end short (the installer then asks for the rest from
   the first missing byte: measured). progress is called now and then with
   the bytes sent so far. */
uint64_t fast_send(fast_req_t *req, int fd,
                   void (*progress)(void *arg, uint64_t sent), void *arg,
                   int *complete);
void fast_end(fast_req_t *req);

/* How a request was served, for the log: "window", "plain", "memory". */
const char *fast_req_kind(const fast_req_t *req);

/* The first n bytes of the file, when the probe has them in memory. Returns
   n, or 0. */
size_t fast_start(const char *url, void *buf, size_t n);

/* The job for this link ended or was cancelled: its window, its small
   ranges and what is known about it go now. */
void fast_forget(const char *url);

/* At quit: ends every window; returns when their threads are gone (or
   after two seconds). */
void fast_stop_all(void);

/* {"windows":n,"workers":n,"connections":n,"mapped":bytes,
   "reserved":bytes,"links":[...]}; never a link's address, only its
   host. */
void fast_stats_json(sbuf_t *sb);


/* ---- the Range parser (fast_parse.c; no sockets, fuzzed) ---------------- */

enum {
  FAST_RANGE_NONE,   /* no Range: the whole file, first = 0, last = total-1 */
  FAST_RANGE_OK,     /* one range inside the file */
  FAST_RANGE_UNSAT,  /* one range, none of it inside the file: 416 */
  FAST_RANGE_OTHER,  /* several ranges or not understood: not for the fast
                        relay */
};
int fast_range_parse(const char *value, uint64_t total, uint64_t *first,
                     uint64_t *last);


/* ---- the transport seam (tests replace it) ------------------------------ */

typedef struct fast_src {
  /* A connection object; no network yet. */
  void *(*create)(int connect_ms, int io_ms, int max_redirects);
  /* Connects (and does the TLS handshake). 0 or HTTP_E_*. */
  int (*connect)(void *c, const char *url, char *err, size_t errsz);
  /* Sends GET with that Range value (or NULL) and reads the head. */
  int (*request)(void *c, const char *url, const char *range,
                 http_answer_t *a, char *err, size_t errsz);
  long (*read)(void *c, void *buf, size_t n);
  void (*abort)(void *c);    /* from any thread */
  void (*close)(void *c);
} fast_src_t;

/* Tests only: another transport (NULL: http.c again), and a link put into
   the table without a probe. */
void fast_test_source(const fast_src_t *src);
int fast_test_link(const char *url, uint64_t total, int conns, int mode);
/* Tests only: the most handshakes that ran at once so far. */
int fast_test_gate_peak(void);

#endif
