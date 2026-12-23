/* blep - window: see window.h.

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#include <stdio.h>
#include <string.h>

#include "window.h"

/* Why a slot's connection is shut down (win_slot_t.abort). Only a stall
   is the connection's own fault and counts as a failed try. */
enum { A_NONE, A_STALL, A_RESCUE, A_PARK, A_DROP };


/* ---- small helpers ------------------------------------------------------ */

static int
used(const win_slot_t *s) {
  return s->state != S_FREE;
}

int
win_in_use(const win_t *w) {
  int i, n = 0;

  for(i = 0; i < WIN_SLOTS_MAX; i++) {
    n += used(&w->slot[i]);
  }
  return n;
}

int
win_open_readers(const win_t *w) {
  int i, n = 0;

  for(i = 0; i < WIN_READERS_MAX; i++) {
    n += w->reader[i].state == R_OPEN;
  }
  return n;
}

int
win_allowed_workers(const win_t *w) {
  return w->workers < w->share_workers ? w->workers : w->share_workers;
}

int
win_slot_limit(const win_t *w) {
  return w->slots < w->share_slots ? w->slots : w->share_slots;
}

/* How many blocks may be held: more once the installer has shown that it
   reads on from where it was. */
int
win_depth(const win_t *w) {
  int limit = win_slot_limit(w);
  int depth = WIN_DEPTH_START + WIN_DEPTH_STEP * w->seq;

  return depth < limit ? depth : limit;
}

uint64_t
win_mapped(const win_t *w) {
  uint64_t n = 0;
  int i;

  for(i = 0; i < WIN_SLOTS_MAX; i++) {
    if(w->slot[i].data) {
      n += w->slot[i].cap;
    }
  }
  return n;
}

const char *
win_reason_text(int reason) {
  switch(reason) {
  case WIN_R_NETWORK: return "the connections failed";
  case WIN_R_REFUSED: return "the server refused the connections";
  case WIN_R_EXPIRED: return "the link no longer answers";
  case WIN_R_CHANGED: return "the server's answer changed";
  case WIN_R_MEMORY:  return "no memory";
  case WIN_R_JUMPS:   return "the installer does not read in order";
  }
  return "ended";
}

static int
mapped_count(const win_t *w) {
  int i, n = 0;

  for(i = 0; i < WIN_SLOTS_MAX; i++) {
    n += w->slot[i].data != NULL;
  }
  return n;
}

static void
set_error(win_t *w, const char *err) {
  if(err && err[0]) {
    snprintf(w->err, sizeof(w->err), "%s", err);
  }
}

/* The installer's requests are [anchor + k * grid, anchor + (k + 1) * grid);
   each is cut into WIN_PARTS blocks, more when they would be too large. */
static void
set_grid(win_t *w, uint64_t anchor, uint64_t len) {
  uint64_t parts = WIN_PARTS, block;

  if(!len) {
    len = WIN_REQUEST_MIN;
  }
  /* Rounded up, and written so that no length can overflow. */
  block = len / parts + (len % parts != 0);
  if(block > WIN_BLOCK_MAX) {
    parts = len / WIN_BLOCK_MAX + (len % WIN_BLOCK_MAX != 0);
    block = len / parts + (len % parts != 0);
  }
  w->anchor = anchor;
  w->grid = len;
  w->block = (uint32_t)block;
}

/* Where pos lies within its request of the grid, which also runs on
   before the anchor. */
static uint64_t
grid_offset(const win_t *w, uint64_t pos) {
  if(pos >= w->anchor) {
    return (pos - w->anchor) % w->grid;
  }
  return (w->grid - (w->anchor - pos) % w->grid) % w->grid;
}

/* The size of the block that starts at the cursor: up to the next block
   boundary of the grid, so no block straddles two installer requests. */
static uint32_t
cut_size(const win_t *w) {
  uint64_t off = grid_offset(w, w->next);
  uint64_t size = w->block - off % w->block;
  int i;

  if(size > w->grid - off) {
    size = w->grid - off;
  }
  if(size > w->total - w->next) {
    size = w->total - w->next;
  }
  /* The cursor may be below blocks that are held (it went back for one
     that was given up): never into them. */
  for(i = 0; i < WIN_SLOTS_MAX; i++) {
    const win_slot_t *s = &w->slot[i];

    if(s->state != S_FREE && !s->doomed && s->first > w->next &&
       s->first - w->next < size) {
      size = s->first - w->next;
    }
  }
  return (uint32_t)size;
}

/* 1 when the request [first, last] lies on the grid: it ends where a
   request of the installer ends and is no longer than one. */
