/* stackfix: see stackfix.h.

   The code that is changed is JSC::StackFrame::toString(). In C++:

       traceBuild.append(functionName);
       if (!sourceURL.isEmpty()) {
           if (!functionName.isEmpty())
               traceBuild.append('@');
           traceBuild.append(sourceURL);

   and what the compiler made of it (firmware 4.03, offsets from the start
   of the signature, which starts at the check of sourceURL):

       +0   mov  rax, [rbp-0x78]      sourceURL
       +4   test rax, rax
       +7   je   done                 no string
       +13  cmp  dword [rax+4], 0
       +17  je   done                 an empty string
       +23  mov  rax, [rbp-0x70]      functionName
       +27  test rax, rax
       +30  je   +0x3e  -> skip       no string        (1)
       +32  cmp  dword [rax+4], 0
       +36  je   +0x38  -> skip       an empty string  (2)
       +38  cmp  byte [rbp-0x38], 0   append('@') starts here
       +42  mov  byte [rbp-0x68], '@'
       +46  ...

   Jump (1) is made to land on +38 instead of behind the append, and jump
   (2) on the instruction that follows it, which is +38 as well. So '@' is
   always appended, and a missing string is still never read.

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: MIT  */

#include "stackfix.h"

#include <string.h>

#define JUMP_1_STOCK 0x3e
#define JUMP_1_FIXED 0x06
#define JUMP_2_STOCK 0x38
#define JUMP_2_FIXED 0x00

static const unsigned char SIG[STACKFIX_SIG_LEN] = {
  0x48, 0x8b, 0x45, 0x88, 0x48, 0x85, 0xc0, 0x0f, 0x84, 0x49, 0x01, 0x00,
  0x00, 0x83, 0x78, 0x04, 0x00, 0x0f, 0x84, 0x3f, 0x01, 0x00, 0x00, 0x48,
  0x8b, 0x45, 0x90, 0x48, 0x85, 0xc0, 0x74, JUMP_1_STOCK, 0x83, 0x78, 0x04,
  0x00, 0x74, JUMP_2_STOCK, 0x80, 0x7d, 0xc8, 0x00, 0xc6, 0x45, 0x98, 0x40,
  0x75, 0x2e, 0x48, 0x8b, 0x4d, 0xb8, 0x48, 0x85, 0xc9, 0x74, 0x13, 0x8b,
  0x45, 0xcc, 0x3b, 0x41, 0x04, 0x73, 0x0b, 0x48, 0x83, 0x7d, 0xb0, 0x00,
  0x0f, 0x84
};

/* tools/find_sites.py prints these from decrypted engines. */
const stackfix_engine_t stackfix_engines[] = {
  { "4.03, 4.50, 4.51", 0x12c39ce },
  { "5.02, 5.10",       0x10c1e8e },
  { "5.50",             0x10c4fde },
  { "3.20",             0x011a0de },
  { "1.00",             0x1265b91 },
};
const int stackfix_engine_count =
  (int)(sizeof(stackfix_engines) / sizeof(stackfix_engines[0]));

#define TRIES_MAX        8            /* reads or writes that failed ... */
#define TRY_AGAIN_MS     50           /* ... this far apart, then doubled */
#define LOADING_SLOW_MS  10000        /* an engine that takes longer ... */
#define LOADING_WAIT_MS  500          /* ... is looked for less often */
#define SEARCH_END       (96u << 20)  /* larger than any engine's code */
#define SEARCH_BLOCK     STACKFIX_BLOCK
#define SEARCH_BLOCKS    64           /* for each tick: 1 MiB */
#define SEARCHES_MAX     3            /* then an engine counts as unsupported
                                         at once */

/* When a fixed process is looked at again: the loader could still map the
   module anew just after it appears. */
static const int CHECK_AFTER_MS[] = { 100, 400, 1500 };
#define CHECKS ((int)(sizeof(CHECK_AFTER_MS) / sizeof(CHECK_AFTER_MS[0])))


/* ---- one process -------------------------------------------------------- */

