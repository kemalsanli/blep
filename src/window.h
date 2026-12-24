/* blep - window: which bytes of a file are fetched ahead of the console's
   installer, and when they are given up.

   The installer reads a package in consecutive requests of one size (18 MiB
   for PS5 packages, 16 MiB for PS4 packages), two at a time. A window cuts
   the file ahead of it into blocks, each fetched on a connection of its
   own into one buffer (a slot), and hands the bytes to the installer's
   requests in order. It never holds more than its slots, so blep runs ahead
   of the installer by a bounded amount of RAM and of traffic, and it stops
   and gives the memory back when the installer stops, pauses or cancels.

   This file is the bookkeeping only: no sockets, no threads, no clock.
   Every function takes the time as `now` (milliseconds) and must be called
   with the window's lock held by the caller (fast.c). What the caller has
   to do afterwards (shut a connection down, give a buffer back, wake the
   workers) is collected and handed out by win_actions.

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#ifndef BLEP_WINDOW_H
#define BLEP_WINDOW_H

#include <stddef.h>
#include <stdint.h>

/* ---- what decides speed and memory, in one place ------------------------

   Measured on a console (firmware 4.03, a Real-Debrid server 62 ms away):
   12 workers on 9 MiB blocks with 12 slots (108 MiB) delivered 49.1 MB/s
   in order; 8 x 18 MiB (144 MiB) 45.3; blocks that straddle two installer
   requests (12 MiB against 18 MiB) only 25.5. So a block is half of an
   installer request and lies on the installer's request grid. */

#define WIN_WORKERS        12   /* W: connections of one window at once */
#define WIN_SLOTS          12   /* K: blocks held at once; RAM = K x block */
#define WIN_PARTS          2    /* blocks per installer request */
#define WIN_HS_MAX         3    /* handshakes (connect + TLS) at once */
#define WIN_STAGGER_MS     200  /* worker i starts i x this after the window */
#define WIN_WORKERS_TOTAL  12   /* over all windows; slots likewise */
#define WIN_WORKERS_UNKNOWN 6   /* for a server that named no limit */
#define WIN_WORKERS_MIN    2    /* below this a window is not worth it */
#define WIN_MAX            4    /* windows at once; a fifth link is plain */

#define WIN_REQUEST_MIN    (8u << 20)   /* a request at least this long
                                           starts a window and sets the grid */
#define WIN_BLOCK_MAX      (16u << 20)  /* longer requests get more parts */
#define WIN_SIDE_MAX       (1u << 20)   /* a request outside the window and
                                           this short is answered beside it */
#define WIN_DEPTH_START    4    /* blocks held on the first request, ... */
#define WIN_DEPTH_STEP     8    /* ... more for each request that follows on
                                   from another: all of them as soon as the
                                   installer's second lane has asked */

/* ---- timers ------------------------------------------------------------- */

#define WIN_PARK_MS        10000  /* requests open, no byte accepted */
#define WIN_GAP_MS         3000   /* no request after one that ended whole */
#define WIN_ABORT_GRACE_MS 1000   /* no request after one cut by the client */
#define WIN_CLOSE_FREE_MS  5000   /* the same, until the memory is given back */
#define WIN_IDLE_FREE_MS   15000  /* no request: the window ends */
#define WIN_STALL_MS       8000   /* a connection brought no byte */
#define WIN_GIVE_UP_MS     45000  /* a request waits, nothing arrives at all */
#define WIN_RESCUE_MS      3000   /* a slow block under a waiting request */
#define WIN_RESCUE_AGAIN_MS 6000
#define WIN_REFUSED_MS     10000  /* three refusals within this halve W */
#define WIN_JUMP_MS        60000  /* four jumps within this end the window */
#define WIN_JUMPS_MAX      4
#define WIN_TRIES_MAX      5      /* attempts in a row without a new byte */
#define WIN_GUARD_MS       30000  /* the span the rate guard judges */

#define WIN_SLOTS_MAX      WIN_SLOTS
#define WIN_WORKERS_MAX    WIN_WORKERS
#define WIN_READERS_MAX    4


/* ---- structures (read by fast.c and the tests; changed only here) ------- */

enum { S_FREE, S_WAIT, S_FETCH, S_DONE, S_BAD };

