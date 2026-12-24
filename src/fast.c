/* blep - fast: see fast.h. The threads, connections and buffers around
   window.c, the table of links, plain requests and the fallback ladder.

   Locks: g_lock guards the link table, the list of windows, the plain
   connections' count and every fwin's refs; each window has its own lock
   for its win_t, its connection pointers and its threads' states. Order:
   g_lock, then a window's lock. The gate has a lock of its own that is
   never held together with another. No lock is held across a connect, a
   handshake, a read from a server or a send to the installer (but
   g_refresh_lock, which only lets one thread at a time follow a link's
   redirect again).

   Identity: every entry of the link table has a generation number that
   changes whenever the entry is filled anew. Whatever is prepared with
   the lock held and used after it was let go (a request, a block, a new
   redirect target) carries that number and touches the entry again only
   when it still has it. A link whose server sent another file than the
   one the probe saw is "changed": its download is over, and neither a
   redirect nor the legacy relay may finish it with bytes of the other
   file.

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/types.h>

#include "fast.h"
#include "http.h"
#include "journal.h"
#include "platform.h"
#include "tls.h"
#include "util.h"
#include "window.h"

#define LINK_URL_MAX     2048
#define WINS_MAX         8        /* live ones (WIN_MAX) and ones ending */
#define STACK_SIZE       (512 * 1024)
#define SEND_CHUNK       (256 * 1024)
#define FEED_MIN         (64 * 1024)   /* bytes read before a block's
                                          progress is published */
#define TICK_MS          250
#define LOG_EVERY_MS     10000
#define WIN_CONNECT_MS   5000     /* connect + TLS for a block */
#define PLAIN_CONNECT_MS 15000
#define PLAIN_IO_MS      20000
#define PLAIN_TRIES      3
#define BUSY_MS          12000    /* a server that answers "busy" (429, 503)
                                     is asked again for so long */
#define BUSY_PAUSE_MS    400
#define PLAIN_WAIT_HB_MS 5000     /* for a plain connection, when the link
                                     can be handed back instead */
#define BODY_FAILS_MAX   3        /* plain responses in a row the server cut */
#define REDIRECTS_MAX    5
#define NEGATIVE_MS      60000    /* a link whose probe failed is asked
                                     again after this */
#define REFRESH_MS       30000    /* three new redirect targets within this:
                                     the link has expired */
#define BANS_MAX         4

#ifdef MSG_NOSIGNAL
#define SEND_FLAGS MSG_NOSIGNAL
#else
#define SEND_FLAGS 0
#endif

#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS MAP_ANON
#endif

enum { M_LEGACY, M_PLAIN, M_WINDOW, M_HANDBACK,
       M_CHANGED };   /* the server sent another file: an error for every
                         request until the entry goes */

/* Why a link moves down the ladder; the first ones are WIN_R_*. */
enum { D_SLOW = 100, D_PLAIN_FAILED,
       D_LOCAL };   /* blep's own shortage: the link stays where it is */

typedef struct cached {
  uint64_t first;
  uint32_t len;
  uint8_t *data;
  int64_t used_at;
} cached_t;

typedef struct fwin fwin_t;

typedef struct flink {
  int used;
  uint32_t gen;                 /* which filling of this entry: see above */
  char url[LINK_URL_MAX + 1];
  char target[HTTP_URL_MAX];    /* what answers: url, or where it redirects */
  char host[256];               /* of the target, for the log and bans */
  uint64_t total;
  char etag[128];
  char last_modified[64];
  int conns;
  int redirected;
  int can_hand_back;            /* the installer can fetch url itself, and
                                   nobody asked for the relay */
  int job;                      /* a job that is not over owns the entry:
                                   it is never given to another link */
  int right;                    /* holds one of the WIN_MAX places for a
                                   window */
  int top;                      /* the rung it starts on: M_* */
  int mode;
  int64_t mode_until;           /* back to top then; 0: stays */
  char changed[96];             /* M_CHANGED: what was seen */
  int64_t negative_until;       /* != 0: the probe failed; not before */
  int64_t used_at;
  int64_t plain_bad_until;      /* plain requests beside its window failed */
  int body_fails;               /* plain responses in a row the server cut */
  uint64_t guard_bytes;         /* the plain rate guard: bytes, and the */
  int64_t guard_ms;             /* time spent waiting for the server */
  int64_t refresh_at[3];
  uint64_t plain_bytes, window_bytes;
  cached_t cache[FAST_CACHE_RANGES];
  fwin_t *win;
} flink_t;

enum { T_NONE, T_RUNNING, T_EXITED };

struct fwin {
  pthread_mutex_t lock;
  pthread_cond_t data;          /* requests wait for bytes */
  pthread_cond_t work;          /* workers wait for something to do */
  win_t w;
  int id;
  uint32_t gen;                 /* of its link's entry */
  char url[LINK_URL_MAX + 1];
  char target[HTTP_URL_MAX];
  char host[256];
  char etag[128];
  char last_modified[64];
  int redirected;
  void *conn[WIN_SLOTS_MAX];    /* the connection a slot's worker uses right
                                   now (for its block, or to follow the
                                   link's redirect again), for an abort */
  struct {
    pthread_t tid;
    int state;
  } thr[WIN_WORKERS_MAX];
  int refs;                     /* requests using it (g_lock) */
  int detached;                 /* no link points at it any more */
  int logged_state;             /* W_RUN or W_PARKED, as last logged */
  int64_t created_at, log_at;
  uint64_t log_bytes;
  uint64_t hs_ms, hs_count;     /* connect + TLS times */
};

typedef struct worker_arg {
  fwin_t *fw;
  int idx;
} worker_arg_t;

enum { Q_MEMORY, Q_WINDOW, Q_PLAIN };

struct fast_req {
  int kind;
  uint32_t gen;                 /* of the link's entry it was made from */
  char url[LINK_URL_MAX + 1];
  uint64_t first, last;
  uint8_t *mem;                 /* Q_MEMORY */
  fwin_t *fw;                   /* Q_WINDOW */
  int reader;
  void *conn;                   /* Q_PLAIN */
  uint8_t *buf;
  uint64_t total;               /* the file's size when it was opened */
  int has_plain;
  int complete;
};

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv;     /* plain connections; the janitor's exit */
static pthread_mutex_t g_gate_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_gate_cv;
static pthread_mutex_t g_refresh_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t g_once = PTHREAD_ONCE_INIT;

static flink_t g_links[FAST_LINKS_MAX];
static fwin_t *g_wins[WINS_MAX];
static int g_plain;             /* plain connections in use */
static int g_janitor;           /* the janitor thread runs */
static int g_next_id;
static uint32_t g_gen;          /* the last generation number given */
static int g_gate, g_gate_peak;
/* Bytes of block buffers mapped or about to be, over all windows, the
   ones that are ending included. Never above FAST_MEM_MAX: a buffer is
   reserved here before it is mapped. */
static atomic_ullong g_mapped;
static struct {
  char host[256];
  int64_t until;
} g_bans[BANS_MAX];

/* Switches for tests: on the desktop from the environment, on the console
   only when built with FAST_TEST_FAIL=... (see the Makefile). */
static struct {
  int all;              /* private addresses may take the fast relay */
  uint64_t min_size;    /* for a window */
  uint64_t guard;       /* the rate guard's floor, bytes/s */
  long fail_window;     /* MiB a link's windows deliver before every window
                           connection fails; -1: never */
  long fail_plain;      /* the same for plain connections */
  int no_hand_back;
} g_knob = { 0, FAST_MIN_SIZE, FAST_GUARD_FLOOR, -1, -1, 0 };


/* ---- small things ------------------------------------------------------- */

#if defined(BLEP_HOST) || defined(BLEP_FAST_TEST_FAIL)
static void
parse_fail(const char *spec) {
  while(spec && *spec) {
    size_t n = strcspn(spec, ",");
    const char *colon = memchr(spec, ':', n);
    long after = colon ? atol(colon + 1) : 0;

    if(!strncmp(spec, "window", 6)) {
      g_knob.fail_window = after;
    } else if(!strncmp(spec, "plain", 5)) {
      g_knob.fail_plain = after;
    } else if(!strncmp(spec, "handback", 8)) {
      g_knob.no_hand_back = 1;
    }
    spec += n;
    if(*spec == ',') {
      spec++;
    }
  }
}
#endif

static void
init_once(void) {
  pthread_condattr_t attr;

  pthread_condattr_init(&attr);
#ifndef __APPLE__
  /* The console's clock can jump when it syncs; waits must not. */
  pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
#endif
  pthread_cond_init(&g_cv, &attr);
  pthread_cond_init(&g_gate_cv, &attr);
  pthread_condattr_destroy(&attr);
#ifdef BLEP_HOST
  {
    const char *v;

    g_knob.all = getenv("BLEP_FAST_ALL") != NULL;
    if((v=getenv("BLEP_FAST_MIN_SIZE"))) {
      g_knob.min_size = strtoull(v, NULL, 10);
    }
    if((v=getenv("BLEP_TEST_FAST_GUARD"))) {
      g_knob.guard = strtoull(v, NULL, 10);
    }
    parse_fail(getenv("BLEP_TEST_FAST_FAIL"));
  }
#endif
#ifdef BLEP_FAST_TEST_FAIL
  parse_fail(BLEP_FAST_TEST_FAIL);
#endif
  if(g_knob.fail_window >= 0 || g_knob.fail_plain >= 0 ||
     g_knob.no_hand_back) {
    platform_log("fast: TEST SWITCHES ARE ON: window fails after %ld MiB, "
                 "plain after %ld MiB (-1: never), hand-back %s",
                 g_knob.fail_window, g_knob.fail_plain,
                 g_knob.no_hand_back ? "off" : "on");
  }
}

static void
cond_init(pthread_cond_t *cond) {
  pthread_condattr_t attr;

  pthread_condattr_init(&attr);
#ifndef __APPLE__
  pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
#endif
  pthread_cond_init(cond, &attr);
  pthread_condattr_destroy(&attr);
}

/* Waits on cond for at most ms, on a clock that does not jump. */
static void
cond_wait_ms(pthread_cond_t *cond, pthread_mutex_t *lock, int64_t ms) {
  struct timespec until;

  if(ms < 1) {
    ms = 1;
  }
#ifdef __APPLE__
  until.tv_sec = (time_t)(ms / 1000);
  until.tv_nsec = (long)(ms % 1000) * 1000000;
  pthread_cond_timedwait_relative_np(cond, lock, &until);
#else
  clock_gettime(CLOCK_MONOTONIC, &until);
  until.tv_sec += (time_t)(ms / 1000);
  until.tv_nsec += (long)(ms % 1000) * 1000000;
  if(until.tv_nsec >= 1000000000) {
    until.tv_sec++;
    until.tv_nsec -= 1000000000;
  }
  pthread_cond_timedwait(cond, lock, &until);
#endif
}