stackfix_code_t
stackfix_classify(const unsigned char *code) {
  int fixed = 0, i;

  for(i = 0; i < STACKFIX_SIG_LEN; i++) {
    if(code[i] == SIG[i]) {
      continue;
    }
    if((i == STACKFIX_JUMP_1 && code[i] == JUMP_1_FIXED) ||
       (i == STACKFIX_JUMP_2 && code[i] == JUMP_2_FIXED)) {
      fixed++;
      continue;
    }
    return STACKFIX_CODE_OTHER;
  }
  return fixed == 2 ? STACKFIX_CODE_FIXED :
         fixed == 1 ? STACKFIX_CODE_PARTIAL : STACKFIX_CODE_STOCK;
}

int
stackfix_identify(const stackfix_mem_t *mem, uint64_t base,
                  const stackfix_engine_t **engine, stackfix_code_t *code) {
  unsigned char buf[STACKFIX_SIG_LEN];
  int i, unread = 0;

  for(i = 0; i < stackfix_engine_count; i++) {
    stackfix_code_t c;

    if(mem->read(mem->ctx, base + stackfix_engines[i].offset, buf,
                 sizeof(buf))) {
      unread++;
      continue;
    }
    if((c=stackfix_classify(buf)) != STACKFIX_CODE_OTHER) {
      *engine = &stackfix_engines[i];
      *code = c;
      return 1;
    }
  }
  /* Every offset is inside every known engine's code, so a place that
     cannot be read says that the module is not (fully) there, or that it is
     another, smaller one. */
  return unread ? -1 : 0;
}

int
stackfix_set(const stackfix_mem_t *mem, uint64_t addr, int on) {
  static const struct { int at; unsigned char stock, fixed; } bytes[2] = {
    { STACKFIX_JUMP_1, JUMP_1_STOCK, JUMP_1_FIXED },
    { STACKFIX_JUMP_2, JUMP_2_STOCK, JUMP_2_FIXED }
  };
  stackfix_code_t want = on ? STACKFIX_CODE_FIXED : STACKFIX_CODE_STOCK, have;
  unsigned char buf[STACKFIX_SIG_LEN];
  int i;

  if(mem->read(mem->ctx, addr, buf, sizeof(buf))) {
    return -1;
  }
  if((have=stackfix_classify(buf)) == STACKFIX_CODE_OTHER) {
    return 1;
  }
  if(have == want) {
    return 0;
  }
  for(i = 0; i < 2; i++) {
    unsigned char b = on ? bytes[i].fixed : bytes[i].stock;

    if(buf[bytes[i].at] != b &&
       mem->write(mem->ctx, addr + (uint64_t)bytes[i].at, &b, 1)) {
      return -1;
    }
  }
  if(mem->read(mem->ctx, addr, buf, sizeof(buf))) {
    return -1;
  }
  return stackfix_classify(buf) == want ? 0 : -1;
}


/* ---- the watcher -------------------------------------------------------- */

/* stackfix_mem_t on top of the ops, for one pid. */
typedef struct proc_mem {
  const stackfix_ops_t *ops;
  int pid;
} proc_mem_t;

static int
proc_read(void *ctx, uint64_t addr, void *buf, size_t len) {
  const proc_mem_t *p = ctx;

  return p->ops->read(p->ops->ctx, p->pid, addr, buf, len);
}

static int
proc_write(void *ctx, uint64_t addr, const void *buf, size_t len) {
  const proc_mem_t *p = ctx;

  return p->ops->write(p->ops->ctx, p->pid, addr, buf, len);
}

void
stackfix_init(stackfix_t *sf, const stackfix_ops_t *ops) {
  memset(sf, 0, sizeof(*sf));
  sf->ops = ops;
}

static void
search_stop(stackfix_t *sf) {
  sf->search_pid = 0;
}