static int
fits_grid(const win_t *w, uint64_t first, uint64_t last) {
  uint64_t end = last + 1;
  uint64_t d = end >= w->anchor ? (end - w->anchor) % w->grid :
                                  (w->anchor - end) % w->grid;

  return d == 0 && end - first <= w->grid;
}

/* The slot that holds byte pos, or NULL. */
static win_slot_t *
slot_at(win_t *w, uint64_t pos) {
  int i;

  for(i = 0; i < WIN_SLOTS_MAX; i++) {
    win_slot_t *s = &w->slot[i];

    if(used(s) && !s->doomed && pos >= s->first && pos - s->first < s->size) {
      return s;
    }
  }
  return NULL;
}

/* 1 when a request (or one cut short a moment ago) still has bytes of
   this block ahead of it: its remaining range [pos, last] meets the
   block. */
static int
reader_needs(const win_t *w, const win_slot_t *s) {
  int i;

  for(i = 0; i < WIN_READERS_MAX; i++) {
    const win_reader_t *r = &w->reader[i];

    if(r->state != R_NONE && r->pos <= r->last &&
       r->pos < s->first + s->size && r->last >= s->first) {
      return 1;
    }
  }
  return 0;
}

/* 1 when a request is at a byte of this block right now. */
static int
reader_inside(const win_t *w, const win_slot_t *s) {
  int i;

  for(i = 0; i < WIN_READERS_MAX; i++) {
    const win_reader_t *r = &w->reader[i];

    if(r->state != R_NONE && r->pos >= s->first &&
       r->pos - s->first < s->size) {
      return 1;
    }
  }
  return 0;
}

/* Bytes below this were delivered or skipped: nothing asks for them. */
static uint64_t
floor_pos(const win_t *w) {
  uint64_t low = 0;
  int i, any = 0;

  for(i = 0; i < WIN_READERS_MAX; i++) {
    const win_reader_t *r = &w->reader[i];

    if(r->state != R_NONE && (!any || r->pos < low)) {
      low = r->pos;
      any = 1;
    }
  }
  return any ? low : w->last_end;
}

/* The lowest byte still held, or the cursor when nothing is. */
static uint64_t
lowest_held(const win_t *w) {
  uint64_t low = w->next;
  int i;

  for(i = 0; i < WIN_SLOTS_MAX; i++) {
    const win_slot_t *s = &w->slot[i];

    if(used(s) && !s->doomed && s->first < low) {
      low = s->first;
    }
  }
  return low;
}

static void
slot_free(win_t *w, win_slot_t *s) {
  uint8_t *data = s->data;
  uint32_t cap = s->cap;

  memset(s, 0, sizeof(*s));
  s->data = data;
  s->cap = cap;
  s->worker = -1;
  w->wake = 1;
}

/* Gives a slot up: at once, or as soon as its worker and the requests
   sending from it have let go. */
static void
slot_drop(win_t *w, win_slot_t *s) {
  if(!used(s)) {
    return;
  }
  if(s->pins || s->worker >= 0) {
    s->doomed = 1;
    if(s->worker >= 0 && !s->abort) {
      s->abort = A_DROP;
    }
  } else {
    slot_free(w, s);
  }
}

static void
drop_all(win_t *w) {
  int i;

  for(i = 0; i < WIN_SLOTS_MAX; i++) {
    if(!w->slot[i].doomed) {
      slot_drop(w, &w->slot[i]);
    }
  }
}

/* Frees what the installer has received or skipped: a block no request
   has ahead of it any more, and that was delivered from its first byte to
   its last or lies below every request. */
static void
sweep(win_t *w) {
  uint64_t floor = floor_pos(w);
  int i;

  for(i = 0; i < WIN_SLOTS_MAX; i++) {
    win_slot_t *s = &w->slot[i];

    if(!used(s) || s->doomed || s->pins || reader_needs(w, s)) {
      continue;
    }
    if((s->state == S_DONE && s->taken >= s->size) ||
       s->first + s->size - 1 < floor) {
      slot_drop(w, s);
    }
  }
}

/* Marks the buffers nobody needs: all free ones while the window does not
   run or has cut its last block, else those above its share. */
static void
trim(win_t *w) {
  int over = mapped_count(w) - win_slot_limit(w);
  int all = w->state != W_RUN || w->next >= w->total;
  int i;

  for(i = 0; i < WIN_SLOTS_MAX; i++) {
    win_slot_t *s = &w->slot[i];

    if(used(s) || !s->data || s->unmap) {
      continue;
    }
    if(all || over > 0 || s->cap > w->block) {
      s->unmap = 1;
      over--;
    }
  }
}

