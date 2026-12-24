/* A threaded test of src/fast.c: the window's workers, readers, janitor
   and gate against a scripted server, stopped in every state. Meant to
   run under ThreadSanitizer and AddressSanitizer (make sanitize).

   Each round serves a file through a window to two lanes, as the console's
   installer reads it, over a transport that connects slowly, drops,
   stalls and refuses at random. At a random moment the round ends in one
   of several ways (the job is forgotten, the client closes, the client
   stops reading and then closes, blep stops). Afterwards every thread
   must be gone, every connection closed and every buffer unmapped, and
   every byte the lanes received must have been the file's byte at its
   offset.

       build/host/test_fast_threads [rounds [seed]]

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/socket.h>

#include "fast.h"
#include "util.h"
#include "window.h"

#define MiB     (1024u * 1024u)
#define REQUEST (16 * MiB)             /* the lanes' request size */
#define TOTAL   (64ULL * REQUEST)
#define LANES   2

static int g_failed;

#define CHECK(cond) \
  do { \
    if(!(cond)) { \
      g_failed++; \
      printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
  } while(0)

/* A generator per thread, seeded from the round, so a run can be
   repeated. */
static uint32_t
rnd(uint64_t *state, uint32_t n) {
  *state = *state * 6364136223846793005ULL + 1442695040888963407ULL;
  return (uint32_t)(*state >> 33) % n;
}

/* The file: every 8-byte word holds its own offset. */
static uint8_t
file_byte(uint64_t pos) {
  return (uint8_t)((pos & ~7ULL) >> (8 * (pos & 7)));
}


/* ---- the scripted transport --------------------------------------------- */

static struct {
  int connect_us;      /* a connect takes up to this long */
  int fail_connect;    /* one in n fails (0: never) */
  int refuse;          /* one in n requests is answered 503 */
  int drop;            /* one in n reads ends the connection */
  int stall;           /* one in n reads hangs until aborted */
  int read_us;         /* a read takes up to this long */
  /* which file the server has */
  char etag[32];       /* its ETag; "": it sends none */
  uint8_t version;     /* every byte is XORed with this */
  uint64_t total;      /* 0: TOTAL */
} g_script;

static atomic_int g_open, g_connecting, g_connecting_peak, g_made;
static atomic_ullong g_seed;

typedef struct fake {
  atomic_int aborted;
  int stall_us;                  /* how long a stalled read hangs */
  uint64_t pos, last;
  uint64_t rng;
  uint8_t version;               /* of the file, when it answered */
} fake_t;

static void *
fake_create(int connect_ms, int io_ms, int max_redirects) {
  fake_t *f = calloc(1, sizeof(*f));

  (void)connect_ms;
  (void)max_redirects;
  if(f) {
    /* A block's connection hangs until the window shuts it down; a plain
       one, which nobody watches, until its own short timeout. */
    f->stall_us = io_ms == WIN_STALL_MS ? 20 * 1000 * 1000 : 100 * 1000;
    f->rng = atomic_fetch_add(&g_seed, 0x9E3779B97F4A7C15ULL);
    atomic_fetch_add(&g_open, 1);
    atomic_fetch_add(&g_made, 1);
  }
  return f;
}

/* Sleeps up to us microseconds, but not past an abort. */
static int
fake_wait(fake_t *f, int us) {
  while(us > 0 && !atomic_load(&f->aborted)) {
    usleep(us > 500 ? 500 : (useconds_t)us);
    us -= 500;
  }
  return atomic_load(&f->aborted);
}

static int
fake_connect(void *c, const char *url, char *err, size_t errsz) {
  fake_t *f = c;
  int now = atomic_fetch_add(&g_connecting, 1) + 1, peak;
  int rc = 0;

  (void)url;
  peak = atomic_load(&g_connecting_peak);
  while(now > peak &&
        !atomic_compare_exchange_weak(&g_connecting_peak, &peak, now)) {
  }
  if(fake_wait(f, g_script.connect_us ? (int)rnd(&f->rng, (uint32_t)g_script.connect_us) : 0)) {
    snprintf(err, errsz, "stopped");
    rc = HTTP_E_IO;
  } else if(g_script.fail_connect &&
            !rnd(&f->rng, (uint32_t)g_script.fail_connect)) {
    snprintf(err, errsz, "cannot connect");
    rc = HTTP_E_CONNECT;
  }
  atomic_fetch_sub(&g_connecting, 1);
  return rc;
}

static int
fake_request(void *c, const char *url, const char *range, http_answer_t *a,
             char *err, size_t errsz) {
  fake_t *f = c;
  unsigned long long first = 0, last = TOTAL - 1;

  (void)url;
  memset(a, 0, sizeof(*a));
  if(atomic_load(&f->aborted)) {
    snprintf(err, errsz, "stopped");
    return HTTP_E_IO;
  }
  if(range && sscanf(range, "bytes=%llu-%llu", &first, &last) != 2) {
    snprintf(err, errsz, "bad range");
    return HTTP_E_URL;
  }
  if(g_script.refuse && !rnd(&f->rng, (uint32_t)g_script.refuse)) {
    a->status = 503;
    return 0;
  }
  f->pos = first;
  f->last = last;
  f->version = g_script.version;
  a->status = range ? 206 : 200;
  a->has_range = range != NULL;
  a->first = first;
  a->last = last;
  a->has_total = 1;
  a->total = g_script.total ? g_script.total : TOTAL;
  snprintf(a->etag, sizeof(a->etag), "%s", g_script.etag);
  a->length = a->body_length = (int64_t)(last - first + 1);
  return 0;
}

static long
fake_read(void *c, void *buf, size_t n) {
  fake_t *f = c;
  uint8_t *out = buf;
  size_t i;

  if(f->pos > f->last) {
    return 0;
  }
  if(g_script.stall && !rnd(&f->rng, (uint32_t)g_script.stall)) {
    fake_wait(f, f->stall_us);   /* silent */
    return HTTP_E_IO;
  }
  if(fake_wait(f, g_script.read_us ? (int)rnd(&f->rng, (uint32_t)g_script.read_us) : 0) ||
     (g_script.drop && !rnd(&f->rng, (uint32_t)g_script.drop))) {
    return HTTP_E_IO;
  }
  if(n > 64 * 1024) {
    n = 64 * 1024;
  }
  if(n > f->last - f->pos + 1) {
    n = (size_t)(f->last - f->pos + 1);
  }
  for(i = 0; i < n && ((f->pos + i) & 7); i++) {
    out[i] = file_byte(f->pos + i);
  }
  for(; i + 8 <= n; i += 8) {
    uint64_t word = f->pos + i;   /* little endian, as file_byte reads it */

    memcpy(out + i, &word, 8);
  }
  for(; i < n; i++) {
    out[i] = file_byte(f->pos + i);
  }
  for(i = 0; f->version && i < n; i++) {
    out[i] ^= f->version;
  }
  f->pos += n;
  return (long)n;
}

static void
fake_abort(void *c) {
  atomic_store(&((fake_t *)c)->aborted, 1);
}

static void
fake_close(void *c) {
  atomic_fetch_sub(&g_open, 1);
  free(c);
}

static const fast_src_t g_fake = {
  fake_create, fake_connect, fake_request, fake_read, fake_abort, fake_close,
};


/* ---- one lane: the relay's side and the installer's side ---------------- */

typedef struct link_state {
  char url[64];
  pthread_mutex_t lock;
  uint64_t next;                 /* the next request of the grid */
  int in_order;                  /* a request enters the window before the
                                    next one is taken */
} link_state_t;

typedef struct lane {
  link_state_t *link;
  int relay_fd, client_fd;
  atomic_int stop;               /* the round is over: ask for nothing more */
  atomic_int hold;               /* the installer does not read */
  uint64_t delivered;
  uint64_t rng;
  int bad;                       /* a byte was not the file's */
  pthread_t relay_tid, client_tid;
} lane_t;

/* The relay's connection thread: answers the lane's requests one after
   another, as serve_relay does. */
static void *
relay_main(void *arg) {
  lane_t *l = arg;
  uint64_t first = 0, last = 0;
  int rest = 0;

  while(!atomic_load(&l->stop)) {
    fast_req_t *req = NULL;
    uint64_t a = 0, b = 0, sent;
    fast_info_t info;
    char range[64];
    int status = 0, mode = 0, complete = 0, held = 0, rc;

    if(!rest) {
      pthread_mutex_lock(&l->link->lock);
      first = l->link->next;
      l->link->next += REQUEST;
      if(!(held=l->link->in_order)) {
        pthread_mutex_unlock(&l->link->lock);
      }
      last = first + REQUEST - 1;
      if(last >= TOTAL) {
        if(held) {
          pthread_mutex_unlock(&l->link->lock);
        }
        break;
      }
    }
    snprintf(range, sizeof(range), "bytes=%llu-%llu",
             (unsigned long long)first, (unsigned long long)last);
    rc = fast_begin(l->link->url, range, 0, NULL, &req, &status, &a, &b,
                    &info, &mode);
    if(held) {
      pthread_mutex_unlock(&l->link->lock);
    }
    if(rc != FAST_OK || !req) {
      break;   /* forgotten, handed back or failed: the round ends */
    }
    CHECK(status == 206 && a == first && b == last);
    sent = fast_send(req, l->relay_fd, NULL, NULL, &complete);
    fast_end(req);
    CHECK(sent <= last - first + 1);
    CHECK(!complete || sent == last - first + 1);
    /* The installer asks for the rest from the first missing byte. */
    first += sent;
    rest = !complete;
    if(rest && first > last) {
      rest = 0;
    }
  }
  /* The connection ends: the lane reads what is left and sees the end. */
  close(l->relay_fd);
  return NULL;
}

/* The installer's side: reads and checks every word against the offset
   it holds. Requests start on multiples of REQUEST, so a jump is only
   allowed there. */
static void *
client_main(void *arg) {
  lane_t *l = arg;
  static _Thread_local uint8_t buf[256 * 1024];
  uint64_t expect = 0, word = 0;
  int started = 0, have = 0;

  for(;;) {
    ssize_t n, i;

    while(atomic_load(&l->hold)) {
      usleep(1000);
    }
    n = recv(l->client_fd, buf, sizeof(buf), 0);
    if(n < 0 && errno == EINTR) {
      continue;
    }
    if(n <= 0) {
      break;
    }
    for(i = 0; i < n; i++) {
      if(!have && i + 8 <= n) {
        memcpy(&word, buf + i, 8);   /* a whole word at once */
        i += 7;
        have = 8;
      } else {
        word |= (uint64_t)buf[i] << (8 * have);
        if(++have < 8) {
          continue;
        }
      }
      if(!started || (expect % REQUEST == 0 && word != expect)) {
        CHECK(word % REQUEST == 0);   /* a new request */
        expect = word;
        started = 1;
      }
      if(word != expect && !l->bad) {
        l->bad = 1;
        printf("lane: word %llu where %llu belongs\n",
               (unsigned long long)word, (unsigned long long)expect);
      }
      expect += 8;
      l->delivered += 8;
      word = 0;
      have = 0;
    }
    if(rnd(&l->rng, 8) == 0) {
      usleep(rnd(&l->rng, 300));   /* a busy disk */
    }
  }
  return NULL;
}


/* ---- rounds ------------------------------------------------------------- */

static int
stat_number(const char *json, const char *key) {
  long v = -1;

  json_get_int(json, key, &v);
  return (int)v;
}

/* Waits until the fast relay holds nothing at all. */
static void
wait_empty(const char *what) {
  char json[8192];
  sbuf_t sb;
  int i;

  for(i = 0; i < 2000; i++) {
    sb_init(&sb, json, sizeof(json));
    fast_stats_json(&sb);
    if(stat_number(json, "windows") == 0 && atomic_load(&g_open) == 0) {
      CHECK(stat_number(json, "mapped") == 0);
      CHECK(stat_number(json, "workers") == 0);
      CHECK(stat_number(json, "plain") == 0);
      return;
    }
    usleep(5000);
  }
  g_failed++;
  printf("FAIL after %s: still held after 10 s: %s, %d connections open\n",
         what, json, atomic_load(&g_open));
}

enum { END_FORGET, END_CLIENT_CLOSES, END_BLOCKED_SEND, END_STOP_ALL,
       END_COUNT };

static uint64_t g_bytes;

static void
run_round(uint64_t seed) {
  static const char *const ends[] = { "forget", "client closes",
                                      "blocked send", "stop all" };
  link_state_t link[2];
  lane_t lane[2 * LANES];
  uint64_t rng = seed;
  int links = rnd(&rng, 4) == 0 ? 2 : 1, how = (int)rnd(&rng, END_COUNT);
  int i, n = links * LANES;
  int ms = rnd(&rng, 10) == 0 ? 200 + (int)rnd(&rng, 250) : (int)rnd(&rng, 40);

  memset(&g_script, 0, sizeof(g_script));
  g_script.connect_us = (int)rnd(&rng, 4) ? (int)rnd(&rng, 3000) : 30000;
  g_script.fail_connect = rnd(&rng, 3) ? 0 : 2 + (int)rnd(&rng, 20);
  g_script.refuse = rnd(&rng, 6) ? 0 : 5 + (int)rnd(&rng, 40);
  g_script.drop = rnd(&rng, 3) ? 0 : 20 + (int)rnd(&rng, 400);
  g_script.stall = rnd(&rng, 4) ? 0 : 50 + (int)rnd(&rng, 2000);
  g_script.read_us = rnd(&rng, 2) ? 0 : (int)rnd(&rng, 400);
  atomic_store(&g_seed, seed * 977);

  for(i = 0; i < links; i++) {
    snprintf(link[i].url, sizeof(link[i].url), "http://test/%llu/%d",
             (unsigned long long)seed, i);
    pthread_mutex_init(&link[i].lock, NULL);
    link[i].next = (uint64_t)rnd(&rng, 8) * REQUEST;
    link[i].in_order = 0;
    CHECK(!fast_test_link(link[i].url, TOTAL, 13, FAST_MODE_WINDOW));
  }
  memset(lane, 0, sizeof(lane));
  for(i = 0; i < n; i++) {
    int fds[2], on = 1;

    if(socketpair(AF_UNIX, SOCK_STREAM, 0, fds)) {
      perror("socketpair");
      exit(2);
    }
#ifdef SO_NOSIGPIPE
    setsockopt(fds[0], SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#else
    (void)on;
#endif
    lane[i].link = &link[i / LANES];
    lane[i].relay_fd = fds[0];
    lane[i].client_fd = fds[1];
    lane[i].rng = seed + (uint64_t)i;
    pthread_create(&lane[i].client_tid, NULL, client_main, &lane[i]);
    pthread_create(&lane[i].relay_tid, NULL, relay_main, &lane[i]);
  }

  usleep((useconds_t)ms * 1000);

  /* The end, in one of four ways, whatever the workers are doing. */
  for(i = 0; i < n; i++) {
    atomic_store(&lane[i].stop, 1);
  }
  switch(how) {
  case END_FORGET:
    for(i = 0; i < links; i++) {
      fast_forget(link[i].url);
    }
    break;
  case END_CLIENT_CLOSES:
    /* The relay sees the installer's side closed while it waits for
       bytes. (The lane goes on reading what is under way: a send that
       hangs on a socket pair is not woken by the other end's shutdown,
       as it would be by a TCP reset.) */
    for(i = 0; i < n; i++) {
      shutdown(lane[i].client_fd, SHUT_WR);
    }
    break;
  case END_BLOCKED_SEND:
    /* The installer stops reading; the job is forgotten while the
       relay's sends hang; then the installer closes. */
    for(i = 0; i < n; i++) {
      atomic_store(&lane[i].hold, 1);
    }
    usleep(2000 + rnd(&rng, 15000));
    for(i = 0; i < links; i++) {
      fast_forget(link[i].url);
    }
    usleep(rnd(&rng, 3000));
    for(i = 0; i < n; i++) {
      shutdown(lane[i].client_fd, SHUT_WR);
      atomic_store(&lane[i].hold, 0);
    }
    break;
  case END_STOP_ALL:
    fast_stop_all();
    break;
  }
  for(i = 0; i < n; i++) {
    pthread_join(lane[i].relay_tid, NULL);
  }
  for(i = 0; i < n; i++) {
    pthread_join(lane[i].client_tid, NULL);   /* it read to the end */
    close(lane[i].client_fd);
    CHECK(!lane[i].bad);
    g_bytes += lane[i].delivered;
  }
  /* Whatever is left of the links goes; then nothing may be held. */
  for(i = 0; i < links; i++) {
    fast_forget(link[i].url);
    pthread_mutex_destroy(&link[i].lock);
  }
  wait_empty(ends[how]);
  /* The gate never let more connects in at once than it may. */
  CHECK(atomic_load(&g_connecting_peak) <= WIN_HS_MAX);
  CHECK(fast_test_gate_peak() <= WIN_HS_MAX);
}

/* A whole file through the window with a clean transport: every byte, in
   order, on both lanes, and then the window ends by itself. */
static void
run_whole(void) {
  link_state_t link;
  lane_t lane[LANES];
  uint64_t total = 0;
  int i;

  memset(&g_script, 0, sizeof(g_script));
  g_script.connect_us = 200;
  atomic_store(&g_made, 0);
  snprintf(link.url, sizeof(link.url), "http://test/whole");
  pthread_mutex_init(&link.lock, NULL);
  link.next = 0;
  link.in_order = 1;   /* else blocks are rightly fetched twice now and then */
  CHECK(!fast_test_link(link.url, TOTAL, 13, FAST_MODE_WINDOW));
  memset(lane, 0, sizeof(lane));
  for(i = 0; i < LANES; i++) {
    int fds[2];

    if(socketpair(AF_UNIX, SOCK_STREAM, 0, fds)) {
      perror("socketpair");
      exit(2);
    }
    lane[i].link = &link;
    lane[i].relay_fd = fds[0];
    lane[i].client_fd = fds[1];
    lane[i].rng = (uint64_t)i;
    pthread_create(&lane[i].client_tid, NULL, client_main, &lane[i]);
    pthread_create(&lane[i].relay_tid, NULL, relay_main, &lane[i]);
  }
  for(i = 0; i < LANES; i++) {
    pthread_join(lane[i].relay_tid, NULL);
    pthread_join(lane[i].client_tid, NULL);
    close(lane[i].client_fd);
    CHECK(!lane[i].bad);
    total += lane[i].delivered;
  }
  CHECK(total == TOTAL);
  CHECK(atomic_load(&g_made) == (int)(TOTAL / (REQUEST / WIN_PARTS)));
  fast_forget(link.url);
  pthread_mutex_destroy(&link.lock);
  wait_empty("the whole file");
  CHECK(fast_test_gate_peak() <= WIN_HS_MAX);
}

/* ---- single requests, one step at a time -------------------------------- */

/* Sends a request's body into a socket pair and reads it back. Returns
   the bytes; *kind says what served it. */
static size_t
serve(fast_req_t *req, uint8_t *out, size_t cap, const char **kind) {
  int fds[2], complete = 0;
  size_t got = 0;
  uint64_t sent;
  ssize_t n;

  if(socketpair(AF_UNIX, SOCK_STREAM, 0, fds)) {
    perror("socketpair");
    exit(2);
  }
  *kind = fast_req_kind(req);
  sent = fast_send(req, fds[0], NULL, NULL, &complete);
  fast_end(req);
  close(fds[0]);
  while(got < cap && (n=recv(fds[1], out + got, cap - got, 0)) > 0) {
    got += (size_t)n;
  }
  close(fds[1]);
  CHECK(sent == got);
  return complete ? got : 0;
}

static int
begin(const char *url, const char *range, const fast_hint_t *hint,
      fast_req_t **req, fast_info_t *info) {
  uint64_t first = 0, last = 0;
  int status = 0, mode = 0;

  return fast_begin(url, range, 0, hint, req, &status, &first, &last, info,
                    &mode);
}

static int
all_bytes(const uint8_t *buf, size_t n, uint64_t pos, uint8_t version) {
  size_t i;

  for(i = 0; i < n; i++) {
    if(buf[i] != (uint8_t)(file_byte(pos + i) ^ version)) {
      return 0;
    }
  }
  return 1;
}

/* What the link table must hold on to, whatever probes and requests come
   in between: the review of 0.7.0. */
static void
run_identity(void) {
  const char *a = "http://test/identity/a", *b = "http://test/identity/b";
  fast_hint_t job = { 0, 0, 1 };
  fast_req_t *req = NULL, *old = NULL;
  fast_info_t info;
  uint8_t buf[256];
  const char *kind;
  char err[160];

  memset(&g_script, 0, sizeof(g_script));
  snprintf(g_script.etag, sizeof(g_script.etag), "\"one\"");

  /* A probe that fails leaves a link that is known alone. */
  CHECK(fast_probe(a, NULL, 0, NULL, err, sizeof(err)) != FAST_MODE_NONE);
  g_script.fail_connect = 1;
  CHECK(fast_probe(a, NULL, 0, NULL, err, sizeof(err)) == FAST_MODE_NONE);
  g_script.fail_connect = 0;
  CHECK(begin(a, "bytes=0-99", NULL, &req, &info) == FAST_OK);
  if(req) {
    CHECK(serve(req, buf, sizeof(buf), &kind) == 100);
    CHECK(!strcmp(kind, "memory") && all_bytes(buf, 100, 0, 0));
  }

  /* A request is under way; the link is then looked at anew for a job and
     is another file of the same size. What the old request read does not
     go into the new entry's memory. */
  CHECK(begin(a, "bytes=200000-200099", NULL, &old, &info) == FAST_OK);
  snprintf(g_script.etag, sizeof(g_script.etag), "\"two\"");
  g_script.version = 0x55;
  CHECK(fast_probe(a, &job, 0, NULL, err, sizeof(err)) != FAST_MODE_NONE);
  if(old) {
    CHECK(serve(old, buf, sizeof(buf), &kind) == 100);
    CHECK(all_bytes(buf, 100, 200000, 0));      /* the file it began with */
  }
  CHECK(begin(a, "bytes=200000-200099", &job, &req, &info) == FAST_OK);
  if(req) {
    CHECK(serve(req, buf, sizeof(buf), &kind) == 100);
    CHECK(!strcmp(kind, "plain"));
    CHECK(all_bytes(buf, 100, 200000, 0x55));   /* the file there is now */
  }
  fast_forget(a);

  /* A validator the probe saw is gone from a later answer: the file has
     changed. Every request fails from then on, until the job ends. */
  memset(&g_script, 0, sizeof(g_script));
  snprintf(g_script.etag, sizeof(g_script.etag), "\"one\"");
  CHECK(fast_probe(b, &job, 0, NULL, err, sizeof(err)) != FAST_MODE_NONE);
  g_script.etag[0] = 0;
  g_script.version = 0x33;
  memset(&info, 0, sizeof(info));
  CHECK(begin(b, "bytes=300000-300099", &job, &req, &info) == FAST_FAIL);
  CHECK(info.why[0] != 0);
  snprintf(g_script.etag, sizeof(g_script.etag), "\"one\"");
  CHECK(begin(b, "bytes=300000-300099", &job, &req, &info) == FAST_FAIL);
  CHECK(begin(b, "bytes=0-99", &job, &req, &info) == FAST_FAIL);
  /* ... and a probe in between changes nothing about that. */
  CHECK(fast_probe(b, NULL, 0, NULL, err, sizeof(err)) == FAST_MODE_NONE);
  CHECK(begin(b, "bytes=0-99", &job, &req, &info) == FAST_FAIL);
  fast_forget(b);
  g_script.version = 0;
  CHECK(fast_probe(b, &job, 0, NULL, err, sizeof(err)) != FAST_MODE_NONE);
  CHECK(begin(b, "bytes=300000-300099", &job, &req, &info) == FAST_OK);
  if(req) {
    CHECK(serve(req, buf, sizeof(buf), &kind) == 100);
  }
  fast_forget(b);

  /* A link that has to be looked at again by a relay request (its entry
     was forgotten) keeps what its job says: one sent with route relay is
     never handed back, one that would have gone direct is. */
  {
    const char *c = "http://test/identity/c", *d = "http://test/identity/d";
    fast_hint_t relay = { 13, 0, 1 }, direct = { 13, 1, 1 };

    CHECK(begin(c, "bytes=0-99", &relay, &req, &info) == FAST_OK);
    if(req) {
      CHECK(serve(req, buf, sizeof(buf), &kind) == 100);
    }
    CHECK(begin(d, "bytes=0-99", &direct, &req, &info) == FAST_OK);
    if(req) {
      CHECK(serve(req, buf, sizeof(buf), &kind) == 100);
    }
    g_script.fail_connect = 1;   /* the server is gone: plain fails */
    CHECK(begin(c, "bytes=400000-400099", &relay, &req, &info) == FAST_NO);
    CHECK(begin(d, "bytes=400000-400099", &direct, &req, &info) ==
          FAST_REDIRECT);
    g_script.fail_connect = 0;
    fast_forget(c);
    fast_forget(d);
  }

  /* A size no package has is not taken. */
  g_script.total = 1ULL << 43;
  CHECK(fast_probe(b, NULL, 0, NULL, err, sizeof(err)) == FAST_MODE_NONE);
  g_script.total = UINT64_MAX;
  CHECK(fast_probe(a, NULL, 0, NULL, err, sizeof(err)) == FAST_MODE_NONE);
  memset(&g_script, 0, sizeof(g_script));
  fast_stop_all();
  wait_empty("identity");
}

int
main(int argc, char **argv) {
  int rounds = argc > 1 ? atoi(argv[1]) : 1000;
  uint64_t seed = argc > 2 ? strtoull(argv[2], NULL, 10) : 1;
  int64_t start = now_ms();
  int i;

  signal(SIGPIPE, SIG_IGN);
  setenv("BLEP_LOG_QUIET", "1", 1);
  fast_test_source(&g_fake);
  run_identity();
  run_whole();
  for(i = 0; i < rounds && !g_failed; i++) {
    run_round(seed + (uint64_t)i);
  }
  printf("test_fast_threads: %d rounds from seed %llu in %.1f s, %d "
         "connections, %llu MiB delivered, %d failed\n", i,
         (unsigned long long)seed, (double)(now_ms() - start) / 1000.0,
         atomic_load(&g_made), (unsigned long long)(g_bytes >> 20), g_failed);
  return g_failed ? 1 : 0;
}