void
stackfix_enable(stackfix_t *sf, int on) {
  int i;

  on = on && sf->ops;
  if(on == sf->on) {
    return;
  }
  sf->on = on;
  search_stop(sf);
  /* What was tried for the other direction does not count for this one, and
     nothing is waited for. */
  for(i = 0; i < sf->count; i++) {
    stackfix_entry_t *e = &sf->procs[i];

    if(e->state != STACKFIX_UNSUPPORTED) {
      e->state = STACKFIX_LOADING;
      e->tries = 0;
      e->next_ms = 0;
    }
  }
}

static void
finish(stackfix_t *sf, stackfix_entry_t *e, stackfix_state_t state) {
  if(state == STACKFIX_UNSUPPORTED) {
    sf->unsupported++;
  } else if(state == STACKFIX_FAILED) {
    sf->failed++;
  }
  e->state = state;
  e->next_ms = -1;
}

/* A read or a write failed: later, or never again. */
static void
again(stackfix_t *sf, stackfix_entry_t *e, int64_t now) {
  if(++e->tries >= TRIES_MAX) {
    finish(sf, e, STACKFIX_FAILED);
    return;
  }
  e->next_ms = now + ((int64_t)TRY_AGAIN_MS << (e->tries - 1));
}

/* e->addr is known: fix it, or see that it still is. */
static void
fix(stackfix_t *sf, stackfix_entry_t *e, const stackfix_mem_t *mem,
    int64_t now) {
  int was = e->state == STACKFIX_FIXED, rc;

  /* First only a look: a process that was fixed needs a write when its code
     was mapped anew, and one that is new here can have the change already
     (from another payload, or from before a restart of this one). */
  if(mem->read(mem->ctx, e->addr, sf->buf, STACKFIX_SIG_LEN)) {
    again(sf, e, now);
    return;
  }
  if(stackfix_classify(sf->buf) == STACKFIX_CODE_FIXED) {
    e->checks = was ? e->checks + 1 : 0;
    e->state = STACKFIX_FIXED;
    e->tries = 0;
    e->next_ms = e->checks < CHECKS ? now + CHECK_AFTER_MS[e->checks] : -1;
    return;
  }
  if((rc=stackfix_set(mem, e->addr, 1)) < 0) {
    again(sf, e, now);
    return;
  }
  if(rc) {
    finish(sf, e, STACKFIX_UNSUPPORTED);
    return;
  }
  if(was) {
    sf->refixed++;
  } else {
    sf->fixed++;
  }
  e->state = STACKFIX_FIXED;
  e->tries = 0;
  e->checks = 0;
  e->next_ms = now + CHECK_AFTER_MS[0];
}

/* An engine that is not in the table: its code is read from start to end, a
   part for each tick, and twice. Exactly one match counts. */
static void
search(stackfix_t *sf, stackfix_entry_t *e, const stackfix_mem_t *mem,
       int64_t now) {
  int n, end = 0;

  if(sf->search_pid && sf->search_pid != e->proc.pid) {
    e->next_ms = now + STACKFIX_WATCH_MS;     /* one at a time */
    return;
  }
  if(!sf->search_pid) {
    sf->search_pid = e->proc.pid;
    sf->search_pos = 0;
    sf->search_hits = 0;
    sf->search_hit = 0;
  }
  for(n = 0; n < SEARCH_BLOCKS && sf->search_pos < SEARCH_END && !end; n++) {
    /* Blocks overlap by one signature less a byte, so none is missed and
       none is seen twice. The last block of the code is read without the
       overlap, which would not be readable. */
    size_t len = SEARCH_BLOCK + STACKFIX_SIG_LEN - 1, i;

    if(mem->read(mem->ctx, e->base + sf->search_pos, sf->buf, len)) {
      end = 1;
      len = SEARCH_BLOCK;
      if(mem->read(mem->ctx, e->base + sf->search_pos, sf->buf, len)) {
        break;
      }
    }
    for(i = 0; i + STACKFIX_SIG_LEN <= len; i++) {
      if(sf->buf[i] == SIG[0] && sf->buf[i + 1] == SIG[1] &&
         stackfix_classify(sf->buf + i) != STACKFIX_CODE_OTHER) {
        sf->search_hits++;
        sf->search_hit = (uint32_t)(sf->search_pos + i);
      }
    }
    sf->search_pos += SEARCH_BLOCK;
  }
  if(!end && sf->search_pos < SEARCH_END) {
    e->next_ms = now;                         /* more with the next tick */
    return;
  }
  search_stop(sf);
  /* That was not the end of the code when nothing could be read at all, or
     when the read that failed works now. And the process may be ending, so
     whatever was found, it takes a second search that ends in the same
     place: a match too many could have been behind it. */
  if(!sf->search_pos ||
     (end && !mem->read(mem->ctx, e->base + sf->search_pos, sf->buf,
                        SEARCH_BLOCK))) {
    again(sf, e, now);
    return;
  }
  if(end && e->ended != sf->search_pos) {
    e->ended = sf->search_pos;
    again(sf, e, now);
    return;
  }
  if(sf->search_hits != 1) {
    sf->searches++;
    finish(sf, e, STACKFIX_UNSUPPORTED);
    return;
  }
  sf->found_offset = sf->search_hit;
  sf->firmware = "found by search";
  e->addr = e->base + sf->found_offset;
  fix(sf, e, mem, now);
}