static void
fail(win_t *w, int reason, const char *err) {
  if(w->state >= W_FAILED) {
    return;
  }
  w->state = W_FAILED;
  w->reason = (uint8_t)reason;
  set_error(w, err);
  if(!w->err[0]) {
    set_error(w, win_reason_text(reason));
  }
  drop_all(w);
  w->wake = 1;
}

static void
resume(win_t *w, int64_t now) {
  int i;

  w->state = W_RUN;
  w->dropped = 0;
  w->seq = 0;
  w->started_at = w->took_at = w->any_byte_at = now;
  w->guard_at = 0;
  for(i = 0; i < WIN_SLOTS_MAX; i++) {
    if(w->slot[i].state == S_WAIT) {
      w->slot[i].retry_at = now;
    }
  }
  w->wake = 1;
}

/* Stops fetching. With drop, the installer has stopped reading: every
   block no request is sending from is given up, and the cursor goes back
   to the lowest byte a request is at (it passes over the blocks that
   stay). */
static void
park(win_t *w, int drop) {
  int i;

  w->state = W_PARKED;
  for(i = 0; i < WIN_SLOTS_MAX; i++) {
    win_slot_t *s = &w->slot[i];

    if(s->state == S_FETCH && !s->abort) {
      s->abort = A_PARK;
    }
  }
  if(drop) {
    w->stats.parks++;
    w->dropped = 1;
    for(i = 0; i < WIN_SLOTS_MAX; i++) {
      if(!w->slot[i].pins && !w->slot[i].doomed) {
        slot_drop(w, &w->slot[i]);
      }
    }
    w->next = floor_pos(w);
  }
  w->wake = 1;
}


/* ---- set-up and budget -------------------------------------------------- */

void
win_init(win_t *w, const win_cfg_t *cfg, uint64_t anchor, int64_t now) {
  int i;

  memset(w, 0, sizeof(*w));
  w->total = cfg->total;
  w->slots = (uint8_t)(cfg->slots > WIN_SLOTS_MAX ? WIN_SLOTS_MAX :
                       cfg->slots < 1 ? 1 : cfg->slots);
  w->workers = (uint8_t)(cfg->workers > WIN_WORKERS_MAX ? WIN_WORKERS_MAX :
                         cfg->workers < 1 ? 1 : cfg->workers);
  w->share_slots = w->slots;
  w->share_workers = w->workers;
  w->guard_floor = cfg->guard_floor;
  w->state = W_RUN;
  w->next = w->last_end = anchor;
  set_grid(w, anchor, cfg->request);
  w->started_at = w->took_at = w->reader_at = w->any_byte_at = now;
  for(i = 0; i < WIN_SLOTS_MAX; i++) {
    w->slot[i].worker = -1;
  }
  for(i = 0; i < WIN_READERS_MAX; i++) {
    w->reader[i].slot = -1;
  }
}

void
win_share(win_t *w, int slots, int workers) {
  slots = slots < 1 ? 1 : slots > WIN_SLOTS_MAX ? WIN_SLOTS_MAX : slots;
  workers = workers < 1 ? 1 : workers > WIN_WORKERS_MAX ? WIN_WORKERS_MAX :
            workers;
  if(slots != w->share_slots || workers != w->share_workers) {
    int i;

    w->share_slots = (uint8_t)slots;
    w->share_workers = (uint8_t)workers;
    /* Blocks above the share go now, the highest first, so that all
       windows together never hold more than the budget: not the ones a
       request is sending from or is at. The cursor goes back for them. */
    for(;;) {
      win_slot_t *victim = NULL, *any = NULL;
      int live = 0;

      for(i = 0; i < WIN_SLOTS_MAX; i++) {
        win_slot_t *s = &w->slot[i];

        if(!used(s) || s->doomed) {
          continue;
        }
        live++;
        if(s->pins) {
          continue;
        }
        if(!any || s->first > any->first) {
          any = s;
        }
        if(!reader_inside(w, s) && (!victim || s->first > victim->first)) {
          victim = s;
        }
      }
      if(live <= win_slot_limit(w) || !(victim || any)) {
        break;
      }
      victim = victim ? victim : any;
      if(victim->first < w->next) {
        w->next = victim->first;
      }
      slot_drop(w, victim);
    }
    /* Workers above the share stop now as well. What their blocks have
       is kept; another worker fetches the rest. */
    for(i = 0; i < WIN_SLOTS_MAX; i++) {
      win_slot_t *s = &w->slot[i];

      if(s->state == S_FETCH && s->worker >= win_allowed_workers(w) &&
         !s->abort) {
        s->abort = A_PARK;
      }
    }
    w->wake = 1;
    trim(w);
  }
}

