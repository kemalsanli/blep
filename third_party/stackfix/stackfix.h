/* stackfix: teaches the PS5 browser of firmware 5.50 and earlier the
   Error.stack format that WebKit has used since February 2021.

   The JavaScript engine in those browsers writes the stack line of a
   function without a name as "url:line:col". WebKit changed that to
   "@url:line:col" (commit f704434fa1f9, bug 221184), so that a line can
   always be split at the "@". Scripts that expect the newer form misread
   the old one. stackfix changes two bytes of the engine's code, in the
   memory of the system's web processes only. Nothing is written to disk.

   This file and stackfix.c are plain C99 without any console API: the caller
   supplies functions that list processes and read and write their memory.
   stackfix_ps5.c has them for ps5-payload-sdk. The library takes no locks,
   starts no threads and allocates nothing.

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: MIT  */

#ifndef STACKFIX_H
#define STACKFIX_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define STACKFIX_VERSION "1.0.0"

/* The process that runs pages, and the module that has the code. */
#define STACKFIX_PROCESS "SceNKWebProcess"
#define STACKFIX_ENGINE  "libSceNKWebKit.sprx"

/* The first firmware whose engine already writes the newer form. */
#define STACKFIX_FIXED_SINCE 0x06000000u


/* ---- one process: find the code, change it, change it back -------------- */

/* The code that is recognized: STACKFIX_SIG_LEN bytes, of which two are
   changed. Offsets are from the start of this signature. */
#define STACKFIX_SIG_LEN 72
#define STACKFIX_JUMP_1  31    /* 0x3e, fixed: 0x06 */
#define STACKFIX_JUMP_2  37    /* 0x38, fixed: 0x00 */

typedef enum stackfix_code {
  STACKFIX_CODE_OTHER = 0,     /* not this code */
  STACKFIX_CODE_STOCK,         /* as shipped */
  STACKFIX_CODE_FIXED,         /* both bytes changed */
  STACKFIX_CODE_PARTIAL        /* one of them (valid code all the same) */
} stackfix_code_t;

/* What STACKFIX_SIG_LEN bytes are. */
stackfix_code_t stackfix_classify(const unsigned char *code);

/* Memory of one process. Both return 0 when all len bytes were copied. */
typedef struct stackfix_mem {
  int (*read)(void *ctx, uint64_t addr, void *buf, size_t len);
  int (*write)(void *ctx, uint64_t addr, const void *buf, size_t len);
  void *ctx;
} stackfix_mem_t;

typedef struct stackfix_engine {
  const char *firmware;        /* the firmwares that ship this engine */
  uint32_t offset;             /* of the signature, from the module's base */
} stackfix_engine_t;

/* The engines whose code was located in advance. */
extern const stackfix_engine_t stackfix_engines[];
extern const int stackfix_engine_count;

/* Tries the known engines at base. Returns 1 with *engine and *code when one
   of them is there, 0 when none is, -1 when the memory cannot be read. */
int stackfix_identify(const stackfix_mem_t *mem, uint64_t base,
                      const stackfix_engine_t **engine,
                      stackfix_code_t *code);

/* Changes the code at addr (base + offset) to the newer form (on = 1) or
   back to what shipped (on = 0), and reads it back. Writes nothing unless
   the whole signature is there, and only the bytes that differ. Returns 0
   when the code is as asked afterwards, 1 when it is some other code
   (nothing was written), -1 when reading, writing or the check failed.

   The process may keep running: each write is one byte, and the code is
   valid and does one of the two behaviours at every moment in between. */
int stackfix_set(const stackfix_mem_t *mem, uint64_t addr, int on);


/* ---- all of them: a watcher -------------------------------------------- */

/* The browser starts a new web process whenever a page of another site is
   opened, so the change has to follow it. Call stackfix_tick() in a loop and
   sleep for as long as it says. */