typedef struct win_slot {
  uint64_t first;         /* file offset of its first byte */
  uint32_t size;          /* bytes it must hold */
  uint32_t filled;        /* valid bytes from the start */
  uint32_t taken;         /* bytes of it sent to the installer, from its
                             first byte on without a gap */
  uint32_t start_filled;  /* filled when the current attempt began */
  uint8_t state;          /* S_FREE; S_WAIT: cut, nobody fetches it (new, or
                             waiting to be tried again); S_FETCH; S_DONE;
                             S_BAD: the server's answer cannot be used */
  uint8_t tries;          /* attempts in a row without a new byte */
  uint8_t attempts;       /* attempts in all */
  uint8_t pins;           /* requests sending from it right now */
  uint8_t doomed;         /* given up; free once nobody uses it */
  uint8_t abort;          /* its connection must be shut down: A_* */
  uint8_t abort_told;     /* ... and the caller was told */
  uint8_t unmap;          /* free, and its buffer is to be given back */
  int8_t worker;          /* who fetches it, -1 none */
  int64_t retry_at;       /* S_WAIT: not before */
  int64_t byte_at;        /* the last sign of life of its connection; 0
                             until its worker starts to connect */
  int64_t start_at;       /* when the current attempt began */
  int64_t live_at;        /* when its connection was established, 0 not yet */
  int64_t rescued_at;
  uint8_t *data;          /* the buffer; NULL until the caller sets one */
  uint32_t cap;
} win_slot_t;

enum { R_NONE, R_OPEN, R_GHOST };

typedef struct win_reader {
  uint64_t pos, last;     /* next byte to send; the request's last byte */
  int8_t slot;            /* pinned slot, -1 none */
  uint8_t state;          /* R_GHOST: cut short a moment ago; its bytes are
                             kept for the request that asks for the rest */
  uint8_t waiting;        /* its last peek found nothing */
  int64_t until;          /* R_GHOST: forgotten then */
} win_reader_t;

typedef struct win_stats {
  uint64_t bytes_in;      /* fetched */
  uint64_t bytes_out;     /* handed to the installer */
  uint32_t conns;         /* connections asked for */
  uint32_t waits;         /* a worker found no free slot */
  uint32_t retries;       /* attempts after the first for a block */
  uint32_t stalls, rescues, refused;
  uint32_t parks, jumps, regrids, holes;
} win_stats_t;

enum { W_RUN, W_PARKED, W_FAILED, W_DEAD };

/* Why a window failed (win_t.reason). */
enum {
  WIN_R_NONE,
  WIN_R_NETWORK,    /* a block failed WIN_TRIES_MAX times, or nothing came */
  WIN_R_REFUSED,    /* the server refuses this many connections */
  WIN_R_EXPIRED,    /* the link no longer answers */
  WIN_R_CHANGED,    /* the file or the server's answers changed */
  WIN_R_MEMORY,
  WIN_R_JUMPS,      /* the installer does not read in order */
};

typedef struct win {
  uint64_t total;         /* file size; where the cursor stops */
  uint64_t next;          /* first byte no block was cut for yet */
  uint64_t anchor;        /* a request boundary of the installer's grid */
  uint64_t grid;          /* the installer's request length */
  uint32_t block;         /* grid / WIN_PARTS (more parts above
                             WIN_BLOCK_MAX) */
  uint8_t slots, workers;       /* this window's K and W; they only go down */
  uint8_t share_slots, share_workers;   /* allowed by the budget of all */
  uint8_t state;          /* W_* */
  uint8_t reason;         /* WIN_R_* once failed or poisoned */
  uint8_t poisoned;       /* a block is S_BAD: nothing new is cut */
  uint8_t hold;           /* the client cut its last request: nothing new */
  uint8_t dropped;        /* parked with its buffers given back */
  uint8_t seq;            /* requests that followed on from another */
  uint8_t wake;           /* the workers have something to look at */
  uint8_t slow;           /* the rate guard tripped */
  uint8_t last_leave_complete;
  uint8_t had_reader;
  uint64_t ends[4];       /* where the last requests end (+1) */
  uint64_t last_end;      /* where the last request stopped */
  win_slot_t slot[WIN_SLOTS_MAX];
  win_reader_t reader[WIN_READERS_MAX];
  int64_t started_at;     /* the stagger counts from here */
  int64_t took_at;        /* the installer last accepted a byte */
  int64_t reader_at;      /* the last request left */
  int64_t any_byte_at;    /* any connection last brought a byte */
  int64_t refused_at[3];
  int64_t jump_at[WIN_JUMPS_MAX];
  uint64_t rate_avg;      /* bytes per second of finished attempts */
  uint32_t rate_n;
  uint64_t guard_floor;   /* bytes per second; 0: no rate guard */
  int64_t guard_at, guard_last, guard_starved;
  uint64_t guard_bytes;
  char err[160];
  win_stats_t stats;
} win_t;


/* ---- interface ---------------------------------------------------------- */

