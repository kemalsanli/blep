/* stackfix on a PS5, with ps5-payload-sdk: the functions that stackfix.h
   asks for.

       static stackfix_t sf;
       static stackfix_ps5_t ps5;

       if(stackfix_ps5_needed()) {
         stackfix_init(&sf, stackfix_ps5_init(&ps5));
         stackfix_enable(&sf, 1);
         for(;;) {
           usleep(1000 * stackfix_tick(&sf, now_ms()));
         }
       }

   They use the SDK's kernel access and mdbg_copyin/mdbg_copyout: no ptrace,
   no change of memory protection, and the browser is never stopped.

   Threads: the SDK's kernel access must not be used by two threads at once,
   and dlopen() and dlsym() use it as well. A payload with several threads
   has to put one mutex around stackfix_tick() and around every use of
   those; docs/integration.md shows how.

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: MIT  */

#ifndef STACKFIX_PS5_H
#define STACKFIX_PS5_H

#include "stackfix.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct stackfix_ps5 {
  stackfix_ops_t ops;
  int64_t full_ms;             /* when every process was last listed */
  int64_t look_ms;             /* the last look of any kind */
  size_t list_size;            /* of the last listing in bytes, 0 = unknown */
  int listed;
  int top;                     /* the pid given out last, as far as known */
  int64_t top_start;           /* when that process started */
  int settled;                 /* new processes are behind this pid */
  int seen;                    /* what settled will be next ... */
  int64_t seen_ms;             /* ... and since when */
  int count;
  stackfix_proc_t known[STACKFIX_MAX_PROCS];
} stackfix_ps5_t;

/* 1 when this firmware's browser has the old format (before 6.00). */
int stackfix_ps5_needed(void);

/* Returns the operations for stackfix_init(). ps5 must stay valid. */
const stackfix_ops_t *stackfix_ps5_init(stackfix_ps5_t *ps5);

#ifdef __cplusplus
}
#endif

#endif