typedef struct stackfix_proc {
  int pid;
  int64_t start;               /* anything that tells a reused pid apart and
                                  stays the same while a process runs */
} stackfix_proc_t;

typedef struct stackfix_ops {
  /* Lists the running web processes. Returns how many were written to out
     (at most max), or -1. */
  int (*list)(void *ctx, int64_t now_ms, stackfix_proc_t *out, int max);
  /* Where the engine is mapped in pid. Returns 0 with *base, or -1 when it
     is not there (yet). */
  int (*engine)(void *ctx, int pid, uint64_t *base);
  int (*read)(void *ctx, int pid, uint64_t addr, void *buf, size_t len);
  int (*write)(void *ctx, int pid, uint64_t addr, const void *buf,
               size_t len);
  void *ctx;
} stackfix_ops_t;

typedef enum stackfix_state {
  STACKFIX_LOADING = 0,        /* its engine is not mapped yet */
  STACKFIX_SEARCHING,          /* unknown engine: looking for the code */
  STACKFIX_FIXED,
  STACKFIX_UNSUPPORTED,        /* the code is not there; left alone */
  STACKFIX_FAILED              /* could not be read or changed; left alone */
} stackfix_state_t;

#define STACKFIX_MAX_PROCS 32       /* watched at the same time */
#define STACKFIX_BLOCK     0x4000   /* a memory page of the console */

typedef struct stackfix_entry {
  stackfix_proc_t proc;
  stackfix_state_t state;
  uint64_t addr;               /* of the signature, once known */
  uint64_t base;
  uint64_t ended;              /* where the last search ended */
  int64_t next_ms;             /* when to look at it again, -1 = never */
  int64_t since_ms;            /* when it, and then its engine, was first
                                  seen */
  int tries;
  int checks;                  /* looks taken since it was fixed */
} stackfix_entry_t;

typedef struct stackfix {
  /* For the caller to read. */
  int on;
  unsigned fixed;              /* processes fixed since the start (not those
                                  that had the change already) */
  unsigned refixed;            /* times a fixed process had lost it again */
  unsigned unsupported;        /* processes whose engine has no such code */
  unsigned failed;             /* processes that could not be changed */
  const char *firmware;        /* the engine last recognized: a table entry's
                                  firmwares, "found by search", or NULL */
  int list_errors;             /* failed listings in a row */
  int count;
  stackfix_entry_t procs[STACKFIX_MAX_PROCS];

  /* Private. */
  const stackfix_ops_t *ops;
  uint32_t found_offset;       /* by a search, 0 = none */
  int search_pid;              /* the process being searched, 0 = none */
  uint64_t search_pos;
  uint32_t search_hit;
  int search_hits;
  int searches;                /* finished without a single match */
  unsigned char buf[STACKFIX_BLOCK + STACKFIX_SIG_LEN];
} stackfix_t;

/* Prepares a watcher that is off. ops must stay valid. One that is all
   zeros and was never prepared stays off, whatever is asked of it. */
void stackfix_init(stackfix_t *sf, const stackfix_ops_t *ops);

/* Turns it on or off. The next tick acts on it: on fixes the running web
   processes too, off puts the shipped bytes back in all of them. Off is done
   when count is 0; until then some process still has the change. */
void stackfix_enable(stackfix_t *sf, int on);

/* One step. now_ms is a monotonic clock. Returns how many milliseconds to
   wait before the next call. While it is off and nothing is left to put
   back, a tick does nothing at all. */
int stackfix_tick(stackfix_t *sf, int64_t now_ms);

/* The watcher's pace, in milliseconds. */
#define STACKFIX_BUSY_MS   10   /* a web process is starting */
#define STACKFIX_WATCH_MS  100  /* waiting for one */
#define STACKFIX_OFF_MS   500   /* off */
#define STACKFIX_ERROR_MS 900   /* the processes could not be listed. Less than
                                   a second, which is all that usleep() has
                                   to accept */

#ifdef __cplusplus
}
#endif

#endif