static int
send_all(int fd, const void *data, size_t len) {
  const char *p = data;

  while(len) {
    ssize_t n = send(fd, p, len, SEND_FLAGS);

    if(n < 0 && errno == EINTR) {
      continue;
    }
    if(n <= 0) {
      return -1;
    }
    p += n;
    len -= (size_t)n;
  }
  return 0;
}

/* 1 when the client closed its side: nothing to read, and no more to
   come. */
static int
client_gone(int fd) {
  char c;
  ssize_t n = recv(fd, &c, 1, MSG_PEEK | MSG_DONTWAIT);

  return n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK &&
                    errno != EINTR);
}

static const char *
mode_name(int mode) {
  switch(mode) {
  case M_WINDOW:   return "window";
  case M_PLAIN:    return "plain";
  case M_HANDBACK: return "hand-back";
  case M_CHANGED:  return "changed";
  }
  return "legacy";
}


/* ---- the transport: http.c ---------------------------------------------- */

static void *
src_create(int connect_ms, int io_ms, int max_redirects) {
  http_opts_t opts;

  memset(&opts, 0, sizeof(opts));
  opts.rcvbuf = FAST_RCVBUF;
  opts.connect_ms = connect_ms;
  opts.io_ms = io_ms;
  opts.max_redirects = max_redirects;
  return http_new(&opts);
}

static int
src_connect(void *c, const char *url, char *err, size_t errsz) {
  return http_connect(c, url, err, errsz);
}

static int
src_request(void *c, const char *url, const char *range, http_answer_t *a,
            char *err, size_t errsz) {
  return http_request(c, "GET", url, range, NULL, NULL, a, err, errsz);
}

static long
src_read(void *c, void *buf, size_t n) {
  return http_read(c, buf, n);
}

static void
src_abort(void *c) {
  http_abort(c);
}

static void
src_close(void *c) {
  http_close(c);
}

static const fast_src_t g_http_src = {
  src_create, src_connect, src_request, src_read, src_abort, src_close,
};
static const fast_src_t *g_src = &g_http_src;

void
fast_test_source(const fast_src_t *src) {
  g_src = src ? src : &g_http_src;
}

int
fast_test_gate_peak(void) {
  int peak;

  pthread_mutex_lock(&g_gate_lock);
  peak = g_gate_peak;
  pthread_mutex_unlock(&g_gate_lock);
  return peak;
}


/* ---- the handshake gate -------------------------------------------------

   Measured on the console: handshakes that run at the same time pile up
   (8 at once: 210 ms of CPU each and up to 1.4 s, against 9 to 18 ms with
   at most 2 or 3). So only WIN_HS_MAX connections may be connecting at
   once, over all windows and plain requests. */

static int stopped(fwin_t *fw, int slot);

/* 1 when the caller may connect; 0 when its block was given up while it
   waited (fw != NULL). */
static int
gate_enter(fwin_t *fw, int slot) {
  pthread_mutex_lock(&g_gate_lock);
  while(g_gate >= WIN_HS_MAX) {
    cond_wait_ms(&g_gate_cv, &g_gate_lock, 100);
    if(fw && g_gate >= WIN_HS_MAX) {
      int stop;

      pthread_mutex_unlock(&g_gate_lock);
      pthread_mutex_lock(&fw->lock);
      stop = stopped(fw, slot);
      pthread_mutex_unlock(&fw->lock);
      if(stop) {
        return 0;
      }
      pthread_mutex_lock(&g_gate_lock);
    }
  }
  g_gate++;
  if(g_gate > g_gate_peak) {
    g_gate_peak = g_gate;
  }
  pthread_mutex_unlock(&g_gate_lock);
  return 1;
}

static void
gate_leave(void) {
  pthread_mutex_lock(&g_gate_lock);
  g_gate--;
  pthread_cond_signal(&g_gate_cv);
  pthread_mutex_unlock(&g_gate_lock);
}


/* ---- addresses ---------------------------------------------------------- */

static int
v4_public(uint32_t a) {   /* host byte order */
  return !((a >> 24) == 0 || (a >> 24) == 10 || (a >> 24) == 127 ||
           (a >> 16) == 0xA9FE || (a >> 20) == 0xAC1 ||
           (a >> 16) == 0xC0A8 || (a >> 28) >= 0xE);
}

static int
addr_public(const struct sockaddr_storage *sa) {
  if(sa->ss_family == AF_INET) {
    return v4_public(ntohl(((const struct sockaddr_in *)sa)->sin_addr.s_addr));
  }
  if(sa->ss_family == AF_INET6) {
    const uint8_t *b = ((const struct sockaddr_in6 *)sa)->sin6_addr.s6_addr;
    static const uint8_t mapped[12] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                                        0xFF, 0xFF };
    static const uint8_t zero[15] = { 0 };

    if(!memcmp(b, mapped, 12)) {
      return v4_public((uint32_t)b[12] << 24 | (uint32_t)b[13] << 16 |
                       (uint32_t)b[14] << 8 | b[15]);
    }
    return !((!memcmp(b, zero, 15) && b[15] <= 1) ||   /* :: and ::1 */
             (b[0] == 0xFE && (b[1] & 0xC0) == 0x80) || /* link-local */
             (b[0] & 0xFE) == 0xFC);                     /* unique local */
  }
  return 0;
}

/* 1 when every address of the link's host is on the internet. A server on
   the user's own network is fast already and stays on today's path. */
static int
host_public(const char *url) {
  platform_addr_t addrs[4];
  http_url_t u;
  int i, n;

  if(g_knob.all || g_src != &g_http_src) {
    return 1;
  }
  if(http_url_split(url, &u) ||
     (n=platform_resolve(u.host, u.port, addrs, 4)) <= 0) {
    return 0;
  }
  for(i = 0; i < n; i++) {
    if(!addr_public(&addrs[i].sa)) {
      return 0;
    }
  }
  return 1;
}

static void
host_of(const char *url, char *out, size_t outsz) {
  http_url_t u;

  if(http_url_split(url, &u)) {
    snprintf(out, outsz, "?");
  } else {
    snprintf(out, outsz, "%s", u.host);
  }
}


/* ---- the link table (g_lock held) --------------------------------------- */

static flink_t *
link_find(const char *url) {
  int i;

  for(i = 0; i < FAST_LINKS_MAX; i++) {
    if(g_links[i].used && !strcmp(g_links[i].url, url)) {
      return &g_links[i];
    }
  }
  return NULL;
}

/* The entry a request, a block or a refresh was made from, if it is still
   that entry. */
static flink_t *
link_same(const char *url, uint32_t gen) {
  flink_t *l = link_find(url);

  return l && l->gen == gen && !l->negative_until ? l : NULL;
}

static void
cache_clear(flink_t *l) {
  int i;

  for(i = 0; i < FAST_CACHE_RANGES; i++) {
    free(l->cache[i].data);
    memset(&l->cache[i], 0, sizeof(l->cache[i]));
  }
}

static const cached_t *
cache_find(flink_t *l, uint64_t first, uint64_t last, int64_t now) {
  int i;

  for(i = 0; i < FAST_CACHE_RANGES; i++) {
    cached_t *c = &l->cache[i];

    if(c->data && first >= c->first && last < c->first + c->len) {
      c->used_at = now;
      return c;
    }
  }
  return NULL;
}

/* Keeps a copy of a short range; the one used longest ago makes room. */
static void
cache_store(flink_t *l, uint64_t first, const uint8_t *data, uint32_t len,
            int64_t now) {
  cached_t *c = NULL;
  uint8_t *copy;
  int i;

  if(!len || len > FAST_CACHE_BYTES || cache_find(l, first, first + len - 1,
                                                  now)) {
    return;
  }
  for(i = 0; i < FAST_CACHE_RANGES; i++) {
    if(!c || !l->cache[i].data ||
       (c->data && l->cache[i].used_at < c->used_at)) {
      c = &l->cache[i];
    }
    if(!c->data) {
      break;
    }
  }
  if(!(copy=malloc(len))) {
    return;
  }
  memcpy(copy, data, len);
  free(c->data);
  c->data = copy;
  c->first = first;
  c->len = len;
  c->used_at = now;
}

static void detach(fwin_t *fw, const char *why);

/* 1 when the entry may be given to another link: nothing uses it, no job
   that is not over owns it, and it carries no demotion that still counts
   (a link that moved down the ladder must not come back fresh because its
   entry was needed elsewhere). */
static int
link_idle(const flink_t *l, int64_t now) {
  if(l->win || l->job) {
    return 0;
  }
  return l->negative_until || (l->mode == l->top && !l->plain_bad_until) ||
         now - l->used_at > FAST_BAN_MS;
}

/* An entry for url, empty and with a new generation number: its own when
   it has one (the caller has decided that it is to be filled anew), else a
   free one, else the idle one unused for longest. NULL when there is
   none. */
static flink_t *
link_put(const char *url, int64_t now) {
  flink_t *l = link_find(url), *oldest = NULL;
  int i;

  if(strlen(url) > LINK_URL_MAX) {
    return NULL;
  }
  if(l && l->win) {
    fwin_t *fw = l->win;   /* detach takes it from the link */

    pthread_mutex_lock(&fw->lock);
    detach(fw, "the link is looked at anew");
    pthread_mutex_unlock(&fw->lock);
  }
  for(i = 0; i < FAST_LINKS_MAX && !l; i++) {
    if(!g_links[i].used) {
      l = &g_links[i];
    } else if(link_idle(&g_links[i], now) &&
              (!oldest || g_links[i].used_at < oldest->used_at)) {
      oldest = &g_links[i];
    }
  }
  if(!l && !(l=oldest)) {
    return NULL;
  }
  cache_clear(l);
  memset(l, 0, sizeof(*l));
  l->used = 1;
  l->gen = ++g_gen;
  l->used_at = now;
  snprintf(l->url, sizeof(l->url), "%s", url);
  return l;
}

/* How many of the WIN_MAX places for a window are taken. */
static int
rights_taken(void) {
  int i, n = 0;

  for(i = 0; i < FAST_LINKS_MAX; i++) {
    n += g_links[i].used && g_links[i].right;
  }
  return n;
}

/* Takes a place for a window for the link, if it has none and one is
   free. 1 when it has one. */
static int
right_take(flink_t *l) {
  if(!l->right && rights_taken() < WIN_MAX) {
    l->right = 1;
  }
  return l->right;
}

static int
host_banned(const char *host, int64_t now) {
  int i;

  for(i = 0; i < BANS_MAX; i++) {
    if(g_bans[i].until > now && !strcasecmp(g_bans[i].host, host)) {
      return 1;
    }
  }
  return 0;
}

static void
host_ban(const char *host, int64_t now) {
  int i, pick = 0;

  for(i = 0; i < BANS_MAX; i++) {
    if(!strcasecmp(g_bans[i].host, host)) {
      pick = i;
      break;
    }
    if(g_bans[i].until < g_bans[pick].until) {
      pick = i;
    }
  }
  snprintf(g_bans[pick].host, sizeof(g_bans[pick].host), "%s", host);
  g_bans[pick].until = now + FAST_BAN_MS;
}

