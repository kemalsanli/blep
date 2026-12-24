/* stackfix on a PS5: see stackfix_ps5.h.

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: MIT  */

#include "stackfix_ps5.h"

#include <stdlib.h>
#include <string.h>

#include <unistd.h>

#include <sys/types.h>
#include <sys/sysctl.h>
#include <sys/user.h>

#include <ps5/kernel.h>
#include <ps5/mdbg.h>

int sceKernelGetProcessName(int pid, char *name);

#define FULL_MS 10000  /* list every process this often, for what the look
                          at a few pids can miss */
#define LATE_MS 500    /* ... and when the last look is this long ago */
#define AHEAD   32     /* pids after the last one that are asked for: so many
                          processes can come and go unseen before the next
                          one is only found by the full listing */
#define BEHIND  64     /* ... and before it, at most, while they are new: */
#define NEW_MS  500    /* a process gets its name some milliseconds after
                          its pid */

int
stackfix_ps5_needed(void) {
  return kernel_get_fw_version() < STACKFIX_FIXED_SINCE;
}

static int
is_web_process(int pid) {
  char name[128];

  memset(name, 0, sizeof(name));
  return !sceKernelGetProcessName(pid, name) &&
    !strcmp(name, STACKFIX_PROCESS);
}

static int
exists(int pid) {
  char name[128];

  return !sceKernelGetProcessName(pid, name);
}

static int64_t
microseconds(const struct kinfo_proc *kp) {
  return (int64_t)kp->ki_start.tv_sec * 1000000 + kp->ki_start.tv_usec;
}

/* The start time as the console gives it. Returns 0, or -1 when the process
   is gone. The console's record is a little longer than the SDK's
   kinfo_proc; the fields used here are the same. */
static int
start_time(int pid, int64_t *start) {
  int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PID, pid };
  union {
    struct kinfo_proc kp;
    char room[2048];
  } buf;
  size_t len = sizeof(buf);

  memset(&buf, 0, sizeof(buf));
  if(sysctl(mib, 4, &buf, &len, NULL, 0) || len < sizeof(buf.kp) ||
     buf.kp.ki_pid != pid) {
    return -1;
  }
  *start = microseconds(&buf.kp);
  return 0;
}

/* Start times are counted from that of this process. The console works them
   out from its clock, so all of them move when the clock is set; the
   difference does not. Ours is read before and after: when it moved, the
   clock was set in between, and the next look tries again. */
static int
start_since_ours(int pid, int64_t *start) {
  int64_t before, after;

  if(start_time(getpid(), &before) || start_time(pid, start) ||
     start_time(getpid(), &after) || before != after) {
    return -1;
  }
  *start -= before;
  return 0;
}

static void
add(stackfix_ps5_t *ps5, int pid) {
  int64_t start;
  int i;

  for(i = 0; i < ps5->count; i++) {
    if(ps5->known[i].pid == pid) {
      return;
    }
  }
  if(ps5->count < STACKFIX_MAX_PROCS && !start_since_ours(pid, &start)) {
    ps5->known[ps5->count].pid = pid;
    ps5->known[ps5->count].start = start;
    ps5->count++;
  }
}

/* Pids are given out in order, so the next web process gets one just after
   that of the newest process. That one is told by its start time and is
   remembered after it ended: the highest pid in use can be far lower (the
   browser used a hundred and was closed) or higher (the pids started again
   at the bottom). */
static void
newest(stackfix_ps5_t *ps5, int pid, int64_t start) {
  if(!ps5->listed || start > ps5->top_start ||
     (start == ps5->top_start && pid > ps5->top)) {
    if(!ps5->listed || pid < ps5->top) {
      /* The ones before it may have no name yet. */
      ps5->settled = ps5->seen = pid > BEHIND ? pid - BEHIND : 0;
    }
    ps5->listed = 1;
    ps5->top = pid;
    ps5->top_start = start;
  }
}

/* The records of all processes, to be freed, or NULL. Asking for the size
   takes the console as long as the listing itself, so the last size is
   remembered and only asked for when it is too small by now. */
static char *
every_process(stackfix_ps5_t *ps5, size_t *size) {
  int mib[3] = { CTL_KERN, KERN_PROC, KERN_PROC_PROC }, known;
  char *buf;

  do {
    known = ps5->list_size != 0;
    *size = ps5->list_size;
    ps5->list_size = 0;
    if(!known && (sysctl(mib, 3, NULL, size, NULL, 0) || !*size)) {
      return NULL;
    }
    *size += 64 * 1024;        /* processes that start in between */
    if(!(buf=malloc(*size))) {
      return NULL;
    }
    if(!sysctl(mib, 3, buf, size, NULL, 0)) {
      return buf;
    }
    free(buf);
  } while(known);
  return NULL;
}