static void
step(stackfix_t *sf, stackfix_entry_t *e, int64_t now) {
  const stackfix_engine_t *engine = NULL;
  proc_mem_t pm = { sf->ops, e->proc.pid };
  stackfix_mem_t mem = { proc_read, proc_write, &pm };
  stackfix_code_t code;
  uint64_t base;
  int rc;

  if(e->addr) {
    if(sf->ops->engine(sf->ops->ctx, e->proc.pid, &base) || base == e->base) {
      fix(sf, e, &mem, now);
      return;
    }
    e->addr = 0;                              /* it was mapped anew elsewhere */
    e->tries = 0;
  }
  if(e->state == STACKFIX_SEARCHING && sf->search_pid) {
    search(sf, e, &mem, now);                 /* its own, or a wait */
    return;
  }
  if(sf->ops->engine(sf->ops->ctx, e->proc.pid, &base)) {
    e->next_ms = now + (now - e->since_ms < LOADING_SLOW_MS ?
                        STACKFIX_BUSY_MS : LOADING_WAIT_MS);
    return;
  }
  if(e->base != base) {
    e->base = base;
    e->since_ms = now;                        /* it is being mapped now */
  }
  rc = stackfix_identify(&mem, e->base, &engine, &code);
  if(rc > 0) {
    sf->firmware = engine->firmware;
    e->addr = e->base + engine->offset;
    fix(sf, e, &mem, now);
    return;
  }
  if(sf->found_offset) {
    unsigned char buf[STACKFIX_SIG_LEN];

    if(!proc_read(&pm, e->base + sf->found_offset, buf, sizeof(buf)) &&
       stackfix_classify(buf) != STACKFIX_CODE_OTHER) {
      e->addr = e->base + sf->found_offset;
      fix(sf, e, &mem, now);
      return;
    }
  }
  if(rc < 0 && now - e->since_ms < LOADING_SLOW_MS) {
    e->next_ms = now + STACKFIX_BUSY_MS;      /* not all mapped yet */
    return;
  }
  if(sf->searches >= SEARCHES_MAX) {
    finish(sf, e, STACKFIX_UNSUPPORTED);
    return;
  }
  /* No engine that is known, or one that is smaller than those. */
  e->state = STACKFIX_SEARCHING;
  search(sf, e, &mem, now);
}

/* Takes over the list of running processes: forgets those that ended and
   adds the new ones. */