/* The rung the link is on now. */
static int
link_mode(flink_t *l, int64_t now) {
  if(l->mode != l->top && l->mode != M_CHANGED && l->mode_until &&
     now >= l->mode_until) {
    l->mode = l->top;
    l->mode_until = 0;
    l->body_fails = 0;
    platform_log("fast: %s: %s again", l->host, mode_name(l->mode));
  }
  if(l->mode == M_WINDOW && host_banned(l->host, now)) {
    return M_PLAIN;
  }
  return l->mode;
}

/* One rung down. Never to something slower than the link had without
   blep: a link the installer can fetch itself is handed back to it. */
static void
demote(flink_t *l, int why, int64_t now) {
  int below_plain = l->can_hand_back ? M_HANDBACK : M_LEGACY;
  int to = M_PLAIN;
  int64_t until = now + FAST_BAN_MS;
  const char *text = win_reason_text(why);

  if(l->mode == M_CHANGED) {
    return;
  }
  switch(why) {
  case D_SLOW:
    /* Only links that can be handed back are judged for speed. */
    to = M_HANDBACK;
    text = "slower than the installer alone";
    break;
  case D_PLAIN_FAILED:
    to = below_plain;
    text = "plain requests failed";
    break;
  case WIN_R_JUMPS:
    until = 0;          /* for the rest of this install */
    break;
  case WIN_R_MEMORY:
    break;
  default:
    host_ban(l->host, now);
    break;
  }
  if(l->mode == to && !l->mode_until) {
    return;
  }
  l->mode = to;
  l->mode_until = until;
  platform_log("fast: %s: now %s%s (%s)", l->host, mode_name(to),
               until ? " for 10 minutes" : "", text);
  journal("%s: now %s (%s)", l->host, mode_name(to), text);
}

/* The server sent another file than the one this download began with
   (another size or validator, or bytes of another range). The download is
   over: what the installer has is the old file's, and neither a redirect
   to the link nor the legacy relay may add the new file's bytes to it.
   Every request for the link is answered with an error until its job
   ends. g_lock held. */
static void
link_changed(flink_t *l, const char *what) {
  if(l->mode == M_CHANGED) {
    return;
  }
  if(l->win) {
    fwin_t *fw = l->win;

    pthread_mutex_lock(&fw->lock);
    detach(fw, "the file changed");
    pthread_mutex_unlock(&fw->lock);
  }
  l->mode = M_CHANGED;
  l->mode_until = 0;
  snprintf(l->changed, sizeof(l->changed), "%s",
           what && what[0] ? what : "the file changed on the server");
  cache_clear(l);
  platform_log("fast: %s: %s; this download cannot go on (send the link "
               "again)", l->host, l->changed);
  journal("%s: %s; the download cannot go on", l->host, l->changed);
}


/* ---- memory -------------------------------------------------------------

   Every block buffer is reserved in g_mapped before it is mapped and given
   back after it is unmapped, so that all windows together, the ones that
   are ending included, never hold more than FAST_MEM_MAX. */

/* A buffer of size bytes: SRC_OK with *out set, SRC_BUSY when the budget
   is used up for the moment, SRC_NOMEM when the system has none. */
static int
block_map(uint32_t size, uint8_t **out) {
  unsigned long long have = atomic_load(&g_mapped);
  void *p;

  do {
    if(have + size > FAST_MEM_MAX) {
      return SRC_BUSY;
    }
  } while(!atomic_compare_exchange_weak(&g_mapped, &have, have + size));
  p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS,
           -1, 0);
  if(p == MAP_FAILED) {
    atomic_fetch_sub(&g_mapped, size);
    return SRC_NOMEM;
  }
  *out = p;
  return SRC_OK;
}

static void
block_unmap(uint8_t *data, uint32_t size) {
  munmap(data, size);
  atomic_fetch_sub(&g_mapped, size);
}


/* ---- windows ------------------------------------------------------------ */

/* 1 when the worker of this slot must give its attempt up. Window lock
   held. */
static int
stopped(fwin_t *fw, int slot) {
  const win_slot_t *s = &fw->w.slot[slot];

  return s->doomed || s->abort || fw->w.state >= W_FAILED;
}

/* Does what the core asks for. Window lock held. */
static void
sync_win(fwin_t *fw) {
  win_act_t act[WIN_ACTS_MAX];
  int i, n = win_actions(&fw->w, act, WIN_ACTS_MAX);

  for(i = 0; i < n; i++) {
    win_slot_t *s = act[i].slot >= 0 ? &fw->w.slot[act[i].slot] : NULL;

    switch(act[i].what) {
    case ACT_ABORT:
      if(fw->conn[act[i].slot]) {
        g_src->abort(fw->conn[act[i].slot]);
      }
      break;
    case ACT_UNMAP:
      block_unmap(s->data, s->cap);
      win_set_buffer(&fw->w, act[i].slot, NULL, 0);
      break;
    case ACT_WAKE:
      pthread_cond_broadcast(&fw->work);
      break;
    case ACT_DEAD:
      pthread_cond_broadcast(&fw->work);
      pthread_cond_broadcast(&fw->data);
      break;
    }
  }
}

static void
log_counters(const fwin_t *fw, const char *what, int64_t now) {
  const win_stats_t *st = &fw->w.stats;
  double secs = (double)(now - fw->created_at) / 1000.0;

  platform_log("fast: window %d %s: %.1f MB in %.1f s = %.1f MB/s, "
               "%u connections (handshake %llu ms), %u waits, %u retries, "
               "%u stalls, %u rescues, %u refused, %u parks, %u jumps, "
               "%u holes, block %u KiB, W=%d K=%d",
               fw->id, what, (double)st->bytes_out / 1e6, secs,
               secs > 0 ? (double)st->bytes_out / 1e6 / secs : 0.0,
               st->conns,
               (unsigned long long)(fw->hs_count ? fw->hs_ms / fw->hs_count :
                                    0),
               st->waits, st->retries, st->stalls, st->rescues, st->refused,
               st->parks, st->jumps, st->holes, fw->w.block >> 10,
               win_allowed_workers(&fw->w), win_slot_limit(&fw->w));
}

/* Ends a window and takes it from its link, which moves down the ladder
   when the window failed. g_lock and the window's lock held. */
static void
detach(fwin_t *fw, const char *why) {
  flink_t *l;
  int64_t now = now_ms();
  char what[96];

  if(fw->detached) {
    return;
  }
  snprintf(what, sizeof(what), "ended (%s)", fw->w.slow ? "too slow" :
           fw->w.reason ? win_reason_text(fw->w.reason) : why);
  log_counters(fw, what, now);
  if(fw->w.reason && fw->w.err[0]) {
    platform_log("fast: window %d: %s", fw->id, fw->w.err);
  }
  fw->detached = 1;
  if((l=link_same(fw->url, fw->gen)) && l->win == fw) {
    l->win = NULL;
    l->window_bytes += fw->w.stats.bytes_out;
    if(!l->job) {
      l->right = 0;   /* nobody will ask for it when the link is done */
    }
    if(fw->w.reason == WIN_R_CHANGED) {
      link_changed(l, fw->w.err);
    } else if(fw->w.slow) {
      demote(l, D_SLOW, now);
    } else if(fw->w.reason) {
      demote(l, fw->w.reason, now);
    }
  }
  win_forget(&fw->w);
  sync_win(fw);
  pthread_cond_broadcast(&fw->work);
  pthread_cond_broadcast(&fw->data);
}

static void
win_destroy(fwin_t *fw) {
  int i;

  for(i = 0; i < WIN_SLOTS_MAX; i++) {
    if(fw->w.slot[i].data) {
      block_unmap(fw->w.slot[i].data, fw->w.slot[i].cap);
    }
  }
  pthread_mutex_destroy(&fw->lock);
  pthread_cond_destroy(&fw->data);
  pthread_cond_destroy(&fw->work);
  free(fw);
}

/* 1 when a validator the probe established is in this answer, unchanged.
   One that is gone counts as changed: without it nothing says that these
   are bytes of the same file. */
static int
validator_same(const char *known, const char *got) {
  return !known[0] || !strcmp(known, got);
}

/* 1 for a server that does not serve this request now but may serve the
   next one. */
static int
server_busy(int status) {
  return status == 429 || status == 503;
}

/* What a server's answer to "bytes=first-last" means for a block or a
   plain request: SRC_OK when its body is exactly those bytes of the file
   the link was probed as. */
static int
check_answer(const http_answer_t *a, uint64_t first, uint64_t last,
             uint64_t total, const char *etag, const char *last_modified,
             char *err, size_t errsz) {
  if(server_busy(a->status)) {
    snprintf(err, errsz, "the server answered HTTP %d", a->status);
    return SRC_FEWER;
  }
  if(a->status == 401 || a->status == 403 || a->status == 404 ||
     a->status == 410) {
    snprintf(err, errsz, "the server answered HTTP %d", a->status);
    return SRC_EXPIRED;
  }
  if(a->status >= 300 && a->status < 400) {
    /* The address moved: for a link behind a redirect that is followed
       again, for another the link no longer answers. */
    snprintf(err, errsz, "the server answered HTTP %d", a->status);
    return SRC_EXPIRED;
  }
  if(a->status >= 500 || a->status == 408) {
    snprintf(err, errsz, "the server answered HTTP %d", a->status);
    return SRC_RETRY;
  }
  if(a->status != 206 || !a->has_range || a->first != first ||
     a->last != last || a->encoded || a->chunked ||
     a->body_length != (int64_t)(last - first + 1)) {
    snprintf(err, errsz, "the server answered HTTP %d with another range "
             "than asked for", a->status);
    return SRC_FATAL;
  }
  if(!a->has_total || a->total != total) {
    snprintf(err, errsz, "the file's size changed on the server");
    return SRC_FATAL;
  }
  if(!validator_same(etag, a->etag) ||
     !validator_same(last_modified, a->last_modified)) {
    snprintf(err, errsz, "the file changed on the server (its %s is %s)",
             validator_same(etag, a->etag) ? "Last-Modified" : "ETag",
             (validator_same(etag, a->etag) ? a->last_modified[0] :
              a->etag[0]) ? "another" : "gone");
    return SRC_FATAL;
  }
  return SRC_OK;
}

/* A connection to url with the answer's head for range (NULL: the whole
   file), following up to hops redirects. Every connection that is set up
   goes through the handshake gate. For a window's worker (fw != NULL)
   the connection in use is published in fw->conn[slot], so that it can be
   shut down from outside, and the attempt ends when its block was given
   up. Returns 0 with *conn set (the caller closes it, after taking it out
   of fw->conn), or HTTP_E_* with nothing left open. final is the address
   that answered, *hs_ms the time the connects took. */