void
win_forget(win_t *w) {
  if(w->state == W_DEAD) {
    return;
  }
  w->state = W_DEAD;
  drop_all(w);
  trim(w);
  w->wake = 1;
}

void
win_set_buffer(win_t *w, int slot, uint8_t *data, uint32_t cap) {
  win_slot_t *s = &w->slot[slot];

  s->data = data;
  s->cap = data ? cap : 0;
  s->unmap = 0;
}


/* ---- workers ------------------------------------------------------------ */

static void
start_attempt(win_t *w, win_slot_t *s, int worker, int64_t now,
              win_job_t *job) {
  s->state = S_FETCH;
  s->worker = (int8_t)worker;
  s->start_filled = s->filled;
  s->start_at = now;
  s->byte_at = 0;   /* its worker may still wait for its turn to connect */
  s->live_at = 0;
  s->abort = s->abort_told = 0;
  s->unmap = 0;
  if(s->attempts < 255) {
    s->attempts++;
  }
  w->stats.conns++;
  if(s->attempts > 1) {
    w->stats.retries++;
  }
  job->slot = (int)(s - w->slot);
  job->first = s->first + s->filled;
  job->last = s->first + s->size - 1;
  job->offset = s->filled;
  job->size = s->size;
}

int
win_claim(win_t *w, int worker, int64_t now, win_job_t *job) {
  win_slot_t *retry = NULL, *spare = NULL, *held;
  int64_t start, soonest = 0;
  uint64_t floor;
  int i, limit, count;

  memset(job, 0, sizeof(*job));
  if(w->state >= W_FAILED || worker >= win_allowed_workers(w)) {
    return WIN_EXIT;
  }
  if(w->state != W_RUN || w->hold) {
    return WIN_SLEEP;
  }
  start = w->started_at + (int64_t)worker * WIN_STAGGER_MS;
  if(now < start) {
    job->wake_at = start;
    return WIN_SLEEP;
  }

  /* A block that waits for another try comes first, the lowest first:
     it is the one a request will reach soonest. */
  for(i = 0; i < WIN_SLOTS_MAX; i++) {
    win_slot_t *s = &w->slot[i];

    if(s->state != S_WAIT || s->doomed) {
      continue;
    }
    if(s->filled >= s->size) {
      s->state = S_DONE;   /* nothing left to ask for */
      continue;
    }
    if(s->retry_at > now) {
      if(!soonest || s->retry_at < soonest) {
        soonest = s->retry_at;
      }
    } else if(!retry || s->first < retry->first) {
      retry = s;
    }
  }
  if(retry) {
    start_attempt(w, retry, worker, now, job);
    return WIN_FETCH;
  }

  /* Nothing asks for the bytes between the cursor and the lowest
     request any more: the cursor skips them, to a block boundary. */
  floor = floor_pos(w);
  if(w->next < floor && floor < w->total) {
    uint64_t rest = grid_offset(w, floor) % w->block;

    floor = floor > rest ? floor - rest : 0;   /* the grid runs on below 0 */
    if(floor > w->next) {
      w->next = floor;
    }
  }
  /* ... and it passes over blocks that are held. */
  while((held=slot_at(w, w->next))) {
    w->next = held->first + held->size;
  }
  limit = win_depth(w);
  count = win_in_use(w);
  if(!w->poisoned && w->next < w->total && count < limit) {
    uint32_t size = cut_size(w);

    /* Never further ahead of the lowest byte held than the slots hold. */
    if(w->next + size - lowest_held(w) <=
       (uint64_t)win_slot_limit(w) * w->block) {
      for(i = 0; i < WIN_SLOTS_MAX; i++) {
        win_slot_t *s = &w->slot[i];

        if(used(s)) {
          continue;
        }
        /* Prefer a buffer that is there and large enough. */
        if(!spare || (s->cap >= size && spare->cap < size) ||
           (!spare->data && s->data && spare->cap < size)) {
          spare = s;
        }
      }
    }
    if(spare) {
      spare->first = w->next;
      spare->size = size;
      spare->state = S_WAIT;
      w->next += size;
      start_attempt(w, spare, worker, now, job);
      return WIN_FETCH;
    }
  }
  if(w->next < w->total && count >= limit) {
    w->stats.waits++;
  }
  job->wake_at = soonest;
  return WIN_SLEEP;
}

