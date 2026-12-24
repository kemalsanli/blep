/* Tests for src/window.c: the window's bookkeeping, driven from one thread
   with a clock the test moves by hand. No sockets, no sleeping.

       make build/host/test_window && build/host/test_window

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "window.h"

#define MiB (1024u * 1024u)
#define G   (16 * MiB)          /* the installer's request */
#define B   (G / WIN_PARTS)     /* one block */

static int g_failed, g_checks;
static const char *g_case = "";

#define CHECK(cond) \
  do { \
    g_checks++; \
    if(!(cond)) { \
      if(g_failed++ < 40) \
        printf("FAIL %s: %s:%d: %s\n", g_case, __FILE__, __LINE__, #cond); \
    } \
  } while(0)

#define CHECK_EQ(a, b) \
  do { \
    long long a_ = (long long)(a), b_ = (long long)(b); \
    g_checks++; \
    if(a_ != b_) { \
      if(g_failed++ < 40) \
        printf("FAIL %s: %s:%d: %s = %lld, expected %s = %lld\n", g_case, \
               __FILE__, __LINE__, #a, a_, #b, b_); \
    } \
  } while(0)


/* ---- the harness: workers, buffers and the clock ------------------------- */

static win_t w;
static int64_t now;
static int g_fill = 1;               /* write real bytes into the buffers */
static int g_aborts[WIN_SLOTS_MAX], g_unmaps, g_wakes, g_dead;
static uint64_t g_delivered;

typedef struct worker {
  int active;
  win_job_t job;
  uint32_t off;                      /* next byte of the slot to feed */
} worker_t;
static worker_t wk[WIN_WORKERS_MAX];

/* The byte the file holds at offset o. */
static uint8_t
file_byte(uint64_t o) {
  return (uint8_t)((o * 0x9E3779B97F4A7C15ULL) >> 56);
}

static void
start(uint64_t total, uint64_t request, int slots, int workers,
      uint64_t anchor) {
  win_cfg_t cfg;
  int i;

  for(i = 0; i < WIN_SLOTS_MAX; i++) {
    free(w.slot[i].data);
  }
  memset(&cfg, 0, sizeof(cfg));
  cfg.total = total;
  cfg.request = request;
  cfg.slots = slots;
  cfg.workers = workers;
  now = 1000000;
  win_init(&w, &cfg, anchor, now);
  memset(wk, 0, sizeof(wk));
  memset(g_aborts, 0, sizeof(g_aborts));
  g_unmaps = g_wakes = g_dead = 0;
  g_delivered = 0;
}

/* Does what the core asks, as fast.c would. */
static void
sync_actions(void) {
  win_act_t act[WIN_ACTS_MAX];
  int i, n = win_actions(&w, act, WIN_ACTS_MAX);

  for(i = 0; i < n; i++) {
    switch(act[i].what) {
    case ACT_ABORT:
      g_aborts[act[i].slot]++;
      break;
    case ACT_UNMAP:
      CHECK(w.slot[act[i].slot].state == S_FREE);
      CHECK(w.slot[act[i].slot].pins == 0);
      free(w.slot[act[i].slot].data);
      win_set_buffer(&w, act[i].slot, NULL, 0);
      g_unmaps++;
      break;
    case ACT_WAKE:
      g_wakes++;
      break;
    case ACT_DEAD:
      g_dead = 1;
      break;
    }
  }
}

static void
tick(int64_t ms) {
  now += ms;
  win_tick(&w, now);
  sync_actions();
}

/* Moves the clock in quarter seconds, as the janitor does. */
static void
pass(int64_t ms) {
  while(ms > 0) {
    tick(ms > 250 ? 250 : ms);
    ms -= 250;
  }
}

static int
claim(int i) {
  int rc;

  if(wk[i].active) {
    return 0;   /* it is fetching */
  }
  rc = win_claim(&w, i, now, &wk[i].job);

  sync_actions();
  if(rc == WIN_FETCH) {
    win_slot_t *s = &w.slot[wk[i].job.slot];

    if(!s->data || s->cap < wk[i].job.size) {
      free(s->data);
      win_set_buffer(&w, wk[i].job.slot, malloc(wk[i].job.size),
                     wk[i].job.size);
    }
    wk[i].active = 1;
    wk[i].off = wk[i].job.offset;
    CHECK(wk[i].job.first <= wk[i].job.last);   /* never an empty range */
    CHECK_EQ(wk[i].job.first, s->first + wk[i].job.offset);
    CHECK_EQ(wk[i].job.last, s->first + s->size - 1);
  }
  return rc;
}

/* Every idle worker asks for work; returns how many got a block. */
static int
claim_all(void) {
  int i, n = 0;

  for(i = 0; i < WIN_WORKERS_MAX; i++) {
    if(!wk[i].active && claim(i) == WIN_FETCH) {
      n++;
    }
  }
  return n;
}

static int
feed(int i, uint32_t n) {
  win_slot_t *s = &w.slot[wk[i].job.slot];
  uint32_t left = wk[i].job.size - wk[i].off, k;
  int rc;

  if(n > left) {
    n = left;
  }
  if(g_fill) {
    for(k = 0; k < n; k++) {
      s->data[wk[i].off + k] = file_byte(s->first + wk[i].off + k);
    }
  }
  rc = win_fed(&w, wk[i].job.slot, n, now);
  wk[i].off += n;
  return rc;
}

static void
end(int i, int result) {
  win_ended(&w, wk[i].job.slot, result, "test", now);
  wk[i].active = 0;
  sync_actions();
}

/* Feeds the worker's whole block and ends the attempt. */
static void
finish(int i) {
  feed(i, wk[i].job.size);
  end(i, SRC_OK);
}

/* Every active worker gets up to n more bytes; complete blocks end, and
   attempts that were told to stop end as aborted. */
static void
feed_all(uint32_t n) {
  int i;

  for(i = 0; i < WIN_WORKERS_MAX; i++) {
    if(wk[i].active) {
      int rc = feed(i, n);

      if(rc & WIN_FED_STOP) {
        end(i, SRC_ABORTED);
      } else if(wk[i].off == wk[i].job.size) {
        end(i, SRC_OK);
      }
    }
  }
}

static int
active_workers(void) {
  int i, n = 0;

  for(i = 0; i < WIN_WORKERS_MAX; i++) {
    n += wk[i].active;
  }
  return n;
}

/* The worker that fetches the block starting at first, or -1. */
static int
worker_of(uint64_t first) {
  int i;

  for(i = 0; i < WIN_WORKERS_MAX; i++) {
    if(wk[i].active && w.slot[wk[i].job.slot].first == first) {
      return i;
    }
  }
  return -1;
}

static int
enter(uint64_t first, uint64_t last, int *reader) {
  int rc = win_enter(&w, first, last, now, reader);

  sync_actions();
  return rc;
}

/* Takes up to max bytes for a reader and checks each against the file.
   Returns what win_peek returned. */
static long
take(int r, size_t max) {
  const uint8_t *data;
  uint64_t pos = win_pos(&w, r);
  long n = win_peek(&w, r, &data, max, now), k;

  if(n > 0) {
    win_slot_t *s = &w.slot[w.reader[r].slot];

    /* The bytes come from the slot that holds this offset. */
    CHECK(pos >= s->first && pos + (uint64_t)n <= s->first + s->filled);
    CHECK(data == s->data + (pos - s->first));
    CHECK(s->pins > 0);
    if(g_fill) {
      for(k = 0; k < n; k++) {
        if(data[k] != file_byte(pos + (uint64_t)k)) {
          CHECK(!"a delivered byte is not the file's byte at its offset");
          break;
        }
      }
    }
    win_took(&w, r, (size_t)n, now);
    g_delivered += (uint64_t)n;
  }
  sync_actions();
  return n;
}

/* Reads a request to its end while the workers run. Returns the bytes. */
static uint64_t
read_request(int r) {
  uint64_t got = 0;
  int rounds = 0;
  long n;

  while((n=take(r, 4 * MiB)) != 0 && rounds++ < 100000) {
    if(n > 0) {
      got += (uint64_t)n;
      continue;
    }
    if(n != WIN_WAIT) {
      break;
    }
    tick(20);
    claim_all();
    feed_all(MiB);
  }
  CHECK_EQ(n, 0);
  return got;
}

static void
leave(int r, int complete) {
  win_leave(&w, r, complete, now);
  sync_actions();
}

static int
slots_in(int state) {
  int i, n = 0;

  for(i = 0; i < WIN_SLOTS_MAX; i++) {
    n += w.slot[i].state == state;
  }
  return n;
}

/* What must hold after every step. */
static void
invariants(void) {
  int i, k, in_use = 0;

  for(i = 0; i < WIN_SLOTS_MAX; i++) {
    const win_slot_t *s = &w.slot[i];

    if(s->state == S_FREE) {
      CHECK(!s->pins && s->worker < 0);
      continue;
    }
    in_use++;
    CHECK(s->filled <= s->size);
    CHECK(s->size <= WIN_BLOCK_MAX && s->size > 0);
    CHECK(s->first + s->size <= w.total);
    CHECK(s->state != S_FETCH || s->worker >= 0);
    if(s->pins || s->worker >= 0) {
      CHECK(s->data != NULL || s->state == S_FETCH);   /* never unmapped */
    }
    for(k = i + 1; k < WIN_SLOTS_MAX; k++) {
      const win_slot_t *o = &w.slot[k];

      if(o->state != S_FREE && !s->doomed && !o->doomed) {
        CHECK(s->first + s->size <= o->first || o->first + o->size <= s->first);
      }
    }
  }
  CHECK(in_use <= WIN_SLOTS_MAX);
  CHECK(w.next <= w.total);
}

static int
live_slots(void) {
  int i, n = 0;

  for(i = 0; i < WIN_SLOTS_MAX; i++) {
    n += w.slot[i].state != S_FREE && !w.slot[i].doomed;
  }
  return n;
}


/* ---- the cases ---------------------------------------------------------- */

static void
test_in_order(void) {
  uint64_t total = 5 * (uint64_t)G + 5 * MiB + 123, pos = 0, got = 0;
  int r;

  g_case = "in order";
  start(total, G, 12, 12, 0);
  while(pos < total) {
    uint64_t last = pos + G - 1 < total - 1 ? pos + G - 1 : total - 1;

    CHECK_EQ(enter(pos, last, &r), WIN_IN);
    got += read_request(r);
    leave(r, 1);
    invariants();
    pos = last + 1;
  }
  CHECK_EQ(got, total);
  CHECK_EQ(w.next, total);
  CHECK_EQ(w.stats.bytes_out, total);
  CHECK_EQ(w.stats.bytes_in, total);
  CHECK_EQ(win_in_use(&w), 0);
  /* The ragged end: 5 MiB + 123 bytes as one block. */
  CHECK_EQ(w.stats.conns, 5 * WIN_PARTS + 1);
  /* Nothing more to cut: every buffer was given back. */
  CHECK_EQ(win_mapped(&w), 0);
}

static void
test_bound(void) {
  int r, i, rounds;

  g_case = "bound";
  start(100 * (uint64_t)G, G, 4, 4, 0);
  CHECK_EQ(enter(0, G - 1, &r), WIN_IN);
  /* Nothing is taken: exactly `slots` blocks are claimed, whatever the
     clock says, and then every worker sleeps. */
  for(rounds = 0; rounds < 200; rounds++) {
    claim_all();
    feed_all(4 * MiB);
    now += 100;   /* not win_tick: the timers are other cases */
    invariants();
    CHECK(win_in_use(&w) <= 4);
  }
  CHECK_EQ(win_in_use(&w), 4);
  CHECK_EQ(slots_in(S_DONE), 4);
  CHECK_EQ(w.next, 4 * (uint64_t)B);
  CHECK_EQ(w.stats.bytes_in, 4 * (uint64_t)B);
  for(i = 0; i < 4; i++) {
    CHECK_EQ(claim(i), WIN_SLEEP);
  }
  CHECK_EQ(claim(4), WIN_EXIT);   /* only four workers */

  /* The cursor never runs further ahead of the lowest byte held than the
     slots hold, even when later blocks were delivered first. */
  start(100 * (uint64_t)G, G, 4, 4, 0);
  {
    int a, b;

    CHECK_EQ(enter(0, G - 1, &a), WIN_IN);
    CHECK_EQ(enter(G, 2 * G - 1, &b), WIN_IN);
    now += 1000;
    CHECK_EQ(claim_all(), 4);
    /* Blocks 2 and 3 complete and are delivered; 0 and 1 hang. */
    finish(worker_of(2 * (uint64_t)B));
    finish(worker_of(3 * (uint64_t)B));
    while(take(b, 4 * MiB) > 0) {
    }
    CHECK_EQ(win_in_use(&w), 2);
    CHECK_EQ(claim_all(), 0);       /* 4 blocks beyond block 0 is the limit */
    CHECK_EQ(w.next, 4 * (uint64_t)B);
    invariants();
  }
}

static void
test_depth(void) {
  int a, b, c, d, small;

  g_case = "depth";
  start(100 * (uint64_t)G, G, 12, 12, 0);
  CHECK_EQ(enter(0, G - 1, &a), WIN_IN);
  CHECK_EQ(win_depth(&w), WIN_DEPTH_START);
  now += 5000;   /* past the stagger */
  CHECK_EQ(claim_all(), 4);
  CHECK_EQ(claim_all(), 0);
  /* A request that is not the next one changes nothing. */
  CHECK_EQ(enter(50 * (uint64_t)G, 50 * (uint64_t)G + 4095, &small),
           WIN_SMALL);
  CHECK_EQ(win_depth(&w), 4);
  /* The second request starts where the first ends. */
  /* A request for bytes inside the window that does not follow on. */
  CHECK_EQ(enter(5, 4000, &d), WIN_IN);
  CHECK_EQ(win_depth(&w), 4);
  leave(d, 1);
  /* The second request starts where the first ends: the installer reads
     on, on both lanes. */
  CHECK_EQ(enter(G, 2 * G - 1, &b), WIN_IN);
  CHECK_EQ(win_depth(&w), 12);
  CHECK_EQ(claim_all(), 8);
  CHECK_EQ(enter(2 * G, 3 * G - 1, &c), WIN_IN);
  CHECK_EQ(win_depth(&w), 12);
  CHECK_EQ(claim_all(), 0);
  CHECK_EQ(win_in_use(&w), 12);
  invariants();
}

static void
test_stagger(void) {
  int r, i;

  g_case = "stagger";
  start(100 * (uint64_t)G, G, 12, 12, 0);
  CHECK_EQ(enter(0, G - 1, &r), WIN_IN);
  for(i = 1; i < 4; i++) {
    CHECK_EQ(win_claim(&w, i, now, &wk[i].job), WIN_SLEEP);
    CHECK_EQ(wk[i].job.wake_at, w.started_at + i * WIN_STAGGER_MS);
  }
  CHECK_EQ(claim(0), WIN_FETCH);
  now += WIN_STAGGER_MS - 1;
  CHECK_EQ(claim(1), WIN_SLEEP);
  now += 1;
  CHECK_EQ(claim(1), WIN_FETCH);
  CHECK_EQ(claim(3), WIN_SLEEP);
  now += 2 * WIN_STAGGER_MS;
  CHECK_EQ(claim(3), WIN_FETCH);
}

static void
test_two_readers(void) {
  int a, b, i;
  uint64_t got_b = 0;
  long n;

  g_case = "two readers";
  start(100 * (uint64_t)G, G, 4, 4, 0);
  CHECK_EQ(enter(0, G - 1, &a), WIN_IN);
  CHECK_EQ(enter(G, 2 * G - 1, &b), WIN_IN);
  now += 1000;
  CHECK_EQ(claim_all(), 4);
  /* Both requests stream while their blocks fill. */
  for(i = 0; i < 4; i++) {
    feed(i, MiB);
  }
  CHECK_EQ(take(a, 4 * MiB), MiB);
  CHECK_EQ(take(b, 4 * MiB), MiB);
  CHECK_EQ(take(a, 4 * MiB), WIN_WAIT);
  /* The second request's blocks complete and are delivered first: their
     slots are free before block 0's, and are claimed again at once. */
  finish(worker_of(2 * (uint64_t)B));
  finish(worker_of(3 * (uint64_t)B));
  while((n=take(b, 4 * MiB)) > 0) {
    got_b += (uint64_t)n;
  }
  CHECK_EQ(n, 0);
  CHECK_EQ(got_b, G - MiB);
  CHECK_EQ(win_in_use(&w), 2);
  leave(b, 1);
  /* The window may not run ahead of block 0 by more than its slots. */
  CHECK_EQ(claim_all(), 0);
  finish(worker_of(0));
  while(take(a, 4 * MiB) > 0) {
  }
  CHECK_EQ(win_in_use(&w), 1);
  CHECK_EQ(claim_all(), 1);            /* block 4: four from block 1 on */
  CHECK(worker_of(4 * (uint64_t)B) >= 0);
  invariants();
}

static void
test_out_of_order(void) {
  int a, b;

  g_case = "out of order";
  start(100 * (uint64_t)G, G, 4, 4, 0);
  CHECK_EQ(enter(0, G - 1, &a), WIN_IN);
  now += 1000;
  CHECK_EQ(claim_all(), 4);
  finish(worker_of(3 * (uint64_t)B));
  finish(worker_of(1 * (uint64_t)B));
  finish(worker_of(2 * (uint64_t)B));
  pass(2000);
  /* Nothing is released before a request has taken it. */
  CHECK_EQ(win_in_use(&w), 4);
  CHECK_EQ(take(a, 4 * MiB), WIN_WAIT);
  finish(worker_of(0));
  CHECK_EQ(read_request(a), G);
  leave(a, 1);
  CHECK_EQ(enter(G, 2 * G - 1, &b), WIN_IN);
  CHECK_EQ(read_request(b), G);
  leave(b, 1);
  CHECK_EQ(g_delivered, 2 * (uint64_t)G);
  invariants();
}

static void
test_skipped_block(void) {
  int a, b, i, aborted = 0;

  g_case = "skipped block";
  start(100 * (uint64_t)G, G, 12, 12, 0);
  CHECK_EQ(enter(0, G - 1, &a), WIN_IN);
  now += 1000;
  CHECK_EQ(claim_all(), 4);
  finish(worker_of(0));
  /* The installer gives the first request up and goes on with the
     second: the first one's blocks are behind it. */
  leave(a, 1);
  CHECK_EQ(enter(G, 2 * G - 1, &b), WIN_IN);
  for(i = 0; i < WIN_SLOTS_MAX; i++) {
    aborted += g_aborts[i];
  }
  CHECK_EQ(aborted, 1);              /* block 1 was being fetched */
  CHECK_EQ(live_slots(), 2);         /* blocks 2 and 3 */
  feed_all(MiB);                     /* its worker notices and lets go */
  CHECK_EQ(win_in_use(&w), 2);
  CHECK_EQ(read_request(b), G);
  invariants();
}

static void
test_stall(void) {
  int a, i, slot;
  uint64_t first;

  g_case = "stall";
  start(100 * (uint64_t)G, G, 4, 4, 0);
  CHECK_EQ(enter(0, G - 1, &a), WIN_IN);
  CHECK_EQ(claim(0), WIN_FETCH);
  slot = wk[0].job.slot;
  first = w.slot[slot].first;
  feed(0, 3 * MiB);
  CHECK_EQ(take(a, 8 * MiB), 3 * MiB);
  pass(WIN_STALL_MS - 250);
  CHECK_EQ(g_aborts[slot], 0);
  pass(250);
  CHECK_EQ(g_aborts[slot], 1);
  pass(3000);
  CHECK_EQ(g_aborts[slot], 1);       /* told once */
  CHECK_EQ(w.stats.stalls, 1);
  CHECK(feed(0, 0) & WIN_FED_STOP);
  end(0, SRC_ABORTED);
  /* It brought bytes, so it does not count as a failed try, and the next
     attempt asks for the rest only. */
  CHECK_EQ(w.slot[slot].tries, 0);
  for(i = 0; i < 4; i++) {
    if(claim(i) == WIN_FETCH && wk[i].job.slot == slot) {
      break;
    }
  }
  CHECK(i < 4);
  CHECK_EQ(wk[i].job.first, first + 3 * MiB);
  CHECK_EQ(wk[i].job.offset, 3 * MiB);
  CHECK_EQ(w.stats.retries, 1);
  finish(i);
  CHECK_EQ(take(a, 8 * MiB), B - 3 * MiB);
  invariants();
}

static void
test_retry_count(void) {
  static const int pauses[] = { 250, 500, 1000, 2000 };
  int a, k, slot;

  g_case = "retry count";
  start(100 * (uint64_t)G, G, 1, 1, 0);   /* one slot: nothing else to do */
  CHECK_EQ(enter(0, G - 1, &a), WIN_IN);
  CHECK_EQ(claim(0), WIN_FETCH);
  slot = wk[0].job.slot;
  feed(0, MiB);
  CHECK_EQ(take(a, 8 * MiB), MiB);
  end(0, SRC_RETRY);                   /* progress: not a failed try */
  CHECK_EQ(w.slot[slot].tries, 0);
  CHECK_EQ(claim(0), WIN_FETCH);       /* at once */
  CHECK_EQ(wk[0].job.slot, slot);
  CHECK_EQ(wk[0].job.offset, MiB);
  /* Three tries without a byte, each after a longer pause. */
  for(k = 0; k < 3; k++) {
    end(0, SRC_RETRY);
    CHECK_EQ(w.slot[slot].tries, k + 1);
    CHECK_EQ(claim(0), WIN_SLEEP);     /* not before its pause is over */
    CHECK_EQ(wk[0].job.wake_at, now + pauses[k]);
    now += pauses[k];
    CHECK_EQ(claim(0), WIN_FETCH);
    CHECK_EQ(wk[0].job.slot, slot);
  }
  /* A byte in between starts the count again. */
  feed(0, 1);
  end(0, SRC_RETRY);
  CHECK_EQ(w.slot[slot].tries, 0);
  CHECK_EQ(claim(0), WIN_FETCH);
  /* Five tries in a row without one fail the window. */
  for(k = 0; k < 4; k++) {
    end(0, SRC_RETRY);
    CHECK_EQ(w.state, W_RUN);
    now += pauses[k];
    CHECK_EQ(claim(0), WIN_FETCH);
  }
  end(0, SRC_RETRY);
  CHECK_EQ(w.state, W_FAILED);
  CHECK_EQ(w.reason, WIN_R_NETWORK);
  CHECK_EQ(take(a, 8 * MiB), WIN_FAILED);
  CHECK_EQ(win_pos(&w, a), MiB);       /* the first byte not delivered */
  CHECK_EQ(claim(0), WIN_EXIT);
  leave(a, 0);
  tick(250);
  CHECK_EQ(w.state, W_DEAD);
  CHECK(g_dead);
  CHECK_EQ(win_in_use(&w), 0);
  CHECK_EQ(win_mapped(&w), 0);
}

static void
test_rescue(void) {
  int a, i, head, slot;

  g_case = "rescue";
  start(100 * (uint64_t)G, G, 4, 4, 0);
  CHECK_EQ(enter(0, G - 1, &a), WIN_IN);
  now += 1000;
  CHECK_EQ(claim_all(), 4);
  head = worker_of(0);
  slot = wk[head].job.slot;
  for(i = 0; i < 4; i++) {
    feed(i, 0);                        /* connected */
  }
  CHECK_EQ(take(a, MiB), WIN_WAIT);
  /* With no finished block to compare with, nothing is rescued. */
  feed(head, 1000);
  CHECK_EQ(take(a, MiB), 1000);
  CHECK_EQ(take(a, MiB), WIN_WAIT);
  pass(WIN_RESCUE_MS + 500);
  feed_all(0);
  CHECK_EQ(w.stats.rescues, 0);
  /* Two other blocks finish at a normal rate; the head has crawled. */
  feed(head, 1000);
  finish(worker_of(1 * (uint64_t)B));
  finish(worker_of(2 * (uint64_t)B));
  CHECK_EQ(take(a, MiB), 1000);
  CHECK_EQ(take(a, MiB), WIN_WAIT);
  tick(250);
  CHECK_EQ(w.stats.rescues, 1);
  CHECK_EQ(g_aborts[slot], 1);
  CHECK(feed(head, 0) & WIN_FED_STOP);
  end(head, SRC_ABORTED);
  CHECK_EQ(w.slot[slot].tries, 0);     /* not the connection's failure */
  CHECK_EQ(claim(head), WIN_FETCH);
  CHECK_EQ(wk[head].job.slot, slot);
  CHECK_EQ(wk[head].job.offset, 2000);
  /* Slow again: not before six seconds have passed. */
  feed(head, 0);
  CHECK_EQ(take(a, MiB), WIN_WAIT);
  pass(WIN_RESCUE_MS + 250);
  feed_all(10);                        /* alive, so no stall */
  CHECK_EQ(w.stats.rescues, 1);
  pass(WIN_RESCUE_AGAIN_MS - WIN_RESCUE_MS);
  CHECK_EQ(w.stats.rescues, 2);
  /* A block no request waits for is left alone. */
  CHECK_EQ(g_aborts[wk[worker_of(3 * (uint64_t)B)].job.slot], 0);
}

static void
test_fewer(void) {
  int a, i;

  g_case = "refused";
  start(100 * (uint64_t)G, G, 12, 12, 0);
  CHECK_EQ(enter(0, G - 1, &a), WIN_IN);
  now += 5000;
  CHECK_EQ(claim_all(), 4);
  end(0, SRC_FEWER);
  CHECK_EQ(w.workers, 11);
  CHECK_EQ(w.state, W_RUN);
  CHECK_EQ(claim(11), WIN_EXIT);       /* the highest worker leaves */
  now += 20000;                        /* a refusal now and then */
  CHECK_EQ(claim(0), WIN_FETCH);
  end(0, SRC_FEWER);
  CHECK_EQ(w.workers, 10);
  /* Three within ten seconds halve it. */
  now += 20000;
  for(i = 0; i < 3; i++) {
    now += 1000;
    CHECK_EQ(claim(0), WIN_FETCH);
    w.slot[wk[0].job.slot].tries = 0;
    end(0, SRC_FEWER);
  }
  CHECK_EQ(w.workers, 3);              /* 10 - 3, halved */
  CHECK_EQ(w.stats.refused, 5);
  CHECK_EQ(w.state, W_RUN);
  /* Under two workers the window fails; the link goes on plain. */
  now += 20000;
  CHECK_EQ(claim(0), WIN_FETCH);
  w.slot[wk[0].job.slot].tries = 0;
  end(0, SRC_FEWER);
  CHECK_EQ(w.workers, 2);
  now += 20000;
  CHECK_EQ(claim(0), WIN_FETCH);
  w.slot[wk[0].job.slot].tries = 0;
  end(0, SRC_FEWER);
  CHECK_EQ(w.state, W_FAILED);
  CHECK_EQ(w.reason, WIN_R_REFUSED);
}

static void
test_fatal_ahead(void) {
  int a, b;

  g_case = "bad answer ahead";
  start(100 * (uint64_t)G, G, 4, 4, 0);
  CHECK_EQ(enter(0, G - 1, &a), WIN_IN);
  now += 1000;
  CHECK_EQ(claim_all(), 4);
  end(worker_of(2 * (uint64_t)B), SRC_FATAL);
  CHECK_EQ(w.state, W_RUN);
  /* The bytes before it are delivered. */
  CHECK_EQ(read_request(a), G);
  leave(a, 1);
  CHECK_EQ(w.state, W_RUN);
  CHECK_EQ(claim_all(), 0);            /* nothing new is cut */
  CHECK_EQ(enter(G, 2 * G - 1, &b), WIN_IN);
  CHECK_EQ(take(b, MiB), WIN_FAILED);
  CHECK_EQ(w.state, W_FAILED);
  CHECK_EQ(w.reason, WIN_R_CHANGED);
  CHECK_EQ(win_pos(&w, b), G);
  /* An expired link fails the window at once. */
  start(100 * (uint64_t)G, G, 4, 4, 0);
  CHECK_EQ(enter(0, G - 1, &a), WIN_IN);
  CHECK_EQ(claim(0), WIN_FETCH);
  end(0, SRC_EXPIRED);
  CHECK_EQ(w.state, W_FAILED);
  CHECK_EQ(w.reason, WIN_R_EXPIRED);
}

static void
test_pause(void) {
  const uint8_t *data;
  int a, i, unmaps;
  long n;

  g_case = "pause";
  start(100 * (uint64_t)G, G, 12, 12, 0);
  CHECK_EQ(enter(0, G - 1, &a), WIN_IN);
  now += 5000;
  claim_all();
  feed_all(B);
  CHECK_EQ(take(a, MiB), MiB);
  /* The installer stops reading: a send hangs with one block pinned. */
  n = win_peek(&w, a, &data, MiB, now);
  CHECK_EQ(n, MiB);
  for(i = 0; i < 20; i++) {
    tick(250);
    claim_all();
    feed_all(B);
  }
  CHECK_EQ(win_in_use(&w), 4);         /* full, and nothing more is asked */
  CHECK_EQ(w.state, W_RUN);
  unmaps = g_unmaps;
  pass(WIN_PARK_MS - 5000);
  CHECK_EQ(w.state, W_PARKED);
  CHECK_EQ(w.stats.parks, 1);
  CHECK_EQ(win_in_use(&w), 1);         /* only the block under the send */
  CHECK_EQ(g_unmaps - unmaps, 3);
  CHECK_EQ(win_mapped(&w), B);
  CHECK(w.next <= B);                  /* back to where the request is */
  CHECK_EQ(claim_all(), 0);
  pass(30000);
  CHECK_EQ(claim_all(), 0);
  CHECK_EQ(w.state, W_PARKED);
  /* It reads again: the window runs on from the pinned block's end, and
     starts as carefully as a new one. */
  win_took(&w, a, (size_t)n, now);
  sync_actions();
  CHECK_EQ(w.state, W_RUN);
  CHECK_EQ(win_depth(&w), WIN_DEPTH_START);
  CHECK_EQ(claim(0), WIN_FETCH);
  CHECK_EQ(wk[0].job.first, B);
  CHECK_EQ(claim(1), WIN_SLEEP);       /* staggered again */
  CHECK_EQ(read_request(a) + 2 * MiB, G);
  invariants();
}

static void
test_close(void) {
  int a, b, i, aborts = 0, fetching;

  g_case = "close";
  start(100 * (uint64_t)G, G, 12, 12, 0);
  CHECK_EQ(enter(0, G - 1, &a), WIN_IN);
  now += 5000;
  claim_all();
  feed_all(MiB);
  CHECK_EQ(take(a, MiB), MiB);
  fetching = slots_in(S_FETCH);
  CHECK_EQ(fetching, 4);
  /* The installer closes its connection in the middle of a response. */
  leave(a, 0);
  finish(worker_of(0));
  CHECK_EQ(claim_all(), 0);            /* nothing new, at once */
  pass(WIN_ABORT_GRACE_MS - 250);
  CHECK_EQ(w.state, W_RUN);
  pass(250);
  CHECK_EQ(w.state, W_PARKED);
  for(i = 0; i < WIN_SLOTS_MAX; i++) {
    aborts += g_aborts[i];
  }
  CHECK_EQ(aborts, fetching - 1);      /* every connection is shut */
  feed_all(0);                         /* the workers let go */
  CHECK_EQ(active_workers(), 0);
  CHECK_EQ(win_in_use(&w), 4);         /* the bytes are kept for a moment */
  pass(WIN_CLOSE_FREE_MS - WIN_ABORT_GRACE_MS);
  CHECK_EQ(win_in_use(&w), 0);
  CHECK_EQ(win_mapped(&w), 0);
  CHECK(!g_dead);
  /* A request for the byte it stopped at still finds the window. */
  CHECK_EQ(enter(MiB, G - 1, &b), WIN_IN);
  CHECK_EQ(w.state, W_RUN);
  CHECK_EQ(read_request(b), G - MiB);
  leave(b, 0);
  pass(WIN_IDLE_FREE_MS);
  CHECK(g_dead);
  CHECK_EQ(w.state, W_DEAD);
  feed_all(0);                         /* the last workers let go */
  tick(250);
  CHECK_EQ(win_in_use(&w), 0);
  CHECK_EQ(win_mapped(&w), 0);

  /* The same, but the installer asks for the rest within the second:
     nothing is lost and nothing is aborted. */
  start(100 * (uint64_t)G, G, 12, 12, 0);
  memset(g_aborts, 0, sizeof(g_aborts));
  CHECK_EQ(enter(0, G - 1, &a), WIN_IN);
  now += 5000;
  claim_all();
  feed_all(MiB);
  CHECK_EQ(take(a, MiB), MiB);
  leave(a, 0);
  pass(WIN_ABORT_GRACE_MS - 250);
  CHECK_EQ(enter(MiB, G - 1, &b), WIN_IN);
  pass(3000);
  aborts = 0;
  for(i = 0; i < WIN_SLOTS_MAX; i++) {
    aborts += g_aborts[i];
  }
  CHECK_EQ(aborts, 0);
  CHECK_EQ(w.state, W_RUN);
  CHECK_EQ(w.stats.bytes_in, 4 * MiB);
  CHECK_EQ(read_request(b), G - MiB);
  CHECK_EQ(w.stats.jumps, 0);
  CHECK_EQ(w.stats.holes, 0);
  invariants();
}

static void
test_normal_end(void) {
  int a, i, aborts = 0;

  g_case = "normal end";
  start(100 * (uint64_t)G, G, 12, 12, 0);
  CHECK_EQ(enter(0, G - 1, &a), WIN_IN);
  now += 5000;
  CHECK_EQ(read_request(a), G);
  leave(a, 1);
  claim_all();                          /* it still fetches ahead */
  CHECK(active_workers() > 0);
  pass(WIN_GAP_MS - 250);
  CHECK_EQ(w.state, W_RUN);
  pass(250);
  CHECK_EQ(w.state, W_PARKED);
  for(i = 0; i < WIN_SLOTS_MAX; i++) {
    aborts += g_aborts[i];
  }
  CHECK(aborts > 0);
  feed_all(0);
  CHECK_EQ(active_workers(), 0);
  CHECK_EQ(claim_all(), 0);
  CHECK(win_in_use(&w) > 0);
  pass(WIN_IDLE_FREE_MS - WIN_GAP_MS - 250);
  CHECK(!g_dead);
  pass(250);
  CHECK(g_dead);
  CHECK_EQ(win_in_use(&w), 0);
  CHECK_EQ(win_mapped(&w), 0);
  CHECK_EQ(claim(0), WIN_EXIT);
}

static void
test_seek(void) {
  int a, b, c, i;
  uint64_t far = 40 * (uint64_t)G;

  g_case = "seek";
  start(100 * (uint64_t)G, G, 12, 12, 0);
  CHECK_EQ(enter(0, G - 1, &a), WIN_IN);
  now += 5000;
  claim_all();
  feed_all(B);
  /* Short and outside: beside the window, which is not touched. */
  CHECK_EQ(enter(far, far + WIN_SIDE_MAX - 1, &b), WIN_SMALL);
  /* The file's tail, read before the body. */
  CHECK_EQ(enter(100 * (uint64_t)G - 11 * MiB, 100 * (uint64_t)G - 1, &b),
           WIN_SMALL);
  /* Long and outside while a request is open: elsewhere. */
  CHECK_EQ(enter(far, far + G - 1, &b), WIN_ELSEWHERE);
  /* Backwards into bytes already delivered is outside as well. */
  CHECK_EQ(read_request(a), G);
  i = win_in_use(&w);
  CHECK_EQ(enter(0, 4 * MiB - 1, &b), WIN_ELSEWHERE);
  CHECK_EQ(win_in_use(&w), i);
  CHECK_EQ(w.stats.jumps, 0);
  leave(a, 1);
  /* Long and outside with no request open: the window moves there. */
  claim_all();
  CHECK_EQ(enter(far, far + G - 1, &b), WIN_JUMPED);
  CHECK_EQ(w.stats.jumps, 1);
  CHECK_EQ(live_slots(), 0);
  feed_all(0);
  CHECK_EQ(win_in_use(&w), 0);
  CHECK_EQ(w.next, far);
  CHECK_EQ(win_depth(&w), WIN_DEPTH_START);
  CHECK_EQ(read_request(b), G);
  leave(b, 1);
  CHECK_EQ(enter(0, 4 * MiB - 1, &c), WIN_JUMPED);
  CHECK_EQ(read_request(c), 4 * MiB);
  leave(c, 1);
  /* Four jumps within a minute: the installer does not read in order. */
  CHECK_EQ(enter(far, far + G - 1, &b), WIN_JUMPED);
  leave(b, 1);
  CHECK_EQ(w.state, W_RUN);
  CHECK_EQ(enter(0, G - 1, &b), WIN_GONE);
  CHECK_EQ(w.state, W_FAILED);
  CHECK_EQ(w.reason, WIN_R_JUMPS);

  /* Jumps a minute apart are not a pattern. */
  start(100 * (uint64_t)G, G, 12, 12, 0);
  CHECK_EQ(enter(0, G - 1, &a), WIN_IN);
  leave(a, 1);
  for(i = 1; i <= 6; i++) {
    now += WIN_JUMP_MS / 3 + 1000;
    CHECK_EQ(enter(i * 5 * (uint64_t)G, i * 5 * (uint64_t)G + G - 1, &a),
             WIN_JUMPED);
    leave(a, 1);
    now += 100;
    CHECK_EQ(enter(i * 5 * (uint64_t)G + G, i * 5 * (uint64_t)G + 2 * G - 1,
                   &a), WIN_IN);
    leave(a, 1);
  }
  CHECK_EQ(w.state, W_RUN);
}

static void
test_give_up(void) {
  int a;

  g_case = "give up";
  start(100 * (uint64_t)G, G, 4, 4, 0);
  CHECK_EQ(enter(0, G - 1, &a), WIN_IN);
  CHECK_EQ(claim(0), WIN_FETCH);
  CHECK_EQ(take(a, MiB), WIN_WAIT);
  /* Connections come and go, but no byte ever arrives. */
  while(now - w.any_byte_at < WIN_GIVE_UP_MS - 250 && w.state == W_RUN) {
    tick(250);
    if(wk[0].active) {
      feed(0, 0);
    }
    w.slot[wk[0].job.slot].tries = 0;
  }
  CHECK_EQ(w.state, W_RUN);
  tick(250);
  CHECK_EQ(w.state, W_FAILED);
  CHECK_EQ(w.reason, WIN_R_NETWORK);
  CHECK_EQ(take(a, MiB), WIN_FAILED);
}

static void
guard_run(uint32_t per_tick, int reader_slow) {
  win_cfg_t cfg;
  const uint8_t *data;
  int a, i, ticks;
  uint64_t pos = 0;

  memset(&cfg, 0, sizeof(cfg));
  for(i = 0; i < WIN_SLOTS_MAX; i++) {
    free(w.slot[i].data);
  }
  cfg.total = 1000 * (uint64_t)G;
  cfg.request = G;
  cfg.slots = cfg.workers = 12;
  cfg.guard_floor = 10000000;          /* 10 MB/s */
  now = 5000000;
  win_init(&w, &cfg, 0, now);
  memset(wk, 0, sizeof(wk));
  g_fill = 0;
  CHECK_EQ(enter(0, G - 1, &a), WIN_IN);
  for(ticks = 0; ticks < 4 * 70; ticks++) {
    long n;

    tick(250);
    claim_all();
    feed_all(per_tick);
    if(reader_slow) {
      /* The installer takes a little now and then; a send is always
         under way. */
      if(ticks % 8 == 0) {
        win_took(&w, a, 1000, now);
      }
      n = win_peek(&w, a, &data, 1000, now);
      (void)n;
    } else {
      while((n=take(a, 64 * MiB)) > 0) {
      }
      if(n == 0) {
        leave(a, 1);
        pos += G;
        CHECK_EQ(enter(pos, pos + G - 1, &a), WIN_IN);
        take(a, 64 * MiB);
      }
    }
  }
  g_fill = 1;
}

static void
test_rate_guard(void) {
  g_case = "rate guard";
  /* 12 connections at 100 KB per quarter second: 4.8 MB/s, and the
     installer takes all there is. */
  guard_run(100000, 0);
  CHECK_EQ(w.slow, 1);
  /* The same line, but the installer is the slow side. */
  guard_run(100000, 1);
  CHECK_EQ(w.slow, 0);
  /* A good line. */
  guard_run(MiB, 0);
  CHECK_EQ(w.slow, 0);
}

static void
test_edges(void) {
  int a, b;

  g_case = "edges";
  /* A request of one byte inside the window. */
  start(100 * (uint64_t)G, G, 4, 4, 0);
  CHECK_EQ(enter(0, G - 1, &a), WIN_IN);
  CHECK_EQ(enter(5, 5, &b), WIN_IN);
  CHECK_EQ(read_request(b), 1);
  leave(b, 1);
  CHECK_EQ(read_request(a), G);
  leave(a, 1);

  /* A file smaller than one block, asked for in one request. */
  start(3 * MiB + 1, 3 * MiB + 1, 4, 4, 0);
  CHECK_EQ(enter(0, 3 * MiB, &a), WIN_IN);
  CHECK_EQ(read_request(a), 3 * MiB + 1);
  leave(a, 1);
  CHECK_EQ(w.next, 3 * MiB + 1);
  CHECK_EQ(win_in_use(&w), 0);

  /* The last request of a file ends at its last byte. */
  start(2 * (uint64_t)G + 100, G, 4, 4, G);
  CHECK_EQ(enter(G, 2 * G - 1, &a), WIN_IN);
  CHECK_EQ(enter(2 * G, 2 * G + 99, &b), WIN_IN);
  CHECK_EQ(read_request(a), G);
  CHECK_EQ(read_request(b), 100);
  CHECK_EQ(w.block, B);                /* the short one did not move the grid */

  /* The smallest window: two slots, two workers. */
  start(4 * (uint64_t)G, G, 2, 2, 0);
  {
    uint64_t pos, got = 0;

    for(pos = 0; pos < 4 * (uint64_t)G; pos += G) {
      CHECK_EQ(enter(pos, pos + G - 1, &a), WIN_IN);
      got += read_request(a);
      leave(a, 1);
      CHECK(win_in_use(&w) <= 2);
    }
    CHECK_EQ(got, 4 * (uint64_t)G);
  }
  /* Requests the window cannot be asked for. */
  CHECK_EQ(enter(5, 4, &a), WIN_GONE);
  CHECK_EQ(enter(0, 4 * (uint64_t)G, &a), WIN_GONE);
}

static void
test_grid(void) {
  uint64_t body = 7 * MiB, ps5 = 18 * MiB, total = 50 * (uint64_t)G + 12345;
  int a, b, i;

  g_case = "grid";
  /* A PS4 package: the window starts at the first 16 MiB request, which
     begins at 7 MiB. Every block is 8 MiB and none straddles a request. */
  start(total, G, 12, 12, body);
  CHECK_EQ(enter(body, body + G - 1, &a), WIN_IN);
  CHECK_EQ(enter(body + G, body + 2 * G - 1, &b), WIN_IN);
  now += 5000;
  claim_all();
  for(i = 0; i < WIN_SLOTS_MAX; i++) {
    if(w.slot[i].state != S_FREE) {
      CHECK_EQ(w.slot[i].size, B);
      CHECK_EQ((w.slot[i].first - body) % B, 0);
    }
  }
  CHECK_EQ(w.stats.regrids, 0);

  /* A PS5 package: 18 MiB requests give 9 MiB blocks. */
  start(total, ps5, 12, 12, 0);
  CHECK_EQ(w.block, 9 * MiB);

  /* After a restart the first request is the rest of one (5 MiB short):
     the next one, a whole request, sets the grid, with one odd block at
     most. */
  start(total, G - 5 * MiB, 12, 12, 5 * MiB);
  CHECK_EQ(enter(5 * MiB, G - 1, &a), WIN_IN);
  CHECK_EQ(w.block, (G - 5 * MiB) / 2);
  now += 5000;
  claim_all();
  CHECK_EQ(enter(G, 2 * G - 1, &b), WIN_IN);
  CHECK_EQ(w.stats.regrids, 1);
  CHECK_EQ(w.block, B);
  CHECK_EQ(w.anchor, G);
  feed_all(B);
  CHECK_EQ(read_request(a), G - 5 * MiB);
  leave(a, 1);
  CHECK_EQ(read_request(b), G);
  leave(b, 1);
  CHECK_EQ(enter(2 * G, 3 * G - 1, &a), WIN_IN);
  CHECK_EQ(read_request(a), G);
  CHECK_EQ(w.stats.regrids, 1);
  /* From the new grid on, blocks lie on it. */
  claim_all();
  for(i = 0; i < WIN_SLOTS_MAX; i++) {
    if(w.slot[i].state != S_FREE && w.slot[i].first >= 4 * (uint64_t)G) {
      CHECK_EQ(w.slot[i].size, B);
      CHECK_EQ(w.slot[i].first % B, 0);
    }
  }
  /* The rest of a request cut short lies on the grid: no new grid. */
  leave(a, 1);
  CHECK_EQ(enter(3 * G, 4 * G - 1, &a), WIN_IN);
  feed_all(B);
  CHECK_EQ(take(a, 3 * MiB), 3 * MiB);
  leave(a, 0);
  CHECK_EQ(enter(3 * G + 3 * MiB, 4 * G - 1, &a), WIN_IN);
  CHECK_EQ(w.stats.regrids, 1);
  CHECK_EQ(w.block, B);

  /* The same when the whole request arrives before any block was cut:
     the grid then also holds for the bytes before its anchor. */
  start(total, G - 5 * MiB, 12, 12, 5 * MiB);
  CHECK_EQ(enter(5 * MiB, G - 1, &a), WIN_IN);
  CHECK_EQ(enter(G, 2 * G - 1, &b), WIN_IN);
  CHECK_EQ(w.anchor, G);
  now += 5000;
  claim_all();
  CHECK_EQ(win_in_use(&w), 12);
  for(i = 0; i < WIN_SLOTS_MAX; i++) {
    if(w.slot[i].first == 5 * MiB) {
      CHECK_EQ(w.slot[i].size, 3 * MiB);   /* up to the boundary at 8 MiB */
    } else {
      CHECK_EQ(w.slot[i].size, B);
      CHECK_EQ(w.slot[i].first % B, 0);
    }
  }
  feed_all(B);
  CHECK_EQ(read_request(a), G - 5 * MiB);
  CHECK_EQ(read_request(b), G);
  invariants();

  /* One long request for the rest of a large file: blocks of at most
     WIN_BLOCK_MAX. */
  start(40 * (uint64_t)G, 40 * (uint64_t)G - 1000, 12, 12, 1000);
  CHECK(w.block <= WIN_BLOCK_MAX && w.block > WIN_BLOCK_MAX / 2);
  CHECK_EQ(enter(1000, 40 * (uint64_t)G - 1, &a), WIN_IN);
  CHECK_EQ(read_request(a), 40 * (uint64_t)G - 1000);
  invariants();
}

/* Findings of the review of 0.7.0. */

static void
test_abort_on_the_last_read(void) {
  int a, i, slot;

  g_case = "abort on the last read";
  start(100 * (uint64_t)G, G, 4, 4, 0);
  CHECK_EQ(enter(0, G - 1, &a), WIN_IN);
  CHECK_EQ(claim(0), WIN_FETCH);
  slot = wk[0].job.slot;
  win_alive(&w, slot, now);
  /* The connection is given up as stalled while its last bytes are on
     their way in. */
  pass(WIN_STALL_MS);
  CHECK_EQ(g_aborts[slot], 1);
  CHECK(feed(0, B) & WIN_FED_STOP);
  CHECK_EQ(w.slot[slot].filled, B);
  end(0, SRC_ABORTED);
  /* The block has all its bytes: it is complete, and nobody asks the
     server for an empty range. */
  CHECK_EQ(w.slot[slot].state, S_DONE);
  for(i = 0; i < 4; i++) {
    if(claim(i) == WIN_FETCH) {
      CHECK(wk[i].job.slot != slot);
    }
  }
  CHECK_EQ(w.poisoned, 0);
  CHECK_EQ(take(a, 16 * MiB), B);
  /* The same when the attempt is reported as a failure. */
  now += 1000;
  i = worker_of(B);
  CHECK(i >= 0);
  slot = wk[i].job.slot;
  feed(i, B);
  end(i, SRC_RETRY);
  CHECK_EQ(w.slot[slot].state, S_DONE);
  CHECK_EQ(take(a, 16 * MiB), B);
  CHECK_EQ(take(a, 16 * MiB), 0);
  invariants();
}

static void
test_cursor_skip_near_zero(void) {
  int a, b, c;

  g_case = "cursor skip near the file's start";
  start(100 * (uint64_t)G, G, 12, 12, 0);
  CHECK_EQ(enter(0, G - 1, &a), WIN_IN);
  /* A whole request that starts at byte 1000 moves the grid there. */
  CHECK_EQ(enter(1000, G + 999, &b), WIN_IN);
  CHECK_EQ(w.anchor, 1000);
  leave(a, 1);
  /* The lowest request now starts below the grid's anchor, within less
     than a block of the file's start. */
  CHECK_EQ(enter(500, 999, &c), WIN_IN);
  now += 5000;
  CHECK_EQ(claim(0), WIN_FETCH);
  CHECK(w.next <= w.total);
  CHECK_EQ(wk[0].job.first, 0);
  finish(0);
  CHECK_EQ(read_request(c), 500);
  leave(c, 1);
  CHECK_EQ(read_request(b), G);
  CHECK_EQ(w.stats.holes, 0);
  invariants();
}

static void
test_overlapping_requests(void) {
  int a, b;

  g_case = "overlapping requests";
  start(100 * (uint64_t)G, G, 12, 12, 0);
  CHECK_EQ(enter(0, G - 1, &a), WIN_IN);
  now += 5000;
  claim_all();
  feed_all(B);
  CHECK_EQ(take(a, MiB), MiB);
  /* Another request for the second half of the first one reads all of
     its block. The first request still needs that block. */
  CHECK_EQ(enter(B, G - 1, &b), WIN_IN);
  CHECK_EQ(read_request(b), B);
  leave(b, 1);
  CHECK(slots_in(S_DONE) >= 2);
  CHECK_EQ(read_request(a), G - MiB);
  CHECK_EQ(w.stats.holes, 0);
  leave(a, 1);
  /* The same bytes read twice are not two blocks' worth of delivery: the
     block after them stays until it was really delivered. */
  CHECK_EQ(enter(G, G + 4 * MiB - 1, &a), WIN_IN);
  CHECK_EQ(read_request(a), 4 * MiB);
  leave(a, 1);
  CHECK_EQ(enter(G, G + 4 * MiB - 1, &a), WIN_IN);
  CHECK_EQ(read_request(a), 4 * MiB);
  leave(a, 1);
  CHECK_EQ(enter(G, 2 * G - 1, &a), WIN_IN);
  CHECK_EQ(read_request(a), G);
  CHECK_EQ(w.stats.holes, 0);
  invariants();
}

static void
test_pause_with_one_lane_waiting(void) {
  const uint8_t *data;
  int a, b, i;

  g_case = "pause, one lane waiting";
  start(100 * (uint64_t)G, G, 4, 4, 0);
  CHECK_EQ(enter(0, G - 1, &a), WIN_IN);
  CHECK_EQ(enter(G, 2 * G - 1, &b), WIN_IN);
  now += 1000;
  claim_all();
  feed_all(B);
  /* One lane hangs in a send; the other has read all the window may
     hold beyond it and waits. The installer has stopped reading. */
  CHECK_EQ(win_peek(&w, a, &data, MiB, now), MiB);
  CHECK_EQ(read_request(b), G);
  leave(b, 1);
  CHECK_EQ(enter(2 * G, 3 * G - 1, &b), WIN_IN);
  CHECK_EQ(take(b, MiB), WIN_WAIT);
  for(i = 0; i < 4 * 9; i++) {
    tick(250);
    claim_all();
    feed_all(B);
    CHECK_EQ(take(b, MiB), WIN_WAIT);
  }
  CHECK_EQ(w.state, W_RUN);
  /* Ten seconds without a byte taken: parked, whatever the other lane
     waits for. Only the block under the hanging send stays. */
  pass(1500);
  CHECK_EQ(w.state, W_PARKED);
  CHECK_EQ(w.stats.parks, 1);
  CHECK_EQ(win_in_use(&w), 1);
  CHECK_EQ(win_mapped(&w), B);
  pass(60000);
  CHECK_EQ(w.state, W_PARKED);
  CHECK_EQ(w.slow, 0);
  /* The send returns: both lanes go on. */
  win_took(&w, a, MiB, now);
  sync_actions();
  CHECK_EQ(w.state, W_RUN);
  CHECK_EQ(read_request(a), G - MiB);
  leave(a, 1);
  CHECK_EQ(read_request(b), G);
  CHECK_EQ(w.stats.holes, 0);

  /* The hanging send ends in an error instead (its timeout): the lane
     that waits is not left waiting for ever. */
  start(100 * (uint64_t)G, G, 4, 4, 0);
  CHECK_EQ(enter(0, G - 1, &a), WIN_IN);
  CHECK_EQ(enter(G, 2 * G - 1, &b), WIN_IN);
  now += 1000;
  claim_all();
  feed_all(B);
  CHECK_EQ(win_peek(&w, a, &data, MiB, now), MiB);
  CHECK_EQ(read_request(b), G);
  leave(b, 1);
  CHECK_EQ(enter(2 * G, 3 * G - 1, &b), WIN_IN);
  CHECK_EQ(take(b, MiB), WIN_WAIT);
  pass(WIN_PARK_MS + 500);
  CHECK_EQ(w.state, W_PARKED);
  win_took(&w, a, 0, now);
  leave(a, 0);
  pass(500);
  CHECK_EQ(w.state, W_RUN);
  CHECK_EQ(read_request(b), G);
  invariants();
}

static void
test_two_pinned_blocks_stay_when_parked(void) {
  const uint8_t *da, *db;
  int a, b;
  long na, nb;

  g_case = "park keeps the blocks under both sends";
  start(100 * (uint64_t)G, G, 12, 12, 0);
  CHECK_EQ(enter(0, G - 1, &a), WIN_IN);
  CHECK_EQ(enter(G, 2 * G - 1, &b), WIN_IN);
  now += 5000;
  claim_all();
  feed_all(B);
  na = win_peek(&w, a, &da, MiB, now);
  nb = win_peek(&w, b, &db, MiB, now);
  pass(WIN_PARK_MS);
  CHECK_EQ(w.state, W_PARKED);
  CHECK_EQ(win_in_use(&w), 2);          /* blocks 0 and 2 */
  CHECK_EQ(live_slots(), 2);
  CHECK_EQ(win_mapped(&w), 2 * (uint64_t)B);
  win_took(&w, b, (size_t)nb, now);
  win_took(&w, a, (size_t)na, now);
  sync_actions();
  CHECK_EQ(w.state, W_RUN);
  /* Neither block is fetched again: the cursor passes over them. */
  now += 5000;
  claim_all();
  CHECK(worker_of(0) < 0 && worker_of(2 * (uint64_t)B) < 0);
  CHECK(worker_of(B) >= 0 && worker_of(3 * (uint64_t)B) >= 0);
  CHECK_EQ(read_request(a), G - MiB);
  leave(a, 1);
  CHECK_EQ(read_request(b), G - MiB);
  CHECK_EQ(w.stats.holes, 0);
  invariants();
}

static void
test_huge_sizes(void) {
  win_cfg_t cfg;
  int a, i;

  g_case = "huge sizes";
  for(i = 0; i < WIN_SLOTS_MAX; i++) {
    free(w.slot[i].data);
  }
  memset(&cfg, 0, sizeof(cfg));
  cfg.total = UINT64_MAX;
  cfg.request = UINT64_MAX - 5;
  cfg.slots = cfg.workers = 4;
  now = 1000000;
  win_init(&w, &cfg, 0, now);
  memset(wk, 0, sizeof(wk));
  CHECK(w.block > 0 && w.block <= WIN_BLOCK_MAX);
  CHECK_EQ(enter(0, UINT64_MAX - 6, &a), WIN_IN);
  CHECK(w.block > 0 && w.block <= WIN_BLOCK_MAX);
  CHECK_EQ(claim(0), WIN_FETCH);
  CHECK(wk[0].job.size > 0 && wk[0].job.size <= WIN_BLOCK_MAX);
  /* A request of an odd length: its halves add up. */
  start(100 * (uint64_t)G, G + 1, 4, 4, 0);
  CHECK_EQ(w.block, B + 1);
  CHECK_EQ(enter(0, G, &a), WIN_IN);
  CHECK_EQ(read_request(a), G + 1);
}

static void
test_no_memory(void) {
  int a, i;

  g_case = "no memory";
  start(100 * (uint64_t)G, G, 12, 12, 0);
  CHECK_EQ(enter(0, G - 1, &a), WIN_IN);
  CHECK_EQ(enter(G, 2 * G - 1, &i), WIN_IN);
  leave(i, 1);
  now += 5000;
  CHECK_EQ(claim_all(), 12);
  /* Three buffers could be mapped, the others not. */
  for(i = 3; i < 12; i++) {
    win_slot_t *s = &w.slot[wk[i].job.slot];

    free(s->data);
    win_set_buffer(&w, wk[i].job.slot, NULL, 0);
    end(i, SRC_NOMEM);
  }
  /* The window goes on with what it has: the blocks that got no buffer
     are cut again later, within three slots. */
  CHECK_EQ(w.state, W_RUN);
  CHECK_EQ(win_slot_limit(&w), 3);
  CHECK_EQ(win_in_use(&w), 3);
  CHECK_EQ(w.next, 3 * (uint64_t)B);
  CHECK_EQ(claim_all(), 0);
  for(i = 0; i < 6; i++) {
    CHECK_EQ(read_request(a), G);
    leave(a, 1);
    CHECK(win_in_use(&w) <= 3);
    CHECK(win_mapped(&w) <= 3 * (uint64_t)B);
    CHECK_EQ(enter((uint64_t)(i + 1) * G, (uint64_t)(i + 2) * G - 1, &a),
             WIN_IN);
  }
  CHECK_EQ(w.state, W_RUN);
  /* The budget of all windows is used up for a moment: the block waits,
     and that is nobody's failure. */
  start(100 * (uint64_t)G, G, 4, 4, 0);
  CHECK_EQ(enter(0, G - 1, &a), WIN_IN);
  CHECK_EQ(claim(0), WIN_FETCH);
  for(i = 0; i < 40; i++) {
    end(0, SRC_BUSY);
    CHECK_EQ(w.state, W_RUN);
    CHECK_EQ(win_slot_limit(&w), 4);
    now += 300;
    CHECK_EQ(claim(0), WIN_FETCH);
    CHECK_EQ(wk[0].job.first, 0);
  }
  finish(0);
  CHECK_EQ(take(a, 16 * MiB), B);
}

static void
test_share_drops_at_once(void) {
  int a, r, i;

  g_case = "a smaller share frees memory at once";
  start(100 * (uint64_t)G, G, 12, 12, 0);
  CHECK_EQ(enter(0, G - 1, &a), WIN_IN);
  CHECK_EQ(enter(G, 2 * G - 1, &r), WIN_IN);
  now += 5000;
  CHECK_EQ(claim_all(), 12);
  for(i = 0; i < 12; i++) {
    finish(i);
  }
  CHECK_EQ(take(a, MiB), MiB);
  CHECK_EQ(win_mapped(&w), 12 * (uint64_t)B);
  /* A second window starts: the highest blocks go now, not when the
     installer has read them, and the cursor goes back for them. */
  win_share(&w, 6, 6);
  sync_actions();
  CHECK_EQ(win_in_use(&w), 6);
  CHECK_EQ(win_mapped(&w), 6 * (uint64_t)B);
  CHECK_EQ(w.next, 6 * (uint64_t)B);
  CHECK_EQ(claim_all(), 0);
  /* Four windows: three each. A block a request is sending from stays,
     and so does the lowest. */
  win_share(&w, 3, 3);
  sync_actions();
  CHECK_EQ(win_in_use(&w), 3);
  CHECK_EQ(win_mapped(&w), 3 * (uint64_t)B);
  CHECK_EQ(w.next, 3 * (uint64_t)B);
  CHECK_EQ(read_request(a), G - MiB);
  leave(a, 1);
  CHECK_EQ(read_request(r), G);
  leave(r, 1);
  CHECK(win_mapped(&w) <= 3 * (uint64_t)B);
  CHECK_EQ(w.stats.holes, 0);
  /* The other windows end: back to twelve. */
  CHECK_EQ(enter(2 * G, 3 * G - 1, &a), WIN_IN);
  win_share(&w, 12, 12);
  CHECK(claim_all() >= 9);
  CHECK_EQ(win_in_use(&w), 12);
  /* A buffer larger than the blocks are now is not kept. */
  start(100 * (uint64_t)G, 2 * G, 4, 4, 0);
  CHECK_EQ(enter(0, 2 * G - 1, &a), WIN_IN);
  now += 5000;
  CHECK_EQ(claim_all(), 4);
  CHECK_EQ(w.block, G);
  feed_all(G);
  CHECK_EQ(read_request(a), 2 * G);
  leave(a, 1);
  CHECK_EQ(enter(2 * G, 3 * G - 1, &a), WIN_IN);   /* requests of 16 MiB now */
  CHECK_EQ(w.block, B);
  CHECK_EQ(read_request(a), G);
  leave(a, 1);
  tick(0);
  for(i = 0; i < WIN_SLOTS_MAX; i++) {
    if(w.slot[i].state == S_FREE && w.slot[i].data) {
      CHECK(w.slot[i].cap <= B);
    }
  }
  invariants();
}

static void
test_second_lane_first(void) {
  int a, b, i;

  g_case = "the second lane's request arrives first";
  /* The installer's two first requests are under way at the same time;
     the one for the second 16 MiB reaches blep first and starts the
     window there. The one for the first 16 MiB belongs to the window as
     well: the cursor goes back for it. */
  start(100 * (uint64_t)G, G, 12, 12, G);
  CHECK_EQ(enter(G, 2 * G - 1, &b), WIN_IN);
  CHECK_EQ(claim(0), WIN_FETCH);
  CHECK_EQ(wk[0].job.first, G);
  CHECK_EQ(enter(0, G - 1, &a), WIN_IN);
  CHECK_EQ(w.stats.jumps, 0);
  now += 5000;
  claim_all();
  CHECK(worker_of(0) >= 0 && worker_of(B) >= 0);
  for(i = 0; i < WIN_SLOTS_MAX; i++) {
    if(w.slot[i].state != S_FREE) {
      CHECK_EQ(w.slot[i].size, B);
      CHECK_EQ(w.slot[i].first % B, 0);
    }
  }
  feed_all(B);
  CHECK_EQ(read_request(a), G);
  leave(a, 1);
  CHECK_EQ(read_request(b), G);
  leave(b, 1);
  CHECK_EQ(enter(2 * G, 3 * G - 1, &a), WIN_IN);
  CHECK_EQ(read_request(a), G);
  CHECK_EQ(w.stats.holes + w.stats.regrids, 0);
  CHECK_EQ(w.stats.bytes_out, 3 * (uint64_t)G);
  /* Further back than one request is somewhere else, as before. */
  start(100 * (uint64_t)G, G, 12, 12, 10 * (uint64_t)G);
  CHECK_EQ(enter(10 * (uint64_t)G, 11 * (uint64_t)G - 1, &b), WIN_IN);
  CHECK_EQ(enter(8 * (uint64_t)G, 9 * (uint64_t)G - 1, &a), WIN_ELSEWHERE);
  CHECK_EQ(enter(9 * (uint64_t)G - 5, 9 * (uint64_t)G + 100, &a), WIN_SMALL);
  invariants();
}

/* A seeded generator, so a failure can be replayed. */
static uint64_t g_seed;
static uint64_t g_walk_steps, g_walk_bytes, g_walk_parks, g_walk_jumps,
                g_walk_failed, g_walk_holes;

static uint32_t
rnd(uint32_t n) {
  g_seed = g_seed * 6364136223846793005ULL + 1442695040888963407ULL;
  return (uint32_t)(g_seed >> 33) % n;
}

static void
random_walk(uint64_t seed, int steps) {
  uint64_t total = 60 * (uint64_t)G + 777, next_request = 0;
  struct {
    int open, reader, pinned;
    uint64_t pos, last;
    long peeked;
  } rd[3];
  int step, i, max_in_use = 0;

  g_seed = seed;
  g_fill = 0;
  start(total, G, 4 + (int)rnd(9), 2 + (int)rnd(11), 0);
  if(seed % 3 == 0) {
    next_request = 1 + rnd(4096);   /* a grid that starts off zero */
  }
  memset(rd, 0, sizeof(rd));
  for(step = 0; step < steps && w.state != W_DEAD; step++) {
    uint32_t what = rnd(100);
    int k = (int)rnd(3);

    now += rnd(40);
    if(what < 30) {                         /* workers ask for work */
      claim((int)rnd(WIN_WORKERS_MAX));
    } else if(what < 55) {                  /* bytes arrive */
      i = (int)rnd(WIN_WORKERS_MAX);
      if(wk[i].active) {
        int rc = feed(i, rnd(3 * MiB));

        if(rc & WIN_FED_STOP) {
          end(i, SRC_ABORTED);
        } else if(wk[i].off == wk[i].job.size) {
          end(i, SRC_OK);
        }
      }
    } else if(what < 60) {                  /* a connection fails */
      i = (int)rnd(WIN_WORKERS_MAX);
      if(wk[i].active) {
        uint32_t r = rnd(60);

        if(r == 1) {
          /* no buffer could be mapped */
          win_slot_t *s = &w.slot[wk[i].job.slot];

          if(s->filled || s->pins) {
            r = 2;
          } else {
            free(s->data);
            win_set_buffer(&w, wk[i].job.slot, NULL, 0);
          }
        }
        end(i, r == 0 ? SRC_FEWER : r == 1 ? SRC_NOMEM : r < 6 ? SRC_BUSY :
            r < 12 ? SRC_ABORTED : SRC_RETRY);
      }
    } else if(what < 85) {                  /* the installer reads */
      if(rd[k].open && !rd[k].pinned) {
        const uint8_t *data;
        uint64_t pos = win_pos(&w, rd[k].reader);
        long n = win_peek(&w, rd[k].reader, &data, 1 + rnd(2 * MiB), now);

        CHECK_EQ(pos, rd[k].pos);
        if(n > 0) {
          win_slot_t *s = &w.slot[w.reader[rd[k].reader].slot];

          /* Every delivered byte carries its own offset. */
          CHECK(pos >= s->first && pos + (uint64_t)n <= s->first + s->filled);
          CHECK(data == s->data + (pos - s->first));
          CHECK(pos + (uint64_t)n - 1 <= rd[k].last);
          rd[k].pinned = 1;
          rd[k].peeked = n;
        } else if(n == 0) {
          CHECK_EQ(pos, rd[k].last + 1);
          leave(rd[k].reader, 1);
          rd[k].open = 0;
        } else if(n != WIN_WAIT) {
          leave(rd[k].reader, 0);           /* a hole or a failure */
          rd[k].open = 0;
        }
      } else if(rd[k].open) {
        /* The send returns: all of it, or the connection broke. */
        size_t sent = rnd(10) ? (size_t)rd[k].peeked : 0;

        CHECK(w.slot[w.reader[rd[k].reader].slot].data != NULL);
        win_took(&w, rd[k].reader, sent, now);
        rd[k].pos += sent;
        rd[k].pinned = 0;
        if(!sent) {
          leave(rd[k].reader, 0);
          rd[k].open = 0;
        }
      }
    } else if(what < 93) {                  /* a new request */
      if(!rd[k].open) {
        uint64_t first = next_request, last;
        uint32_t how = rnd(20);
        int rc;

        if(how == 3) {
          first = next_request > 4096 ? next_request - rnd(4096) :
                  rnd(4096);                /* off the grid, near it */
        } else if(how == 4 || how == 5) {
          /* a short one just below the grid's anchor, which may be near
             the file's start */
          first = w.anchor > 3000 ? w.anchor - 1 - rnd(3000) : rnd(1000);
        } else if(how == 0 && !rnd(4)) {
          first = (uint64_t)rnd(60) * G;    /* somewhere else */
        } else if(how == 1 && rd[k].pos && rd[k].pos <= rd[k].last) {
          first = rd[k].pos;                /* the rest of a cut request */
        }
        if(first >= total) {
          first = 0;
        }
        last = how == 1 ? rd[k].last : first + G - 1;
        if(how == 2 || how == 4 || how == 5) {
          last = first + rnd(2 * MiB);
        }
        if(last >= total) {
          last = total - 1;
        }
        if(last < first) {
          last = first;
        }
        rc = enter(first, last, &rd[k].reader);
        if(rc == WIN_IN || rc == WIN_JUMPED) {
          rd[k].open = 1;
          rd[k].pinned = 0;
          rd[k].pos = first;
          rd[k].last = last;
          if(how > 5) {
            next_request = last + 1;
          }
          if(rc == WIN_JUMPED) {
            /* Readers of the old place are gone with it. */
            for(i = 0; i < 3; i++) {
              CHECK(i == k || !rd[i].open);
            }
            next_request = last + 1;
          }
        }
      }
    } else if(what < 95) {                  /* the installer closes */
      if(rd[k].open && !rd[k].pinned) {
        leave(rd[k].reader, 0);
        rd[k].open = 0;
      }
    } else if(what < 96) {                  /* the budget changes */
      int n = 2 + (int)rnd(11);

      win_share(&w, n, n);
      sync_actions();
    } else {                                /* time passes */
      tick(rnd(50) ? rnd(300) : 1000 + rnd(12000));
    }
    if(w.state >= W_FAILED) {
      /* A failed window is over: its requests end. */
      for(i = 0; i < 3; i++) {
        if(rd[i].open) {
          if(rd[i].pinned) {
            win_took(&w, rd[i].reader, 0, now);
          }
          leave(rd[i].reader, 0);
          rd[i].open = 0;
        }
      }
      for(i = 0; i < WIN_WORKERS_MAX; i++) {
        if(wk[i].active) {
          end(i, SRC_ABORTED);
        }
      }
      tick(250);
      CHECK_EQ(w.state, W_DEAD);
      CHECK_EQ(win_in_use(&w), 0);
      CHECK_EQ(win_mapped(&w), 0);
      break;
    }
    invariants();
    CHECK(w.next <= w.total);
    /* Never more blocks than the window was given. */
    if(win_in_use(&w) > max_in_use) {
      max_in_use = win_in_use(&w);
    }
    CHECK(win_in_use(&w) <= WIN_SLOTS_MAX);
    CHECK(live_slots() <= 12);
  }
  (void)max_in_use;
  g_walk_steps += (uint64_t)step;
  g_walk_bytes += w.stats.bytes_out;
  g_walk_parks += w.stats.parks;
  g_walk_jumps += w.stats.jumps;
  g_walk_holes += w.stats.holes;
  g_walk_failed += w.state >= W_FAILED;
  g_fill = 1;
}

static void
test_random_walk(void) {
  static char name[64];
  uint64_t seed;
  int before = g_failed;

  for(seed = 1; seed <= 40 && g_failed == before; seed++) {
    snprintf(name, sizeof(name), "random walk, seed %llu",
             (unsigned long long)seed);
    g_case = name;
    random_walk(seed, 10000);
  }
  printf("random walks: %llu steps, %llu MiB delivered, %llu parks, "
         "%llu jumps, %llu holes, %llu windows failed\n",
         (unsigned long long)g_walk_steps,
         (unsigned long long)(g_walk_bytes >> 20),
         (unsigned long long)g_walk_parks, (unsigned long long)g_walk_jumps,
         (unsigned long long)g_walk_holes,
         (unsigned long long)g_walk_failed);
}

/* A walk that only does what a healthy install does, to see that the
   whole file arrives and nothing is fetched twice. */
static void
test_steady_walk(void) {
  uint64_t total = 30 * (uint64_t)G + 99, next_request = 0, got = 0;
  struct {
    int open, reader;
  } rd[2] = { { 0, 0 }, { 0, 0 } };
  int steps = 0, k;

  g_case = "steady walk";
  g_seed = 7;
  g_fill = 0;
  start(total, G, 12, 12, 0);
  while(got < total && steps++ < 2000000) {
    now += 5;
    claim((int)rnd(WIN_WORKERS_MAX));
    feed_all(rnd(200000));
    for(k = 0; k < 2; k++) {
      long n;

      if(!rd[k].open && next_request < total) {
        uint64_t last = next_request + G - 1 < total - 1 ?
                        next_request + G - 1 : total - 1;

        CHECK_EQ(enter(next_request, last, &rd[k].reader), WIN_IN);
        rd[k].open = 1;
        next_request = last + 1;
      }
      if(rd[k].open) {
        n = take(rd[k].reader, 1 + rnd(MiB));
        if(n > 0) {
          got += (uint64_t)n;
        } else if(n == 0) {
          leave(rd[k].reader, 1);
          rd[k].open = 0;
        } else {
          CHECK_EQ(n, WIN_WAIT);
        }
      }
    }
    if(steps % 50 == 0) {
      tick(0);
    }
    CHECK(win_in_use(&w) <= 12);
    CHECK(win_mapped(&w) <= 12 * (uint64_t)B);
  }
  CHECK_EQ(got, total);
  CHECK_EQ(w.stats.bytes_in, total);       /* no byte was fetched twice */
  CHECK_EQ(w.stats.conns, 61);             /* one connection per block */
  CHECK_EQ(w.stats.retries + w.stats.stalls + w.stats.holes +
           w.stats.jumps + w.stats.parks + w.stats.regrids, 0);
  CHECK(w.stats.waits > 0);                /* it was held back by its slots */
  g_fill = 1;
}

int
main(void) {
  int i;

  test_in_order();
  test_bound();
  test_depth();
  test_stagger();
  test_two_readers();
  test_out_of_order();
  test_skipped_block();
  test_stall();
  test_retry_count();
  test_rescue();
  test_fewer();
  test_fatal_ahead();
  test_pause();
  test_close();
  test_normal_end();
  test_seek();
  test_give_up();
  test_rate_guard();
  test_edges();
  test_grid();
  test_abort_on_the_last_read();
  test_cursor_skip_near_zero();
  test_overlapping_requests();
  test_pause_with_one_lane_waiting();
  test_two_pinned_blocks_stay_when_parked();
  test_huge_sizes();
  test_no_memory();
  test_share_drops_at_once();
  test_second_lane_first();
  test_steady_walk();
  test_random_walk();
  for(i = 0; i < WIN_SLOTS_MAX; i++) {
    free(w.slot[i].data);
  }
  printf("test_window: %d checks, %d failed\n", g_checks, g_failed);
  return g_failed ? 1 : 0;
}