static int
open_range(fwin_t *fw, int slot, const char *url, const char *range,
           int connect_ms, int io_ms, int hops, void **conn_out,
           http_answer_t *a, char *final, size_t finalsz, int64_t *hs_ms,
           char *err, size_t errsz) {
  char current[HTTP_URL_MAX], next[HTTP_URL_MAX];
  int hop, rc = HTTP_E_LOCAL;

  *conn_out = NULL;
  if(hs_ms) {
    *hs_ms = 0;
  }
  if(strlen(url) >= sizeof(current)) {
    snprintf(err, errsz, "the address is too long");
    return HTTP_E_URL;
  }
  snprintf(current, sizeof(current), "%s", url);
  for(hop = 0;; hop++) {
    void *conn = g_src->create(connect_ms, io_ms, 0);
    int64_t t0;
    int stop = 0;

    if(!conn) {
      snprintf(err, errsz, "out of memory");
      return HTTP_E_LOCAL;
    }
    if(fw) {
      pthread_mutex_lock(&fw->lock);
      fw->conn[slot] = conn;
      stop = stopped(fw, slot);
      pthread_mutex_unlock(&fw->lock);
    }
    if(stop || !gate_enter(fw, slot)) {
      snprintf(err, errsz, "stopped");
      rc = HTTP_E_IO;
    } else {
      t0 = now_ms();
      if(fw) {
        pthread_mutex_lock(&fw->lock);
        win_alive(&fw->w, slot, t0);
        pthread_mutex_unlock(&fw->lock);
      }
      rc = g_src->connect(conn, current, err, errsz);
      gate_leave();
      if(hs_ms) {
        *hs_ms += now_ms() - t0;
      }
      if(!rc) {
        rc = g_src->request(conn, current, range, a, err, errsz);
      }
    }
    if(!rc && a->status >= 301 && a->status <= 308 && a->status != 304 &&
       a->location[0] && hop < hops) {
      if(http_url_resolve(current, a->location, next, sizeof(next)) ||
         !host_public(next)) {
        snprintf(err, errsz, "the server redirected to an address that "
                 "cannot be asked for");
        rc = HTTP_E_ANSWER;
        a->status = 0;
      } else {
        rc = 1;   /* once more, at the new address */
      }
    }
    if(!rc) {
      a->redirects = hop;
      snprintf(final, finalsz, "%s", current);
      *conn_out = conn;
      return 0;
    }
    if(fw) {
      pthread_mutex_lock(&fw->lock);
      fw->conn[slot] = NULL;
      pthread_mutex_unlock(&fw->lock);
    }
    g_src->close(conn);
    if(rc != 1) {
      return rc;
    }
    snprintf(current, sizeof(current), "%s", next);
  }
}

/* Closes a connection open_range gave to a window's worker. */
static void
close_range(fwin_t *fw, int slot, void *conn) {
  if(!conn) {
    return;
  }
  if(fw) {
    pthread_mutex_lock(&fw->lock);
    fw->conn[slot] = NULL;
    pthread_mutex_unlock(&fw->lock);
  }
  g_src->close(conn);
}

static int refresh_target(fwin_t *fw, int slot, const char *url,
                          uint32_t gen, const char *old, char *out,
                          size_t outsz);

/* Fetches one block. Enters and leaves with the window's lock held. */
static void
fetch_block(fwin_t *fw, const win_job_t *job) {
  win_slot_t *s = &fw->w.slot[job->slot];
  char target[HTTP_URL_MAX], final[HTTP_URL_MAX], range[64], err[160] = "";
  uint8_t *data = s->data, *old = NULL;
  uint32_t old_cap = 0, off = job->offset;
  int need = !s->data || s->cap < job->size;
  int result = SRC_RETRY, rc = 0;
  uint64_t delivered = fw->w.stats.bytes_out;
  http_answer_t *a = NULL;
  void *conn = NULL;
  int64_t hs = 0;

  if(need && s->data) {
    old = s->data;
    old_cap = s->cap;
    win_set_buffer(&fw->w, job->slot, NULL, 0);
  }
  snprintf(target, sizeof(target), "%s", fw->target);
  pthread_mutex_unlock(&fw->lock);

  if(old) {
    block_unmap(old, old_cap);
  }
  if(need) {
    data = NULL;
    result = block_map(job->size, &data);
    pthread_mutex_lock(&fw->lock);
    if(data) {
      win_set_buffer(&fw->w, job->slot, data, job->size);
    }
    pthread_mutex_unlock(&fw->lock);
    if(!data) {
      snprintf(err, sizeof(err), result == SRC_BUSY ?
               "the memory of all windows is in use" :
               "no memory for a block");
      goto ended;
    }
    result = SRC_RETRY;
  }
  if(!(a=malloc(sizeof(*a)))) {
    snprintf(err, sizeof(err), "out of memory");
    goto ended;
  }
  snprintf(range, sizeof(range), "bytes=%llu-%llu",
           (unsigned long long)job->first, (unsigned long long)job->last);
  if(g_knob.fail_window >= 0 &&
     delivered >= (uint64_t)g_knob.fail_window << 20) {
    rc = HTTP_E_CONNECT;
    snprintf(err, sizeof(err), "failed by the test switch");
  } else {
    rc = open_range(fw, job->slot, target, range, WIN_CONNECT_MS,
                    WIN_STALL_MS, 0, &conn, a, final, sizeof(final), &hs,
                    err, sizeof(err));
  }
  pthread_mutex_lock(&fw->lock);
  if(hs) {
    fw->hs_ms += (uint64_t)hs;
    fw->hs_count++;
  }
  if(!rc && (win_fed(&fw->w, job->slot, 0, now_ms()) & WIN_FED_STOP)) {
    result = SRC_ABORTED;
    rc = HTTP_E_IO;
  }
  pthread_mutex_unlock(&fw->lock);
  if(rc) {
    if(rc == HTTP_E_ANSWER && a->status == 206) {
      result = SRC_FATAL;   /* a 206 for another range than asked for */
    }
    goto ended;
  }

  result = check_answer(a, job->first, job->last, fw->w.total, fw->etag,
                        fw->last_modified, err, sizeof(err));
  if(result == SRC_EXPIRED && fw->redirected) {
    close_range(fw, job->slot, conn);
    conn = NULL;
    if(!refresh_target(fw, job->slot, fw->url, fw->gen, target, target,
                       sizeof(target))) {
      result = SRC_RETRY;   /* the redirect leads somewhere new: once more */
    }
  }
  while(result == SRC_OK && off < job->size) {
    uint32_t got = 0;
    long n = 1;
    int fed;

    while(got < FEED_MIN && off + got < job->size) {
      size_t want = job->size - off - got;

      n = g_src->read(conn, data + off + got,
                      want > SEND_CHUNK ? SEND_CHUNK : want);
      if(n <= 0) {
        break;
      }
      got += (uint32_t)n;
    }
    pthread_mutex_lock(&fw->lock);
    fed = win_fed(&fw->w, job->slot, got, now_ms());
    if(fed & WIN_FED_WAKE) {
      pthread_cond_broadcast(&fw->data);
    }
    pthread_mutex_unlock(&fw->lock);
    off += got;
    if(off >= job->size) {
      break;   /* complete, whatever else was asked of this attempt */
    }
    if(fed & WIN_FED_STOP) {
      result = SRC_ABORTED;
    } else if(n <= 0) {
      snprintf(err, sizeof(err), "a connection ended after %u of %u bytes",
               off - job->offset, job->size - job->offset);
      result = SRC_RETRY;
    }
  }

 ended:
  close_range(fw, job->slot, conn);
  free(a);
  pthread_mutex_lock(&fw->lock);
  win_ended(&fw->w, job->slot, result, err, now_ms());
  sync_win(fw);
  pthread_cond_broadcast(&fw->data);
}

static void *
worker_main(void *arg) {
  worker_arg_t *wa = arg;
  fwin_t *fw = wa->fw;
  int idx = wa->idx;

  free(wa);
  pthread_mutex_lock(&fw->lock);
  for(;;) {
    int64_t now = now_ms();
    win_job_t job;
    int rc = win_claim(&fw->w, idx, now, &job);

    if(rc == WIN_EXIT) {
      break;
    }
    if(rc == WIN_SLEEP) {
      int64_t ms = job.wake_at ? job.wake_at - now : 1000;

      cond_wait_ms(&fw->work, &fw->lock, ms > 1000 ? 1000 : ms);
      continue;
    }
    sync_win(fw);   /* claiming may have moved the cursor past buffers */
    fetch_block(fw, &job);
  }
  fw->thr[idx].state = T_EXITED;
  pthread_mutex_unlock(&fw->lock);
  pthread_cond_broadcast(&g_cv);   /* the janitor: one to join */
  return NULL;
}

/* Joins workers that have left and starts the ones the window may have.
   Returns how many threads it still has. Window lock held. */
static int
tend_workers(fwin_t *fw) {
  int allowed = fw->w.state < W_FAILED ? win_allowed_workers(&fw->w) : 0;
  int i, alive = 0;

  for(i = 0; i < WIN_WORKERS_MAX; i++) {
    if(fw->thr[i].state == T_EXITED) {
      /* It has let go of the lock and is on its way out. */
      pthread_join(fw->thr[i].tid, NULL);
      fw->thr[i].state = T_NONE;
    }
    if(fw->thr[i].state == T_NONE && i < allowed) {
      worker_arg_t *wa = malloc(sizeof(*wa));
      pthread_attr_t attr;

      if(wa) {
        wa->fw = fw;
        wa->idx = i;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, STACK_SIZE);
        if(pthread_create(&fw->thr[i].tid, &attr, worker_main, wa)) {
          free(wa);
        } else {
          fw->thr[i].state = T_RUNNING;
        }
        pthread_attr_destroy(&attr);
      }
    }
    alive += fw->thr[i].state != T_NONE;
  }
  return alive;
}

/* Divides the budget of slots and workers among the windows there are.
   A window whose share shrinks gives its highest blocks up at once
   (window.c), and their buffers go back here and now, before another
   window maps its own. g_lock held; coming is 1 when one more is about to
   be made. Returns the share of each. */
static int
rebalance(int coming) {
  int i, live = coming, share;

  for(i = 0; i < WINS_MAX; i++) {
    live += g_wins[i] && !g_wins[i]->detached;
  }
  share = live ? WIN_WORKERS_TOTAL / live : WIN_WORKERS_TOTAL;
  for(i = 0; i < WINS_MAX; i++) {
    fwin_t *fw = g_wins[i];

    if(fw && !fw->detached) {
      pthread_mutex_lock(&fw->lock);
      win_share(&fw->w, share, share);
      sync_win(fw);
      pthread_mutex_unlock(&fw->lock);
    }
  }
  return share;
}

/* One thread for all windows: the timers, the budget, the workers'
   comings and goings, and the end of each window. It leaves with the
   last window. */