/* Lists every process, which takes about 3 milliseconds. */
static int
list_all(stackfix_ps5_t *ps5) {
  int64_t ours, after;
  size_t size = 0, off;
  int found = 0;
  char *buf;

  if(start_time(getpid(), &ours) || !(buf=every_process(ps5, &size))) {
    return -1;
  }
  if(start_time(getpid(), &after) || after != ours) {
    free(buf);
    return -1;
  }
  ps5->count = 0;
  for(off = 0; off + sizeof(int) <= size;) {
    struct kinfo_proc kp;
    int len;

    memcpy(&len, buf + off, sizeof(len));      /* ki_structsize */
    if(len < (int)sizeof(kp) || (size_t)len > size - off) {
      break;
    }
    memcpy(&kp, buf + off, sizeof(kp));
    off += (size_t)len;
    found = 1;
    newest(ps5, kp.ki_pid, microseconds(&kp) - ours);
    if(ps5->count < STACKFIX_MAX_PROCS && is_web_process(kp.ki_pid)) {
      ps5->known[ps5->count].pid = kp.ki_pid;
      ps5->known[ps5->count].start = microseconds(&kp) - ours;
      ps5->count++;
    }
  }
  free(buf);
  ps5->list_size = off;
  return found ? 0 : -1;       /* none: records that are not as expected */
}

static int
op_list(void *ctx, int64_t now, stackfix_proc_t *out, int max) {
  stackfix_ps5_t *ps5 = ctx;
  int i, kept = 0, pid, from;
  int64_t start;

  if(!ps5->listed || now - ps5->full_ms >= FULL_MS ||
     now - ps5->look_ms >= LATE_MS || now < ps5->look_ms) {
    if(list_all(ps5)) {
      return -1;
    }
    ps5->full_ms = now;
  } else {
    /* Only names are asked for, which takes a microsecond or two each. */
    for(i = 0; i < ps5->count; i++) {
      if(is_web_process(ps5->known[i].pid)) {
        ps5->known[kept++] = ps5->known[i];
      }
    }
    ps5->count = kept;
    from = ps5->top;
    for(pid = from + 1; pid <= from + AHEAD; pid++) {
      if(exists(pid) && !start_since_ours(pid, &start)) {
        newest(ps5, pid, start);
      }
    }
    from = ps5->settled;
    if(from < ps5->top - BEHIND) {
      from = ps5->top - BEHIND;
    }
    for(pid = from + 1; pid <= ps5->top; pid++) {
      if(is_web_process(pid)) {
        add(ps5, pid);
      }
    }
  }
  ps5->look_ms = now;
  /* Pids up to settled were there for at least NEW_MS and have their names. */
  if(now - ps5->seen_ms >= NEW_MS || now < ps5->seen_ms) {
    ps5->settled = ps5->seen;
    ps5->seen = ps5->top;
    ps5->seen_ms = now;
  }
  for(i = 0; i < ps5->count && i < max; i++) {
    out[i] = ps5->known[i];
  }
  return i;
}

static int
op_engine(void *ctx, int pid, uint64_t *base) {
  uint32_t handle = 0, there = 0;
  intptr_t addr;

  (void)ctx;
  /* The SDK remembers where it found a pid and does not notice when that
     belongs to another process by now: its modules are not what is asked
     for. */
  if(!(addr=kernel_get_proc(pid)) ||
     kernel_copyout(addr + KERNEL_OFFSET_PROC_P_PID, &there,
                    sizeof(there)) ||
     there != (uint32_t)pid) {
    return -1;
  }
  if(kernel_dynlib_handle(pid, STACKFIX_ENGINE, &handle) ||
     !(addr=kernel_dynlib_mapbase_addr(pid, handle))) {
    return -1;
  }
  *base = (uint64_t)addr;
  return 0;
}

/* mdbg_copyout() can report success without having copied everything. The
   end of the buffer shows it: it still holds what was put there before. */
static int
op_read(void *ctx, int pid, uint64_t addr, void *buf, size_t len) {
  static const unsigned char marks[2] = { 0xa5, 0x5a };
  size_t tail = len < 8 ? len : 8, i;
  int round;

  (void)ctx;
  for(round = 0; round < 2; round++) {
    const unsigned char *end = (const unsigned char *)buf + len - tail;

    memset(buf, marks[round], len);
    if(mdbg_copyout(pid, (intptr_t)addr, buf, len)) {
      return -1;
    }
    for(i = 0; i < tail && end[i] == marks[round]; i++) {
    }
    if(i < tail) {
      return 0;
    }
  }
  return -1;
}

static int
op_write(void *ctx, int pid, uint64_t addr, const void *buf, size_t len) {
  (void)ctx;
  return mdbg_copyin(pid, buf, (intptr_t)addr, len) ? -1 : 0;
}

const stackfix_ops_t *
stackfix_ps5_init(stackfix_ps5_t *ps5) {
  memset(ps5, 0, sizeof(*ps5));
  ps5->ops.list = op_list;
  ps5->ops.engine = op_engine;
  ps5->ops.read = op_read;
  ps5->ops.write = op_write;
  ps5->ops.ctx = ps5;
  return &ps5->ops;
}