int
win_fed(win_t *w, int slot, uint32_t n, int64_t now) {
  win_slot_t *s = &w->slot[slot];
  int i, rc = 0;

  if(s->state != S_FETCH || n > s->size - s->filled) {
    return WIN_FED_STOP;
  }
  s->filled += n;
  s->byte_at = now;
  if(!s->live_at) {
    s->live_at = now;
  }
  if(n) {
    s->tries = 0;
    w->any_byte_at = now;
    w->stats.bytes_in += n;
    for(i = 0; i < WIN_READERS_MAX; i++) {
      const win_reader_t *r = &w->reader[i];

      if(r->state == R_OPEN && r->waiting && r->pos >= s->first &&
         r->pos - s->first < s->filled) {
        rc |= WIN_FED_WAKE;
      }
    }
  }
  if(s->doomed || s->abort || w->state >= W_FAILED) {
    rc |= WIN_FED_STOP;
  }
  return rc;
}

void
win_alive(win_t *w, int slot, int64_t now) {
  if(w->slot[slot].state == S_FETCH) {
    w->slot[slot].byte_at = now;
  }
}

/* The pause before try number `tries`: 250 ms, 500 ms, 1 s, 2 s, 4 s. */
static int64_t
pause_ms(int tries) {
  return 250LL << (tries > 0 ? tries - 1 : 0);
}

void
win_ended(win_t *w, int slot, int result, const char *err, int64_t now) {
  win_slot_t *s = &w->slot[slot];
  int why = s->abort;
  int64_t since = s->live_at ? s->live_at : s->start_at;
  int i, recent = 0;

  if(s->worker < 0) {
    return;
  }
  s->worker = -1;
  s->abort = s->abort_told = 0;
  s->live_at = 0;
  w->wake = 1;
  if(s->doomed || w->state >= W_FAILED) {
    s->doomed = 1;
    s->state = S_WAIT;   /* nobody fetches it; a request still sends */
    if(!s->pins) {
      slot_free(w, s);
    }
    return;
  }
  if(s->filled >= s->size) {
    /* It has all its bytes, each from an answer that was checked: it is
       complete, however the attempt ended (an abort that came with the
       last read, a connection that broke after it). */
    s->state = S_DONE;
    if(result == SRC_OK) {
      uint64_t rate = (uint64_t)(s->filled - s->start_filled) * 1000 /
                      (uint64_t)(now > since ? now - since : 1);

      w->rate_avg = w->rate_n ? (w->rate_avg * 3 + rate) / 4 : rate;
      w->rate_n++;
    }
    sweep(w);
    return;
  }
  s->state = S_WAIT;
  s->retry_at = now;
  switch(result) {
  case SRC_EXPIRED:
    fail(w, WIN_R_EXPIRED, err);
    return;
  case SRC_FATAL:
    /* The bytes before it are good and are still delivered; the window
       fails when a request reaches this block. */
    s->state = S_BAD;
    w->poisoned = 1;
    w->reason = WIN_R_CHANGED;
    set_error(w, err);
    return;
  case SRC_NOMEM:
    /* No buffer for this block: the window goes on with the buffers it
       has, and the block is cut again when one of them is free. */
    if(s->first < w->next) {
      w->next = s->first;
    }
    slot_free(w, s);
    if(mapped_count(w) < w->slots) {
      w->slots = (uint8_t)mapped_count(w);
    }
    if(w->slots < 2) {
      fail(w, WIN_R_MEMORY, err);
    }
    return;
  case SRC_BUSY:
    /* The budget of all windows is used up for the moment. */
    s->retry_at = now + pause_ms(1);
    return;
  case SRC_FEWER:
    w->stats.refused++;
    if(w->workers > 0) {
      w->workers--;
    }
    w->refused_at[2] = w->refused_at[1];
    w->refused_at[1] = w->refused_at[0];
    w->refused_at[0] = now;
    for(i = 0; i < 3; i++) {
      recent += w->refused_at[i] && now - w->refused_at[i] <= WIN_REFUSED_MS;
    }
    if(recent >= 3) {
      w->workers /= 2;
      memset(w->refused_at, 0, sizeof(w->refused_at));
    }
    if(w->workers < WIN_WORKERS_MIN) {
      fail(w, WIN_R_REFUSED, err);
      return;
    }
    break;
  default:
    /* Stopped for a reason of our own: not the connection's fault. */
    if(why == A_RESCUE || why == A_PARK || why == A_DROP) {
      return;
    }
    if(s->filled > s->start_filled) {
      s->tries = 0;
      return;
    }
    break;
  }
  set_error(w, err);
  if(++s->tries >= WIN_TRIES_MAX) {
    fail(w, result == SRC_FEWER ? WIN_R_REFUSED : WIN_R_NETWORK, err);
    return;
  }
  s->retry_at = now + pause_ms(s->tries);
}


/* ---- requests ----------------------------------------------------------- */

static void
unpin(win_t *w, win_reader_t *r) {
  if(r->slot >= 0) {
    win_slot_t *s = &w->slot[r->slot];

    if(s->pins) {
      s->pins--;
    }
    r->slot = -1;
    if(s->doomed && !s->pins && s->worker < 0) {
      slot_free(w, s);
    }
  }
}