static void *
janitor_main(void *arg) {
  (void)arg;
  pthread_mutex_lock(&g_lock);
  for(;;) {
    int64_t now;
    int i, left = 0;

    cond_wait_ms(&g_cv, &g_lock, TICK_MS);
    now = now_ms();
    rebalance(0);
    for(i = 0; i < WINS_MAX; i++) {
      fwin_t *fw = g_wins[i];
      int gone;

      if(!fw) {
        continue;
      }
      pthread_mutex_lock(&fw->lock);
      if(!fw->detached) {
        win_tick(&fw->w, now);
        sync_win(fw);
        if(fw->w.state >= W_FAILED || fw->w.slow) {
          detach(fw, "idle");
        } else if(fw->w.state != fw->logged_state) {
          int open = win_open_readers(&fw->w);

          fw->logged_state = fw->w.state;
          platform_log("fast: window %d: %s, %llu MiB held", fw->id,
                       fw->w.state == W_RUN ? "runs again" :
                       open ? "parked (the installer does not read)" :
                       "parked (no request)",
                       (unsigned long long)(win_mapped(&fw->w) >> 20));
        } else if(fw->w.state == W_RUN && win_open_readers(&fw->w) &&
                  now - fw->log_at >= LOG_EVERY_MS) {
          const win_stats_t *st = &fw->w.stats;

          platform_log("fast: window %d: %.0f MB, %.1f MB/s now, %d of %d "
                       "slots, %u connections, %u waits, %u retries, "
                       "%u stalls, %u parks",
                       fw->id, (double)st->bytes_out / 1e6,
                       (double)(st->bytes_out - fw->log_bytes) / 1e3 /
                       (double)(now - fw->log_at),
                       win_in_use(&fw->w), win_slot_limit(&fw->w), st->conns,
                       st->waits, st->retries, st->stalls, st->parks);
          fw->log_at = now;
          fw->log_bytes = st->bytes_out;
        }
      } else {
        win_tick(&fw->w, now);
        sync_win(fw);
      }
      gone = !tend_workers(fw) && fw->detached && !fw->refs;
      pthread_mutex_unlock(&fw->lock);
      if(gone) {
        win_destroy(fw);
        g_wins[i] = NULL;
      } else {
        left++;
      }
    }
    if(!left) {
      break;
    }
  }
  g_janitor = 0;
  pthread_cond_broadcast(&g_cv);
  pthread_mutex_unlock(&g_lock);
  return NULL;
}

static int
workers_for(int conns) {
  int n = conns > 0 ? conns - 1 : WIN_WORKERS_UNKNOWN;

  return n > WIN_WORKERS ? WIN_WORKERS : n;
}

/* A window for the link, anchored at a request of len bytes from first.
   NULL when there cannot be one: the link has none of the WIN_MAX places
   and none is free. g_lock held. */
static fwin_t *
win_create(flink_t *l, uint64_t first, uint64_t len, int64_t now) {
  int workers = workers_for(l->conns);
  int i, at = -1, share;
  win_cfg_t cfg;
  fwin_t *fw;

  for(i = 0; i < WINS_MAX && at < 0; i++) {
    if(!g_wins[i]) {
      at = i;
    }
  }
  if(at < 0 || workers < WIN_WORKERS_MIN || !right_take(l) ||
     !(fw=calloc(1, sizeof(*fw)))) {
    return NULL;
  }
  if(!g_janitor) {
    pthread_attr_t attr;
    pthread_t tid;
    int rc;

    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, STACK_SIZE);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    rc = pthread_create(&tid, &attr, janitor_main, NULL);
    pthread_attr_destroy(&attr);
    if(rc) {
      free(fw);
      return NULL;
    }
    g_janitor = 1;
  }
  pthread_mutex_init(&fw->lock, NULL);
  cond_init(&fw->data);
  cond_init(&fw->work);
  memset(&cfg, 0, sizeof(cfg));
  cfg.total = l->total;
  cfg.request = len;
  cfg.workers = workers;
  cfg.slots = workers < WIN_SLOTS ? workers : WIN_SLOTS;
  /* The rate guard hands a link back to the installer: only for links
     that can be. Another link would only get the slower plain rung. */
  cfg.guard_floor = l->can_hand_back ? g_knob.guard : 0;
  win_init(&fw->w, &cfg, first, now);
  share = rebalance(1);   /* the others make room first */
  win_share(&fw->w, share, share);
  fw->id = ++g_next_id;
  fw->gen = l->gen;
  fw->created_at = fw->log_at = now;
  fw->redirected = l->redirected;
  snprintf(fw->url, sizeof(fw->url), "%s", l->url);
  snprintf(fw->target, sizeof(fw->target), "%s", l->target);
  snprintf(fw->host, sizeof(fw->host), "%s", l->host);
  snprintf(fw->etag, sizeof(fw->etag), "%s", l->etag);
  snprintf(fw->last_modified, sizeof(fw->last_modified), "%s",
           l->last_modified);
  g_wins[at] = fw;
  l->win = fw;
  platform_log("fast: window %d for %s: from byte %llu, requests of "
               "%llu KiB, blocks of %u KiB, W=%d K=%d (%llu MiB)",
               fw->id, fw->host, (unsigned long long)first,
               (unsigned long long)(len >> 10), fw->w.block >> 10,
               win_allowed_workers(&fw->w), win_slot_limit(&fw->w),
               (unsigned long long)(((uint64_t)win_slot_limit(&fw->w) *
                                     fw->w.block) >> 20));
  return fw;
}


/* ---- plain connections -------------------------------------------------- */

/* One of the FAST_PLAIN_MAX connections beside the windows. 0 when taken.
   g_lock held; it is released while waiting, so the caller must look at
   its link again afterwards. */
static int
plain_take(int wait_ms) {
  int64_t deadline = now_ms() + wait_ms;

  while(g_plain >= FAST_PLAIN_MAX) {
    int64_t left = deadline - now_ms();

    if(left <= 0) {
      return -1;
    }
    cond_wait_ms(&g_cv, &g_lock, left > 1000 ? 1000 : left);
  }
  g_plain++;
  return 0;
}

static void
plain_give(void) {
  pthread_mutex_lock(&g_lock);
  g_plain--;
  pthread_cond_broadcast(&g_cv);
  pthread_mutex_unlock(&g_lock);
}

/* The link's redirect is followed again, because its target stopped
   answering (signed targets live for minutes). The new target must be the
   same file: the same size and validators, in a plain 206. 0 with the new
   target in out. For a window's worker the connection can be shut down
   like the one for its block, and has a window's timeouts. No lock held
   by the caller. */
static int
refresh_target(fwin_t *fw, int slot, const char *url, uint32_t gen,
               const char *old, char *out, size_t outsz) {
  http_answer_t *a = malloc(sizeof(*a));
  char err[160], final[HTTP_URL_MAX], etag[128] = "", modified[64] = "";
  uint64_t total = 0;
  int64_t now = now_ms();
  void *conn = NULL;
  flink_t *l;
  int i, recent = 0, rc = -1, changed = 0, got;

  if(!a) {
    return -1;
  }
  pthread_mutex_lock(&g_refresh_lock);
  pthread_mutex_lock(&g_lock);
  if((l=link_same(url, gen)) && l->redirected && l->mode != M_CHANGED) {
    if(strcmp(l->target, old)) {
      snprintf(out, outsz, "%s", l->target);   /* another thread did it */
      rc = 0;
    } else {
      for(i = 0; i < 3; i++) {
        recent += l->refresh_at[i] && now - l->refresh_at[i] < REFRESH_MS;
      }
      total = recent < 3 ? l->total : 0;
      snprintf(etag, sizeof(etag), "%s", l->etag);
      snprintf(modified, sizeof(modified), "%s", l->last_modified);
      l->refresh_at[2] = l->refresh_at[1];
      l->refresh_at[1] = l->refresh_at[0];
      l->refresh_at[0] = now;
    }
  }
  pthread_mutex_unlock(&g_lock);
  if(total) {
    got = !open_range(fw, slot, url, "bytes=0-65535",
                      fw ? WIN_CONNECT_MS : PLAIN_CONNECT_MS,
                      fw ? WIN_STALL_MS : PLAIN_IO_MS, REDIRECTS_MAX, &conn,
                      a, final, sizeof(final), NULL, err, sizeof(err));
    if(got && a->status == 206 && a->has_total &&
       (a->total != total || !validator_same(etag, a->etag) ||
        !validator_same(modified, a->last_modified))) {
      changed = 1;
    }
    got = got && !changed && a->status == 206 && a->has_range &&
          a->first == 0 && a->has_total && !a->encoded && !a->chunked &&
          a->redirects > 0;
    close_range(fw, slot, conn);
    pthread_mutex_lock(&g_lock);
    if((l=link_same(url, gen))) {
      if(changed) {
        link_changed(l, "the link's redirect leads to another file now");
      } else if(got) {
        snprintf(l->target, sizeof(l->target), "%s", final);
        host_of(final, l->host, sizeof(l->host));
        if(l->win) {
          pthread_mutex_lock(&l->win->lock);
          snprintf(l->win->target, sizeof(l->win->target), "%s", final);
          snprintf(l->win->host, sizeof(l->win->host), "%s", l->host);
          pthread_mutex_unlock(&l->win->lock);
        }
        platform_log("fast: %s: followed the redirect again", l->host);
        snprintf(out, outsz, "%s", final);
        rc = 0;
      }
    }
    pthread_mutex_unlock(&g_lock);
  }
  pthread_mutex_unlock(&g_refresh_lock);
  free(a);
  return rc;
}

/* What a plain request needs to know of its link, copied so that no lock
   is held while it talks to the server. */
typedef struct snapshot {
  char target[HTTP_URL_MAX];
  char etag[128];
  char last_modified[64];
  uint64_t total, plain_bytes;
  int redirected;
} snapshot_t;

/* Opens the connection for a plain request and checks the answer's head.
   0, or a reason for what follows: D_PLAIN_FAILED, WIN_R_CHANGED or
   D_LOCAL. */