static void
update(stackfix_t *sf, const stackfix_proc_t *now_running, int n,
       int64_t now) {
  int i, k, kept = 0;

  for(i = 0; i < sf->count; i++) {
    for(k = 0; k < n; k++) {
      if(now_running[k].pid == sf->procs[i].proc.pid &&
         now_running[k].start == sf->procs[i].proc.start) {
        break;
      }
    }
    if(k < n) {
      if(kept != i) {
        sf->procs[kept] = sf->procs[i];
      }
      kept++;
    } else if(sf->search_pid == sf->procs[i].proc.pid) {
      search_stop(sf);
    }
  }
  sf->count = kept;
  for(k = 0; k < n && sf->count < STACKFIX_MAX_PROCS; k++) {
    stackfix_entry_t *e;

    for(i = 0; i < sf->count; i++) {
      if(sf->procs[i].proc.pid == now_running[k].pid) {
        break;
      }
    }
    if(i < sf->count) {
      continue;
    }
    e = &sf->procs[sf->count++];
    memset(e, 0, sizeof(*e));
    e->proc = now_running[k];
    e->since_ms = now;
    e->next_ms = now;
  }
}

/* Off: the shipped bytes go back once, in every process that was changed.
   One that cannot be written stays in the list, and is tried again, for as
   long as it runs: the caller can see that it still has the change. Returns
   how long to wait. */
static int
put_back(stackfix_t *sf, int64_t now) {
  int i, left = 0, wait = STACKFIX_OFF_MS;

  search_stop(sf);
  for(i = 0; i < sf->count; i++) {
    stackfix_entry_t *e = &sf->procs[i];
    proc_mem_t pm = { sf->ops, e->proc.pid };
    stackfix_mem_t mem = { proc_read, proc_write, &pm };
    uint64_t base;

    /* addr is known from the moment a write is possible. */
    if(!e->addr || e->state == STACKFIX_UNSUPPORTED) {
      continue;
    }
    if(e->next_ms <= now) {
      /* An engine that is somewhere else belongs to another process, which
         got the pid of the one that was changed. */
      if(stackfix_set(&mem, e->addr, 0) >= 0 ||
         (!sf->ops->engine(sf->ops->ctx, e->proc.pid, &base) &&
          base != e->base)) {
        e->addr = e->base = 0;
        continue;
      }
      if(e->tries < TRIES_MAX) {
        e->tries++;
      }
      e->next_ms = now + (e->tries < TRIES_MAX ? TRY_AGAIN_MS :
                                                 STACKFIX_ERROR_MS);
    }
    if(e->tries < TRIES_MAX) {
      wait = STACKFIX_BUSY_MS;
    }
    left++;
  }
  if(!left) {
    sf->count = 0;
  }
  return wait;
}

int
stackfix_tick(stackfix_t *sf, int64_t now) {
  stackfix_proc_t running[STACKFIX_MAX_PROCS];
  int i, n, busy = 0;

  if(!sf->ops || (!sf->on && !sf->count)) {
    return STACKFIX_OFF_MS;
  }
  n = sf->ops->list(sf->ops->ctx, now, running, STACKFIX_MAX_PROCS);
  if(n < 0) {
    sf->list_errors++;
    return STACKFIX_ERROR_MS;
  }
  sf->list_errors = 0;
  if(!sf->on) {
    /* No new ones: only those that are still running and were changed. The
       pid is enough here. A start time that looks different (the console's
       clock was set) must not hide a process that has the change, and one
       that got the pid of another is written to only if it has it too, in
       the same place. */
    for(i = 0; i < n;) {
      int k;

      for(k = 0; k < sf->count; k++) {
        if(sf->procs[k].proc.pid == running[i].pid) {
          break;
        }
      }
      if(k < sf->count) {
        running[i++].start = sf->procs[k].proc.start;
      } else {
        running[i] = running[--n];
      }
    }
    update(sf, running, n, now);
    return put_back(sf, now);
  }
  update(sf, running, n, now);
  for(i = 0; i < sf->count; i++) {
    stackfix_entry_t *e = &sf->procs[i];

    if(e->next_ms >= 0 && e->next_ms <= now) {
      step(sf, e, now);
    }
    if(e->state == STACKFIX_SEARCHING ||
       (e->state == STACKFIX_LOADING &&
        now - e->since_ms < LOADING_SLOW_MS)) {
      busy = 1;
    }
  }
  return busy ? STACKFIX_BUSY_MS : STACKFIX_WATCH_MS;
}