int
win_enter(win_t *w, uint64_t first, uint64_t last, int64_t now,
          int *reader) {
  uint64_t len, low;
  win_reader_t *r = NULL;
  int i, rc = WIN_IN, inside, was_parked;

  *reader = -1;
  if(w->state >= W_FAILED || first > last || last >= w->total) {
    return WIN_GONE;
  }
  len = last - first + 1;
  /* Inside: in a block that is held, or among the bytes the window is
     about to cut (the installer's second request arrives before the
     blocks of the first are cut). */
  inside = slot_at(w, first) ||
           (first >= w->next && (first - w->next) / 2 <= w->grid);
  low = lowest_held(w);
  if(!inside && first < low && low - first <= w->grid && last + 1 >= low) {
    /* It starts up to one request below everything the window holds and
       reaches into it: the installer's two first requests were under way
       at once, and the one for the later bytes got here first. The cursor
       goes back for this one (it passes over what is held). */
    w->next = first;
    inside = 1;
  }
  if(!inside) {
    if(len <= WIN_SIDE_MAX ||
       (last == w->total - 1 && len <= 2 * (uint64_t)WIN_BLOCK_MAX)) {
      return WIN_SMALL;
    }
    if(win_open_readers(w)) {
      return WIN_ELSEWHERE;
    }
    rc = WIN_JUMPED;
  }
  for(i = 0; i < WIN_READERS_MAX; i++) {
    if(w->reader[i].state == R_GHOST && w->reader[i].pos == first) {
      w->reader[i].state = R_NONE;   /* the rest of a request cut short */
    }
  }
  for(i = 0; i < WIN_READERS_MAX && !r; i++) {
    if(w->reader[i].state == R_NONE) {
      r = &w->reader[i];
    }
  }
  if(!r) {
    for(i = 0; i < WIN_READERS_MAX && !r; i++) {
      if(w->reader[i].state == R_GHOST) {
        r = &w->reader[i];
      }
    }
  }
  if(!r) {
    return WIN_BUSY;
  }
  was_parked = w->state == W_PARKED;

  if(rc == WIN_JUMPED) {
    int recent = 0;

    w->stats.jumps++;
    for(i = WIN_JUMPS_MAX - 1; i > 0; i--) {
      w->jump_at[i] = w->jump_at[i - 1];
    }
    w->jump_at[0] = now;
    for(i = 0; i < WIN_JUMPS_MAX; i++) {
      recent += w->jump_at[i] && now - w->jump_at[i] <= WIN_JUMP_MS;
    }
    if(recent >= WIN_JUMPS_MAX) {
      fail(w, WIN_R_JUMPS, NULL);
      return WIN_GONE;
    }
    drop_all(w);
    for(i = 0; i < WIN_READERS_MAX; i++) {
      w->reader[i].state = R_NONE;
    }
    memset(w->ends, 0, sizeof(w->ends));
    w->next = w->last_end = first;
    set_grid(w, first, len >= WIN_REQUEST_MIN ? len : w->grid);
    resume(w, now);
  } else {
    if(was_parked) {
      resume(w, now);
    }
    /* A request that starts where another one ends: the installer reads
       on, so more may be fetched ahead. */
    for(i = 0; i < 4; i++) {
      if(w->ends[i] && w->ends[i] == first && w->seq < 250) {
        w->seq++;
        break;
      }
    }
    if(len >= WIN_REQUEST_MIN && last != w->total - 1 &&
       !fits_grid(w, first, last)) {
      set_grid(w, first, len);
      w->stats.regrids++;
    }
  }
  w->ends[3] = w->ends[2];
  w->ends[2] = w->ends[1];
  w->ends[1] = w->ends[0];
  w->ends[0] = last + 1;

  memset(r, 0, sizeof(*r));
  r->state = R_OPEN;
  r->pos = first;
  r->last = last;
  r->slot = -1;
  *reader = (int)(r - w->reader);
  w->hold = 0;
  w->had_reader = 1;
  w->took_at = now;
  w->wake = 1;
  sweep(w);
  trim(w);
  return rc;
}