static int
plain_open(fast_req_t *q, snapshot_t *ln, int whole, char *err,
           size_t errsz) {
  http_answer_t *a = malloc(sizeof(*a));
  int64_t busy_until = now_ms() + BUSY_MS;
  char range[64], final[HTTP_URL_MAX];
  int attempt, busy = 0, why = D_PLAIN_FAILED;

  err[0] = 0;
  if(!a) {
    return D_LOCAL;
  }
  snprintf(range, sizeof(range), "bytes=%llu-%llu",
           (unsigned long long)q->first, (unsigned long long)q->last);
  for(attempt = 0; attempt < PLAIN_TRIES; attempt++) {
    void *conn = NULL;
    int rc, res;

    if(busy) {
      usleep(BUSY_PAUSE_MS * 1000);
    } else if(attempt) {
      usleep((useconds_t)(250000 * attempt));
    }
    busy = 0;
    if(g_knob.fail_plain >= 0 &&
       ln->plain_bytes >= (uint64_t)g_knob.fail_plain << 20) {
      snprintf(err, errsz, "failed by the test switch");
      continue;
    }
    rc = open_range(NULL, 0, ln->target, whole ? NULL : range,
                    PLAIN_CONNECT_MS, PLAIN_IO_MS, 0, &conn, a, final,
                    sizeof(final), NULL, err, errsz);
    if(rc == HTTP_E_LOCAL) {
      why = D_LOCAL;
      break;
    }
    if(rc) {
      if(rc == HTTP_E_ANSWER && a->status == 206) {
        why = WIN_R_CHANGED;   /* a 206 for another range than asked for */
        break;
      }
      continue;
    }
    if(whole) {
      res = a->status == 200 && !a->encoded &&
            a->body_length == (int64_t)ln->total &&
            validator_same(ln->etag, a->etag) &&
            validator_same(ln->last_modified, a->last_modified) ? SRC_OK :
            a->status == 200 || a->status == 206 ? SRC_FATAL : SRC_RETRY;
      if(res != SRC_OK) {
        snprintf(err, errsz, "the server answered HTTP %d to a request for "
                 "the whole file, and not with the file it had",
                 a->status);
      }
    } else {
      res = check_answer(a, q->first, q->last, ln->total, ln->etag,
                         ln->last_modified, err, errsz);
    }
    if(res == SRC_OK) {
      q->conn = conn;
      free(a);
      return 0;
    }
    g_src->close(conn);
    if(res == SRC_FATAL) {
      why = WIN_R_CHANGED;
      break;
    }
    if(server_busy(a->status) && now_ms() < busy_until) {
      busy = 1;
      attempt--;           /* asking again is all there is to do */
    }
    if(res == SRC_EXPIRED && ln->redirected) {
      refresh_target(NULL, 0, q->url, q->gen, ln->target, ln->target,
                     sizeof(ln->target));
    }
  }
  platform_log("fast: plain request failed: %s", err);
  free(a);
  return why;
}


/* ---- probe -------------------------------------------------------------- */

/* Notes that the link cannot be served for a while, so that not every
   request asks again: only when nothing is known of it yet. An entry that
   serves the link (another request's probe may have just made it, or its
   window runs) is never replaced by a probe that failed. */
static void
remember_failure(const char *url, int64_t now, int64_t for_ms) {
  flink_t *l;

  pthread_mutex_lock(&g_lock);
  l = link_find(url);
  if((!l || l->negative_until) && (l=link_put(url, now))) {
    l->negative_until = now + for_ms;
    host_of(url, l->host, sizeof(l->host));
  }
  pthread_mutex_unlock(&g_lock);
}

/* What the caller is told: the rung the link is on now, and a window
   only when the link holds a place for one. */
static int
mode_for_caller(flink_t *l, int64_t now) {
  switch(link_mode(l, now)) {
  case M_WINDOW: return l->right ? FAST_MODE_WINDOW : FAST_MODE_PLAIN;
  case M_PLAIN:  return FAST_MODE_PLAIN;
  }
  return FAST_MODE_NONE;
}

int
fast_probe(const char *url, const fast_hint_t *hint, uint64_t size,
           fast_info_t *info, char *err, size_t errsz) {
  static const fast_hint_t none = { 0, 0, 0 };
  int64_t now = now_ms(), start, busy_until, hs = 0;
  char final[HTTP_URL_MAX];
  http_answer_t *a = NULL;
  uint8_t *body = NULL;
  uint32_t want = 0, got = 0;
  void *conn = NULL;
  http_url_t u;
  flink_t *l;
  int rc, mode = FAST_MODE_NONE, same;

  pthread_once(&g_once, init_once);
  if(!hint) {
    hint = &none;
  }
  if(info) {
    memset(info, 0, sizeof(*info));
  }
  err[0] = 0;
  if(strlen(url) > LINK_URL_MAX || http_url_split(url, &u)) {
    snprintf(err, errsz, "not an address the fast relay can ask for");
    return FAST_MODE_NONE;
  }
  if(g_src == &g_http_src && u.tls && tls_ready(err, errsz)) {
    platform_log("fast: probe %s: no (%s)", u.host, err);
    remember_failure(url, now, FAST_BAN_MS);
    return FAST_MODE_NONE;
  }
  if(!host_public(url)) {
    snprintf(err, errsz, "%s is on a private network", u.host);
    platform_log("fast: probe %s: no (%s)", u.host, err);
    remember_failure(url, now, FAST_BAN_MS);
    return FAST_MODE_NONE;
  }
  /* (One short connection, through the handshake gate like every other.
     It does not wait for one of the plain connections: those can be held
     for a long time by responses the installer does not take, and whoever
     sends a link must not wait for that.) */
  a = malloc(sizeof(*a));
  body = malloc(FAST_CACHE_BYTES);
  if(!a || !body) {
    snprintf(err, errsz, "out of memory");
    goto out;
  }
  busy_until = now_ms() + BUSY_MS;
  for(;;) {
    start = now_ms();
    if((rc=open_range(NULL, 0, url, "bytes=0-65535", PLAIN_CONNECT_MS,
                      PLAIN_CONNECT_MS, REDIRECTS_MAX, &conn, a, final,
                      sizeof(final), &hs, err, errsz))) {
      goto out;
    }
    if(!server_busy(a->status) || now_ms() >= busy_until) {
      break;
    }
    g_src->close(conn);
    conn = NULL;
    usleep(BUSY_PAUSE_MS * 1000);
  }
  if(a->status != 206 || !a->has_range || a->first != 0 || !a->has_total ||
     !a->total || a->encoded || a->chunked ||
     a->last != (a->total > FAST_CACHE_BYTES ? FAST_CACHE_BYTES :
                 a->total) - 1) {
    snprintf(err, errsz, "the server answered HTTP %d, not the range asked "
             "for", a->status);
    goto out;
  }
  if(a->total > FAST_TOTAL_MAX) {
    snprintf(err, errsz, "the server reports an impossible size");
    goto out;
  }
  if(size && a->total != size) {
    snprintf(err, errsz, "the server names another size than before");
    goto out;
  }
  want = (uint32_t)(a->last + 1);
  while(got < want) {
    long n = g_src->read(conn, body + got, want - got);

    if(n <= 0) {
      snprintf(err, errsz, "the connection broke");
      goto out;
    }
    got += (uint32_t)n;
  }

  pthread_mutex_lock(&g_lock);
  now = now_ms();
  l = link_find(url);
  same = l && !l->negative_until && l->total == a->total &&
         !strcmp(l->etag, a->etag) &&
         !strcmp(l->last_modified, a->last_modified);
  if(l && !l->negative_until && !same && (l->job || l->win) && !hint->job) {
    /* The link is being served as another file than the server has now.
       Its download is over; what this probe saw is not put in its place,
       or the requests under way would go on with the new file. */
    link_changed(l, "the server has another file under this link now");
    snprintf(err, errsz, "the file changed on the server");
    l = NULL;
  } else if(same) {
    /* Known already, and the same file (two requests looked at once, or a
       job for a link that is being served): what it has stays, its window
       included. */
    if(hint->conns > 0) {
      l->conns = hint->conns;
    }
    l->can_hand_back = l->can_hand_back && hint->hand_back;
    l->used_at = now;
  } else if((l=link_put(url, now))) {
    snprintf(l->target, sizeof(l->target), "%s", final);
    host_of(l->target, l->host, sizeof(l->host));
    l->total = a->total;
    snprintf(l->etag, sizeof(l->etag), "%s", a->etag);
    snprintf(l->last_modified, sizeof(l->last_modified), "%s",
             a->last_modified);
    l->conns = hint->conns > 0 ? hint->conns : 0;
    l->redirected = a->redirects > 0;
    l->can_hand_back = hint->hand_back && !l->redirected &&
                       !strchr(url, '?') && !g_knob.no_hand_back;
    l->top = a->total >= g_knob.min_size &&
             (l->conns <= 0 || l->conns >= FAST_MIN_CHUNKS) &&
             workers_for(l->conns) >= WIN_WORKERS_MIN ? M_WINDOW : M_PLAIN;
    l->mode = l->top;
    cache_store(l, 0, body, got, now);
    platform_log("fast: probe %s: %llu bytes, %d connections allowed, "
                 "connect %lld ms, answer after %lld ms%s%s -> %s", l->host,
                 (unsigned long long)l->total, l->conns, (long long)hs,
                 (long long)(now - start), a->tls[0] ? ", " : "", a->tls,
                 mode_name(l->top));
  } else {
    snprintf(err, errsz, "too many links at once");
  }
  if(l) {
    if(hint->job) {
      /* A job that is not over owns the entry from now on, and a link on
         the window rung gets its place for a window now, so that whoever
         routes the job knows what it will really get. */
      l->job = 1;
      if(link_mode(l, now) == M_WINDOW) {
        right_take(l);
      }
    }
    mode = mode_for_caller(l, now);
    if(mode == FAST_MODE_NONE && !err[0]) {
      snprintf(err, errsz, "the link is on the %s rung",
               mode_name(link_mode(l, now)));
    }
    if(info) {
      info->total = l->total;
      snprintf(info->last_modified, sizeof(info->last_modified), "%s",
               l->last_modified);
      info->connect_ms = (int)hs;
      info->conns = l->conns;
    }
  }
  pthread_mutex_unlock(&g_lock);

 out:
  if(conn) {
    g_src->close(conn);
  }
  free(a);
  free(body);
  if(mode == FAST_MODE_NONE) {
    platform_log("fast: probe %s: no (%s)", u.host, err);
    remember_failure(url, now_ms(), NEGATIVE_MS);
  }
  return mode;
}


/* ---- requests ----------------------------------------------------------- */

int
fast_test_link(const char *url, uint64_t total, int conns, int mode) {
  flink_t *l;

  pthread_once(&g_once, init_once);
  pthread_mutex_lock(&g_lock);
  if((l=link_put(url, now_ms()))) {
    snprintf(l->target, sizeof(l->target), "%s", url);
    snprintf(l->host, sizeof(l->host), "test");
    l->total = total;
    l->conns = conns;
    l->can_hand_back = 1;
    l->job = 1;
    l->top = l->mode = mode == FAST_MODE_WINDOW ? M_WINDOW : M_PLAIN;
  }
  pthread_mutex_unlock(&g_lock);
  return l ? 0 : -1;
}

const char *
fast_req_kind(const fast_req_t *q) {
  return q->kind == Q_WINDOW ? "window" : q->kind == Q_PLAIN ? "plain" :
         "memory";
}

/* What a request gets when the fast relay cannot serve it: a link the
   installer can fetch itself goes back to it, which is never slower than
   the installer alone; only a link it cannot fetch goes to the legacy
   relay. */
static int
fall_back(const flink_t *l) {
  return l && l->can_hand_back ? FAST_REDIRECT : FAST_NO;
}