typedef struct win_cfg {
  uint64_t total;        /* file size */
  uint64_t request;      /* length of the request that starts the window */
  int slots, workers;
  uint64_t guard_floor;  /* bytes per second under which the rate guard
                            trips; 0: none */
} win_cfg_t;

void win_init(win_t *w, const win_cfg_t *cfg, uint64_t anchor, int64_t now);

/* -- workers -- */
enum { WIN_FETCH = 1, WIN_SLEEP, WIN_EXIT };

typedef struct win_job {
  int slot;
  uint64_t first, last;  /* the bytes to ask for */
  uint32_t offset;       /* where in the slot's buffer `first` goes */
  uint32_t size;         /* the buffer must hold this much */
  int64_t wake_at;       /* WIN_SLEEP: nothing before (0: until woken) */
} win_job_t;

/* What worker number `worker` does next. */
int win_claim(win_t *w, int worker, int64_t now, win_job_t *job);

/* The worker of this slot is about to connect: from now on a connection
   that brings nothing counts as stalled. */
void win_alive(win_t *w, int slot, int64_t now);

#define WIN_FED_WAKE 1   /* a request waits for these bytes */
#define WIN_FED_STOP 2   /* give the attempt up now (then win_ended) */
/* n more bytes are valid in the slot; n = 0 says its connection is alive
   (the first call of an attempt: it is established). */
int win_fed(win_t *w, int slot, uint32_t n, int64_t now);

enum {
  SRC_OK,        /* the block is complete */
  SRC_RETRY,     /* the connection failed or ended early */
  SRC_FEWER,     /* the server refused: too many connections (429, 503) */
  SRC_EXPIRED,   /* the link no longer answers (401, 403, 404, 410) */
  SRC_FATAL,     /* another file, range or kind of answer than asked for */
  SRC_NOMEM,     /* no buffer could be mapped */
  SRC_BUSY,      /* no buffer for now: the budget of all windows is used */
  SRC_ABORTED,   /* stopped because win_fed or win_actions said so */
};
void win_ended(win_t *w, int slot, int result, const char *err, int64_t now);

/* The caller mapped (or gave back: NULL) the slot's buffer. */
void win_set_buffer(win_t *w, int slot, uint8_t *data, uint32_t cap);

/* -- requests -- */
enum {
  WIN_IN = 1,     /* inside the window: *reader serves it */
  WIN_JUMPED,     /* the window moved to it: *reader serves it */
  WIN_SMALL,      /* outside and short, or the file's tail: answer it
                     beside the window */
  WIN_ELSEWHERE,  /* outside while another request is being served */
  WIN_BUSY,       /* no reader left */
  WIN_GONE,       /* the window has failed or ended */
};
int win_enter(win_t *w, uint64_t first, uint64_t last, int64_t now,
              int *reader);

#define WIN_WAIT   (-1)   /* nothing yet: wait and peek again */
#define WIN_HOLE   (-2)   /* the bytes were given up: end the response */
#define WIN_FAILED (-3)   /* the window failed: end the response */
/* > 0: that many bytes at *data, which stay valid until win_took.
   0: the request is complete. */
long win_peek(win_t *w, int reader, const uint8_t **data, size_t max,
              int64_t now);
/* n of the peeked bytes went to the installer (0: none could be sent). */
void win_took(win_t *w, int reader, size_t n, int64_t now);
uint64_t win_pos(const win_t *w, int reader);
void win_leave(win_t *w, int reader, int complete, int64_t now);

/* -- time, budget, actions -- */
/* Applies every timer. Call about four times a second. */
void win_tick(win_t *w, int64_t now);

enum {
  ACT_ABORT = 1,  /* shut this slot's connection down */
  ACT_UNMAP,      /* give this slot's buffer back, then win_set_buffer */
  ACT_WAKE,       /* wake the workers */
  ACT_DEAD,       /* the window ended: stop its workers and free it */
};
typedef struct win_act { int what, slot; } win_act_t;
#define WIN_ACTS_MAX (2 * WIN_SLOTS_MAX + 2)
/* What the caller must do now; each is handed out once. */
int win_actions(win_t *w, win_act_t *act, int max);

void win_share(win_t *w, int slots, int workers);   /* the budget changed */
void win_forget(win_t *w);                          /* ends it at once */

/* Helpers for the caller and the tests. */
int win_in_use(const win_t *w);
int win_open_readers(const win_t *w);
int win_allowed_workers(const win_t *w);
int win_slot_limit(const win_t *w);
int win_depth(const win_t *w);
uint64_t win_mapped(const win_t *w);
const char *win_reason_text(int reason);

#endif