long
win_peek(win_t *w, int reader, const uint8_t **data, size_t max,
         int64_t now) {
  win_reader_t *r = &w->reader[reader];
  win_slot_t *s;
  uint64_t avail;

  (void)now;
  *data = NULL;
  if(r->state != R_OPEN) {
    return WIN_FAILED;
  }
  if(r->slot >= 0) {
    unpin(w, r);   /* a peek that was never taken */
  }
  if(r->pos > r->last) {
    return 0;      /* complete, whatever became of the window since */
  }
  if(w->state >= W_FAILED) {
    return WIN_FAILED;
  }
  if(!(s=slot_at(w, r->pos))) {
    if(r->pos >= w->next && !w->poisoned) {
      r->waiting = 1;   /* its block is cut next, or soon */
      return WIN_WAIT;
    }
    if(w->poisoned) {
      fail(w, w->reason ? w->reason : WIN_R_CHANGED, NULL);
      return WIN_FAILED;
    }
    w->stats.holes++;
    return WIN_HOLE;
  }
  if(s->state == S_BAD) {
    fail(w, w->reason ? w->reason : WIN_R_CHANGED, NULL);
    return WIN_FAILED;
  }
  avail = s->first + s->filled > r->pos ? s->first + s->filled - r->pos : 0;
  if(!avail || !s->data) {
    r->waiting = 1;
    return WIN_WAIT;
  }
  if(avail > r->last - r->pos + 1) {
    avail = r->last - r->pos + 1;
  }
  if(avail > max) {
    avail = max;
  }
  r->waiting = 0;
  r->slot = (int8_t)(s - w->slot);
  s->pins++;
  *data = s->data + (r->pos - s->first);
  return (long)avail;
}

void
win_took(win_t *w, int reader, size_t n, int64_t now) {
  win_reader_t *r = &w->reader[reader];

  if(r->state != R_OPEN || r->slot < 0) {
    return;
  }
  if(n) {
    win_slot_t *s = &w->slot[r->slot];
    uint64_t off = r->pos - s->first;

    /* What counts as delivered is the block's bytes from its first one
       on without a gap: the same bytes read twice are not more. */
    if(off <= s->taken && off + n > s->taken) {
      s->taken = (uint32_t)(off + n);
    }
    r->pos += n;
    w->stats.bytes_out += n;
    w->took_at = now;
    if(w->state == W_PARKED) {
      resume(w, now);   /* the installer reads again */
    }
  }
  unpin(w, r);
  sweep(w);
  trim(w);
}

uint64_t
win_pos(const win_t *w, int reader) {
  return w->reader[reader].pos;
}

void
win_leave(win_t *w, int reader, int complete, int64_t now) {
  win_reader_t *r = &w->reader[reader];

  if(r->state != R_OPEN) {
    return;
  }
  unpin(w, r);
  w->last_end = r->pos;
  r->waiting = 0;
  if(!complete && w->state < W_FAILED) {
    /* The installer asks for the rest from exactly this byte: keep it
       for a moment. */
    r->state = R_GHOST;
    r->until = now + WIN_ABORT_GRACE_MS;
  } else {
    r->state = R_NONE;
  }
  if(!win_open_readers(w)) {
    w->reader_at = now;
    w->last_leave_complete = (uint8_t)(complete != 0);
    w->hold = (uint8_t)!complete;
  }
  sweep(w);
  trim(w);
}


/* ---- time --------------------------------------------------------------- */

static int
reader_waits_on(const win_t *w, const win_slot_t *s) {
  int i;

  for(i = 0; i < WIN_READERS_MAX; i++) {
    const win_reader_t *r = &w->reader[i];

    if(r->state == R_OPEN && r->waiting && r->pos >= s->first &&
       r->pos - s->first < s->size) {
      return 1;
    }
  }
  return 0;
}

/* Connections that bring nothing, and a slow one a request waits for. */
static void
watch_connections(win_t *w, int64_t now) {
  int i;

  for(i = 0; i < WIN_SLOTS_MAX; i++) {
    win_slot_t *s = &w->slot[i];
    int64_t age;

    if(s->state != S_FETCH || s->abort || s->doomed) {
      continue;
    }
    if(s->byte_at && now - s->byte_at >= WIN_STALL_MS) {
      s->abort = A_STALL;
      w->stats.stalls++;
      continue;
    }
    age = s->live_at ? now - s->live_at : 0;
    if(age >= WIN_RESCUE_MS && w->rate_n >= 2 && reader_waits_on(w, s) &&
       (!s->rescued_at || now - s->rescued_at >= WIN_RESCUE_AGAIN_MS) &&
       (uint64_t)(s->filled - s->start_filled) * 1000 / (uint64_t)age <
       w->rate_avg / 4) {
      s->abort = A_RESCUE;
      s->rescued_at = now;
      w->stats.rescues++;
    }
  }
}

/* The rate guard: over WIN_GUARD_MS the installer waited for bytes nearly
   all the time and still got less than the floor. */