int
fast_begin(const char *url, const char *range, int head_only,
           const fast_hint_t *hint, fast_req_t **req, int *status,
           uint64_t *first, uint64_t *last, fast_info_t *info,
           int *mode_out) {
  fast_req_t *q = NULL;
  snapshot_t *ln = NULL;
  const cached_t *c;
  int64_t now;
  char err[160];
  flink_t *l;
  int mode, parsed, why, probed = 0, whole, rounds = 0, rc;
  uint64_t len;

  pthread_once(&g_once, init_once);
  *req = NULL;
  memset(info, 0, sizeof(*info));
  if(strlen(url) > LINK_URL_MAX) {
    *mode_out = FAST_MODE_NONE;
    return FAST_NO;
  }

 again:
  /* Everything below is prepared from one entry of the link table. When
     the lock had to be let go and the entry is another one afterwards,
     it starts over. */
  *mode_out = FAST_MODE_NONE;
  now = now_ms();
  pthread_mutex_lock(&g_lock);
  if(rounds++ > 3) {
    goto no;
  }
  for(;;) {
    l = link_find(url);
    if(l && !(l->negative_until && now >= l->negative_until)) {
      break;
    }
    /* A link no job told us about (blep was restarted, or the job is
       long over): look at it now. */
    pthread_mutex_unlock(&g_lock);
    if(probed++ || fast_probe(url, hint, 0, NULL, err, sizeof(err)) ==
       FAST_MODE_NONE) {
      /* (a link that is known and cannot be served is handled below) */
      pthread_mutex_lock(&g_lock);
      l = link_find(url);
      if(l && !l->negative_until) {
        break;
      }
      goto no;
    }
    pthread_mutex_lock(&g_lock);
    now = now_ms();
  }
  l->used_at = now;
  if(l->negative_until) {
    goto no;
  }
  if(l->win) {
    fwin_t *fw = l->win;

    pthread_mutex_lock(&fw->lock);
    if(fw->w.state >= W_FAILED || fw->w.slow) {
      detach(fw, "failed");
    }
    pthread_mutex_unlock(&fw->lock);
  }
  mode = link_mode(l, now);
  if(mode == M_CHANGED) {
    goto changed;
  }
  if(mode == M_LEGACY) {
    goto no;
  }
  info->total = l->total;
  info->conns = l->conns;
  snprintf(info->last_modified, sizeof(info->last_modified), "%s",
           l->last_modified);
  parsed = fast_range_parse(range, l->total, first, last);
  if(parsed == FAST_RANGE_OTHER) {
    rc = fall_back(l);
    pthread_mutex_unlock(&g_lock);
    return rc;
  }
  *mode_out = FAST_MODE_SAME;
  if(parsed == FAST_RANGE_UNSAT) {
    pthread_mutex_unlock(&g_lock);
    *status = 416;
    return FAST_OK;
  }
  whole = parsed == FAST_RANGE_NONE;
  *status = whole ? 200 : 206;
  if(head_only) {
    pthread_mutex_unlock(&g_lock);
    return FAST_OK;
  }
  if(mode == M_HANDBACK) {
    pthread_mutex_unlock(&g_lock);
    *mode_out = FAST_MODE_NONE;
    return FAST_REDIRECT;
  }
  if(!(q=calloc(1, sizeof(*q))) || !(ln=malloc(sizeof(*ln)))) {
    free(q);
    rc = fall_back(l);
    pthread_mutex_unlock(&g_lock);
    *mode_out = FAST_MODE_NONE;
    return rc;
  }
  snprintf(q->url, sizeof(q->url), "%s", url);
  q->gen = l->gen;
  q->first = *first;
  q->last = *last;
  q->reader = -1;
  len = *last - *first + 1;

  /* From memory: the installer reads the first 64 KiB several times. */
  if(!whole && (c=cache_find(l, *first, *last, now)) &&
     (q->mem=malloc((size_t)len))) {
    memcpy(q->mem, c->data + (*first - c->first), (size_t)len);
    q->kind = Q_MEMORY;
    pthread_mutex_unlock(&g_lock);
    free(ln);
    *req = q;
    return FAST_OK;
  }

  if(mode == M_WINDOW && !whole) {
    fwin_t *fw = l->win;
    int got = WIN_SMALL;
    int grid = len >= WIN_REQUEST_MIN &&
               !(*last == l->total - 1 && len <= 2 * (uint64_t)WIN_BLOCK_MAX);

    if(fw) {
      pthread_mutex_lock(&fw->lock);
      got = win_enter(&fw->w, *first, *last, now, &q->reader);
      if(got == WIN_JUMPED) {
        platform_log("fast: window %d: the installer jumped to byte %llu",
                     fw->id, (unsigned long long)*first);
      }
      if(got == WIN_GONE) {
        detach(fw, "failed");
      } else {
        sync_win(fw);
      }
      pthread_mutex_unlock(&fw->lock);
    } else if(grid) {
      if((fw=win_create(l, *first, len, now))) {
        pthread_mutex_lock(&fw->lock);
        got = win_enter(&fw->w, *first, *last, now, &q->reader);
        tend_workers(fw);
        sync_win(fw);
        pthread_mutex_unlock(&fw->lock);
      } else if(l->can_hand_back) {
        /* No window can be had for it (four links have theirs). The
           installer alone is faster than two plain connections shared
           with others. */
        pthread_mutex_unlock(&g_lock);
        free(q);
        free(ln);
        *mode_out = FAST_MODE_NONE;
        return FAST_REDIRECT;
      }
    }
    if(got == WIN_IN || got == WIN_JUMPED) {
      fw->refs++;
      q->fw = fw;
      q->kind = Q_WINDOW;
      pthread_mutex_unlock(&g_lock);
      free(ln);
      *req = q;
      *mode_out = FAST_MODE_WINDOW;
      return FAST_OK;
    }
    /* Beside the window, or the window has just failed: plain, if the
       link is still on a fast rung. */
    mode = link_mode(l, now);
    if(mode != M_WINDOW && mode != M_PLAIN) {
      free(q);
      free(ln);
      if(mode == M_CHANGED) {
        goto changed;
      }
      pthread_mutex_unlock(&g_lock);
      *mode_out = FAST_MODE_NONE;
      return mode == M_HANDBACK ? FAST_REDIRECT : FAST_NO;
    }
  }

  /* Plain: one connection for exactly these bytes. */
  q->kind = Q_PLAIN;
  q->total = l->total;
  if((l->can_hand_back && now < l->plain_bad_until) ||
     !(q->buf=malloc(SEND_CHUNK))) {
    if(now < l->plain_bad_until && mode == M_PLAIN) {
      /* Plain failed beside the window, and now it is the link's rung. */
      demote(l, D_PLAIN_FAILED, now);
    }
    rc = fall_back(l);
    pthread_mutex_unlock(&g_lock);
    free(q);
    free(ln);
    *mode_out = FAST_MODE_NONE;
    return rc;
  }
  rc = fall_back(l);
  /* A link on the plain rung that the installer could fetch itself does
     not wait long for a connection. A request beside a window does: its
     redirect would take that connection of the installer off the relay
     for the rest of the install. */
  if(plain_take(l->can_hand_back && mode == M_PLAIN ? PLAIN_WAIT_HB_MS :
                FAST_PLAIN_WAIT_MS)) {
    pthread_mutex_unlock(&g_lock);
    platform_log("fast: no plain connection free");
    free(q->buf);
    free(q);
    free(ln);
    *mode_out = FAST_MODE_NONE;
    return rc;
  }
  q->has_plain = 1;
  /* The lock was let go while waiting: is this still the entry the
     offsets and the response's head were made from, and is the link
     still on a rung that is served this way? */
  if(!(l=link_same(url, q->gen)) ||
     ((mode=link_mode(l, now_ms())) != M_WINDOW && mode != M_PLAIN)) {
    pthread_mutex_unlock(&g_lock);
    fast_end(q);
    free(ln);
    q = NULL;
    goto again;
  }
  snprintf(ln->target, sizeof(ln->target), "%s", l->target);
  snprintf(ln->etag, sizeof(ln->etag), "%s", l->etag);
  snprintf(ln->last_modified, sizeof(ln->last_modified), "%s",
           l->last_modified);
  ln->total = l->total;
  ln->plain_bytes = l->plain_bytes;
  ln->redirected = l->redirected;
  pthread_mutex_unlock(&g_lock);

  why = plain_open(q, ln, whole, err, sizeof(err));
  free(ln);
  if(!why) {
    *req = q;
    if(len >= WIN_SIDE_MAX) {
      *mode_out = FAST_MODE_PLAIN;
    }
    return FAST_OK;
  }
  rc = FAST_NO;
  pthread_mutex_lock(&g_lock);
  now = now_ms();
  if((l=link_same(url, q->gen))) {
    if(why == WIN_R_CHANGED) {
      link_changed(l, err);
    } else if(why == D_PLAIN_FAILED) {
      /* By what failed: plain is this link's rung, or it was a request
         beside its window, which goes on. */
      if(link_mode(l, now) == M_PLAIN) {
        demote(l, D_PLAIN_FAILED, now);
      } else {
        l->plain_bad_until = now + FAST_BAN_MS;
      }
    }
    rc = l->mode == M_CHANGED ? FAST_FAIL : fall_back(l);
    if(rc == FAST_FAIL) {
      snprintf(info->why, sizeof(info->why), "%s", l->changed);
    }
  }
  pthread_mutex_unlock(&g_lock);
  fast_end(q);
  *mode_out = FAST_MODE_NONE;
  return rc;

 changed:
  snprintf(info->why, sizeof(info->why), "%s", l->changed);
  pthread_mutex_unlock(&g_lock);
  *mode_out = FAST_MODE_NONE;
  return FAST_FAIL;

 no:
  pthread_mutex_unlock(&g_lock);
  *mode_out = FAST_MODE_NONE;
  return FAST_NO;
}

static uint64_t
send_window(fast_req_t *q, int fd, void (*progress)(void *, uint64_t),
            void *arg) {
  fwin_t *fw = q->fw;
  uint64_t sent = 0;

  pthread_mutex_lock(&fw->lock);
  for(;;) {
    const uint8_t *data;
    long n = win_peek(&fw->w, q->reader, &data, SEND_CHUNK, now_ms());

    if(n > 0) {
      int ok;

      pthread_mutex_unlock(&fw->lock);
      ok = !send_all(fd, data, (size_t)n);
      if(ok && progress) {
        progress(arg, sent + (uint64_t)n);
      }
      pthread_mutex_lock(&fw->lock);
      win_took(&fw->w, q->reader, ok ? (size_t)n : 0, now_ms());
      sync_win(fw);
      if(!ok) {
        break;
      }
      sent += (uint64_t)n;
    } else if(n == 0) {
      q->complete = 1;
      break;
    } else if(n == WIN_WAIT) {
      sync_win(fw);
      cond_wait_ms(&fw->data, &fw->lock, TICK_MS);
      if(client_gone(fd)) {
        break;
      }
    } else {
      /* The bytes were given up or the window failed: the response ends
         here and the installer asks for the rest. */
      platform_log("fast: window %d: a response ends short at byte %llu "
                   "(%s)", fw->id,
                   (unsigned long long)win_pos(&fw->w, q->reader),
                   n == WIN_HOLE ? "its block was given up" :
                   "the window ended");
      break;
    }
  }
  pthread_mutex_unlock(&fw->lock);
  return sent;
}