static void
guard(win_t *w, int64_t now, int open) {
  int i, waiting = 0, hangs = 0;

  if(!w->guard_floor || w->state != W_RUN || !open) {
    w->guard_at = 0;
    return;
  }
  if(!w->guard_at) {
    w->guard_at = w->guard_last = now;
    w->guard_bytes = w->stats.bytes_out;
    w->guard_starved = 0;
    return;
  }
  for(i = 0; i < WIN_READERS_MAX; i++) {
    waiting |= w->reader[i].state == R_OPEN && w->reader[i].waiting;
    hangs |= w->reader[i].state == R_OPEN && w->reader[i].slot >= 0;
  }
  /* Not while a response hangs because the installer does not take it:
     then the window stands still for the installer's reasons. */
  if(waiting && !(hangs && now - w->took_at >= 2000)) {
    w->guard_starved += now - w->guard_last;
  }
  w->guard_last = now;
  if(now - w->guard_at >= WIN_GUARD_MS) {
    int64_t span = now - w->guard_at;
    uint64_t rate = (w->stats.bytes_out - w->guard_bytes) * 1000 /
                    (uint64_t)span;

    if(rate < w->guard_floor && w->guard_starved * 10 >= span * 9) {
      w->slow = 1;
    }
    w->guard_at = 0;
  }
}

void
win_tick(win_t *w, int64_t now) {
  int i, open, waiting = 0, pinned = 0;

  if(w->state == W_DEAD) {
    trim(w);
    return;
  }
  for(i = 0; i < WIN_READERS_MAX; i++) {
    win_reader_t *r = &w->reader[i];

    if(r->state == R_GHOST && now >= r->until) {
      r->state = R_NONE;
    }
    if(r->state == R_OPEN) {
      waiting += r->waiting;
      pinned += r->slot >= 0;
    }
  }
  open = win_open_readers(w);

  if(w->state == W_FAILED) {
    if(!open) {
      w->state = W_DEAD;
      w->wake = 1;
    }
  } else if(w->state == W_RUN) {
    if(!open) {
      int64_t idle = now - w->reader_at;

      if(idle >= (w->had_reader && !w->last_leave_complete ?
                  WIN_ABORT_GRACE_MS : WIN_GAP_MS)) {
        park(w, 0);
      }
    } else if(pinned && now - w->took_at >= WIN_PARK_MS) {
      /* A response hangs and the installer took no byte of any for ten
         seconds: it has stopped reading, whatever its other requests
         wait for. */
      park(w, 1);
    } else if(pinned) {
      /* A response hangs because the installer does not take it: what
         stands still now is the installer's doing, not the network's. */
      w->any_byte_at = now;
    } else if(waiting && now - w->any_byte_at >= WIN_GIVE_UP_MS) {
      fail(w, WIN_R_NETWORK, "no byte arrived for a long time");
    }
  }
  if(w->state == W_PARKED && open && !pinned && waiting) {
    /* No response hangs any more (the sends ended), and a request waits
       for bytes: fetching goes on. */
    resume(w, now);
  }
  if(w->state == W_RUN) {
    watch_connections(w, now);
  }
  if(w->state == W_PARKED && !open) {
    int64_t idle = now - w->reader_at;

    if(idle >= WIN_IDLE_FREE_MS) {
      w->state = W_DEAD;
      drop_all(w);
      w->wake = 1;
    } else if(w->had_reader && !w->last_leave_complete &&
              idle >= WIN_CLOSE_FREE_MS && win_in_use(w)) {
      /* The installer closed and did not come back: the memory goes. A
         request for the byte it stopped at still finds the window. */
      drop_all(w);
      w->next = w->last_end;
      w->dropped = 1;
    }
  }
  guard(w, now, open);
  if(w->state < W_FAILED) {
    sweep(w);
  }
  trim(w);
}

int
win_actions(win_t *w, win_act_t *act, int max) {
  int i, n = 0;

  for(i = 0; i < WIN_SLOTS_MAX && n < max; i++) {
    win_slot_t *s = &w->slot[i];

    if(s->abort && s->worker >= 0 && !s->abort_told) {
      s->abort_told = 1;
      act[n].what = ACT_ABORT;
      act[n++].slot = i;
    }
  }
  for(i = 0; i < WIN_SLOTS_MAX && n < max; i++) {
    win_slot_t *s = &w->slot[i];

    if(!used(s) && s->unmap && s->data) {
      act[n].what = ACT_UNMAP;
      act[n++].slot = i;
    }
  }
  if(w->wake && n < max) {
    w->wake = 0;
    act[n].what = ACT_WAKE;
    act[n++].slot = -1;
  }
  if(w->state == W_DEAD && n < max) {
    act[n].what = ACT_DEAD;
    act[n++].slot = -1;
  }
  return n;
}