static uint64_t
send_plain(fast_req_t *q, int fd, void (*progress)(void *, uint64_t),
           void *arg) {
  uint64_t len = q->last - q->first + 1, sent = 0;
  uint8_t *buf = q->buf, *keep = NULL;
  int64_t waited = 0, now;
  int cut = 0;   /* the server ended the body early */
  flink_t *l;

  if(len <= FAST_CACHE_BYTES) {
    keep = malloc((size_t)len);
  }
  while(sent < len) {
    size_t want = len - sent > SEND_CHUNK ? SEND_CHUNK : (size_t)(len - sent);
    int64_t t0 = now_ms();
    long n = g_src->read(q->conn, buf, want);

    waited += now_ms() - t0;
    if(n <= 0) {
      platform_log("fast: a plain connection ended after %llu of %llu bytes",
                   (unsigned long long)sent, (unsigned long long)len);
      cut = 1;
      break;
    }
    if(keep) {
      memcpy(keep + sent, buf, (size_t)n);
    }
    if(send_all(fd, buf, (size_t)n)) {
      break;
    }
    sent += (uint64_t)n;
    if(progress) {
      progress(arg, sent);
    }
  }
  q->complete = sent == len;
  pthread_mutex_lock(&g_lock);
  now = now_ms();
  /* Only into the entry the request was made from: the link may have been
     looked at anew meanwhile, as another file. */
  if((l=link_same(q->url, q->gen))) {
    l->plain_bytes += sent;
    if(keep && q->complete) {
      cache_store(l, q->first, keep, (uint32_t)len, now);
    }
    /* A server that answers and then ends its bodies early, again and
       again, does not serve this link plain. */
    if(q->complete) {
      l->body_fails = 0;
    } else if(cut && ++l->body_fails >= BODY_FAILS_MAX) {
      l->body_fails = 0;
      if(link_mode(l, now) == M_PLAIN) {
        demote(l, D_PLAIN_FAILED, now);
      } else {
        l->plain_bad_until = now + FAST_BAN_MS;
      }
    }
    /* The rate guard of the plain rung, for a link the installer could
       fetch itself: over WIN_GUARD_MS spent waiting for the server, each
       connection brought less than half of what the installer alone gets
       on its two. (Time in which the installer did not take the bytes is
       not waiting for the server.) */
    if(g_knob.guard && l->can_hand_back && len >= WIN_SIDE_MAX &&
       link_mode(l, now) == M_PLAIN) {
      l->guard_bytes += sent;
      l->guard_ms += waited;
      if(l->guard_ms >= WIN_GUARD_MS) {
        if(l->guard_bytes * 1000 / (uint64_t)l->guard_ms < g_knob.guard / 2) {
          demote(l, D_SLOW, now);
        }
        l->guard_bytes = 0;
        l->guard_ms = 0;
      }
    }
  }
  pthread_mutex_unlock(&g_lock);
  free(keep);
  return sent;
}

uint64_t
fast_send(fast_req_t *q, int fd, void (*progress)(void *, uint64_t),
          void *arg, int *complete) {
  uint64_t sent = 0;

  switch(q->kind) {
  case Q_MEMORY:
    if(!send_all(fd, q->mem, (size_t)(q->last - q->first + 1))) {
      sent = q->last - q->first + 1;
      q->complete = 1;
    }
    break;
  case Q_WINDOW:
    sent = send_window(q, fd, progress, arg);
    break;
  case Q_PLAIN:
    sent = send_plain(q, fd, progress, arg);
    break;
  }
  *complete = q->complete;
  return sent;
}

void
fast_end(fast_req_t *q) {
  if(!q) {
    return;
  }
  if(q->fw) {
    pthread_mutex_lock(&q->fw->lock);
    win_leave(&q->fw->w, q->reader, q->complete, now_ms());
    sync_win(q->fw);
    pthread_mutex_unlock(&q->fw->lock);
    pthread_mutex_lock(&g_lock);
    q->fw->refs--;
    pthread_cond_broadcast(&g_cv);   /* the janitor: it may be the last */
    pthread_mutex_unlock(&g_lock);
  }
  if(q->conn) {
    g_src->close(q->conn);
  }
  if(q->has_plain) {
    plain_give();
  }
  free(q->mem);
  free(q->buf);
  free(q);
}


/* ---- ends and statistics ------------------------------------------------ */

size_t
fast_start(const char *url, void *buf, size_t n) {
  const cached_t *c = NULL;
  flink_t *l;

  pthread_once(&g_once, init_once);
  pthread_mutex_lock(&g_lock);
  if(n && (l=link_find(url)) && (c=cache_find(l, 0, n - 1, now_ms()))) {
    memcpy(buf, c->data, n);
  }
  pthread_mutex_unlock(&g_lock);
  return c ? n : 0;
}

void
fast_forget(const char *url) {
  flink_t *l;

  pthread_once(&g_once, init_once);
  pthread_mutex_lock(&g_lock);
  if((l=link_find(url))) {
    if(l->win) {
      fwin_t *fw = l->win;

      pthread_mutex_lock(&fw->lock);
      detach(fw, "the job ended");
      pthread_mutex_unlock(&fw->lock);
    }
    cache_clear(l);
    memset(l, 0, sizeof(*l));
    pthread_cond_broadcast(&g_cv);   /* the janitor: at once */
  }
  pthread_mutex_unlock(&g_lock);
}

void
fast_stop_all(void) {
  int64_t deadline = now_ms() + 2000;
  int i;

  pthread_once(&g_once, init_once);
  pthread_mutex_lock(&g_lock);
  for(i = 0; i < WINS_MAX; i++) {
    if(g_wins[i]) {
      pthread_mutex_lock(&g_wins[i]->lock);
      detach(g_wins[i], "blep stops");
      pthread_mutex_unlock(&g_wins[i]->lock);
    }
  }
  for(i = 0; i < FAST_LINKS_MAX; i++) {
    cache_clear(&g_links[i]);
    memset(&g_links[i], 0, sizeof(g_links[i]));
  }
  pthread_cond_broadcast(&g_cv);
  while(g_janitor && now_ms() < deadline) {
    cond_wait_ms(&g_cv, &g_lock, 50);
  }
  pthread_mutex_unlock(&g_lock);
}

void
fast_stats_json(sbuf_t *sb) {
  static const char *const states[] = { "running", "parked", "failed",
                                        "ended" };
  int64_t now = now_ms();
  uint64_t mapped = 0, cached = 0;
  int i, k, windows = 0, workers = 0, conns = 0, first = 1, hs, peak;

  pthread_once(&g_once, init_once);
  pthread_mutex_lock(&g_gate_lock);
  hs = g_gate;
  peak = g_gate_peak;
  pthread_mutex_unlock(&g_gate_lock);

  pthread_mutex_lock(&g_lock);
  for(i = 0; i < WINS_MAX; i++) {
    fwin_t *fw = g_wins[i];

    if(!fw) {
      continue;
    }
    pthread_mutex_lock(&fw->lock);
    windows++;
    mapped += win_mapped(&fw->w);
    for(k = 0; k < WIN_WORKERS_MAX; k++) {
      workers += fw->thr[k].state != T_NONE;
    }
    for(k = 0; k < WIN_SLOTS_MAX; k++) {
      conns += fw->conn[k] != NULL;
    }
    pthread_mutex_unlock(&fw->lock);
  }
  for(i = 0; i < FAST_LINKS_MAX; i++) {
    for(k = 0; k < FAST_CACHE_RANGES; k++) {
      cached += g_links[i].used && g_links[i].cache[k].data ?
                g_links[i].cache[k].len : 0;
    }
  }
  /* "reserved" also counts buffers that are being mapped or unmapped at
     this moment; it is the number that is held under the limit. */
  sb_printf(sb, "{\"windows\":%d,\"workers\":%d,\"connections\":%d,"
            "\"mapped\":%llu,\"reserved\":%llu,\"cached\":%llu,\"plain\":%d,"
            "\"handshakes\":%d,\"handshakes_peak\":%d,\"links\":[",
            windows, workers, conns, (unsigned long long)mapped,
            (unsigned long long)atomic_load(&g_mapped),
            (unsigned long long)cached, g_plain, hs, peak);
  for(i = 0; i < FAST_LINKS_MAX; i++) {
    flink_t *l = &g_links[i];
    fwin_t *fw = l->win;
    uint64_t window_bytes = 0;

    if(!l->used || l->negative_until) {
      continue;
    }
    sb_printf(sb, "%s{\"host\":\"", first ? "" : ",");
    first = 0;
    sb_json(sb, l->host);
    if(fw) {
      pthread_mutex_lock(&fw->lock);
      window_bytes = fw->w.stats.bytes_out;
      pthread_mutex_unlock(&fw->lock);
    }
    sb_printf(sb, "\",\"total\":%llu,\"mode\":\"%s\",\"conns\":%d,"
              "\"hand_back\":%s,\"plain_bytes\":%llu,\"window_bytes\":%llu",
              (unsigned long long)l->total, mode_name(link_mode(l, now)),
              l->conns, l->can_hand_back ? "true" : "false",
              (unsigned long long)l->plain_bytes,
              (unsigned long long)(l->window_bytes + window_bytes));
    if(fw) {
      const win_stats_t *st;
      int readers = 0, waiting = 0, sending = 0;

      pthread_mutex_lock(&fw->lock);
      st = &fw->w.stats;
      for(k = 0; k < WIN_READERS_MAX; k++) {
        const win_reader_t *r = &fw->w.reader[k];

        readers += r->state == R_OPEN;
        waiting += r->state == R_OPEN && r->waiting;
        sending += r->state == R_OPEN && r->slot >= 0;
      }
      sb_printf(sb, ",\"window\":{\"id\":%d,\"state\":\"%s\",\"block\":%u,"
                "\"requests\":%d,\"waiting\":%d,\"sending\":%d,"
                "\"quiet_ms\":%lld,"
                "\"slots\":%d,\"workers\":%d,\"in_use\":%d,\"mapped\":%llu,"
                "\"next\":%llu,\"fetched\":%llu,\"delivered\":%llu,"
                "\"connections\":%u,\"waits\":%u,\"retries\":%u,"
                "\"stalls\":%u,\"rescues\":%u,\"refused\":%u,\"parks\":%u,"
                "\"jumps\":%u,\"holes\":%u}",
                fw->id, states[fw->w.state], fw->w.block, readers, waiting,
                sending, (long long)(now - fw->w.took_at),
                win_slot_limit(&fw->w), win_allowed_workers(&fw->w),
                win_in_use(&fw->w), (unsigned long long)win_mapped(&fw->w),
                (unsigned long long)fw->w.next,
                (unsigned long long)st->bytes_in,
                (unsigned long long)st->bytes_out, st->conns, st->waits,
                st->retries, st->stalls, st->rescues, st->refused, st->parks,
                st->jumps, st->holes);
      pthread_mutex_unlock(&fw->lock);
    }
    sb_printf(sb, "}");
  }
  sb_printf(sb, "]}");
  pthread_mutex_unlock(&g_lock);
}
