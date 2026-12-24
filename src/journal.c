/* blep - journal: see journal.h.

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#if defined(__APPLE__)
#define _DARWIN_C_SOURCE
#endif

#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#if !defined(__APPLE__)             /* <signal.h> has it there */
#include <ucontext.h>
#endif

#include "journal.h"
#include "platform.h"
#include "version.h"

#define LINE_MAX_LEN 400
#define ENDED        "blep ended"

#define WAITING_MAX  4096
#define CRASH_MAX    160               /* the line of a crash */
#define JOURNAL_FULL (JOURNAL_MAX - WAITING_MAX - CRASH_MAX)  /* room for both */

/* The lines that wait. */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_waiting[WAITING_MAX];
static size_t g_waiting_len;
static char g_last[LINE_MAX_LEN];      /* without its time */
static int g_again;                    /* so often it came after that */
static char g_last_stamp[24];

/* The file. Taken before g_lock. */
static pthread_mutex_t g_file_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile sig_atomic_t g_fd = -1;
static size_t g_size;

int main(int argc, char **argv);


static void
file_path(char *out, size_t outsz, const char *end) {
  snprintf(out, outsz, "%s/log%s", platform_state_dir(), end);
}

static char *
digits(char *p, int64_t v, int n) {
  int i;

  for(i = n - 1; i >= 0; i--, v /= 10) {
    p[i] = (char)('0' + v % 10);
  }
  return p + n;
}

/* "2026-12-23 20:16:07 ", in UTC. No library call: also for a signal's
   handler. The date is Howard Hinnant's civil_from_days. */
static size_t
stamp(char out[24]) {
  int64_t t = (int64_t)time(NULL), day, era, doe, yoe, doy, mp;
  char *p = out;

  t = t < 0 ? 0 : t;
  day = t / 86400 + 719468;
  era = day / 146097;
  doe = day - era * 146097;
  yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  mp = (5 * doy + 2) / 153;
  p = digits(p, yoe + era * 400 + (mp >= 10), 4);
  *p++ = '-';
  p = digits(p, mp < 10 ? mp + 3 : mp - 9, 2);
  *p++ = '-';
  p = digits(p, doy - (153 * mp + 2) / 5 + 1, 2);
  *p++ = ' ';
  p = digits(p, t % 86400 / 3600, 2);
  *p++ = ':';
  p = digits(p, t % 3600 / 60, 2);
  *p++ = ':';
  p = digits(p, t % 60, 2);
  *p++ = ' ';
  *p = 0;
  return (size_t)(p - out);
}

/* The file's text from byte from on. Call with g_file_lock held. */
static char *
load(size_t from, size_t *len) {
  char path[256], *text;
  ssize_t n;
  int fd;

  file_path(path, sizeof(path), "");
  *len = 0;
  if(!(text=malloc(JOURNAL_MAX + 1))) {
    return NULL;
  }
  if((fd=open(path, O_RDONLY)) >= 0) {
    if(lseek(fd, (off_t)from, SEEK_SET) >= 0) {
      while(*len < JOURNAL_MAX &&
            (n=read(fd, text + *len, JOURNAL_MAX - *len)) > 0) {
        *len += (size_t)n;
      }
    }
    close(fd);
  }
  text[*len] = 0;
  return text;
}

/* Keeps the newer half. Call with g_file_lock held. */
static void
shorten(void) {
  char path[256], tmp[256], *text, *p;
  size_t len, from = g_size > JOURNAL_MAX / 2 ? g_size - JOURNAL_MAX / 2 : 0;
  int fd, old = g_fd;

  if(!(text=load(from, &len))) {
    return;
  }
  p = strchr(text, '\n');              /* from the next whole line */
  p = p ? p + 1 : text;
  len -= (size_t)(p - text);
  file_path(path, sizeof(path), "");
  file_path(tmp, sizeof(tmp), ".new");
  if((fd=open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND, 0600)) >= 0) {
    if(write(fd, p, len) == (ssize_t)len && !rename(tmp, path)) {
      g_size = len;
      if(old < 0) {
        g_fd = fd;
      } else {               /* the number stays: a crash may be using it */
        dup2(fd, old);
        close(fd);
      }
    } else {
      close(fd);
      unlink(tmp);
    }
  }
  free(text);
}

/* Call with g_lock held. */
static void
put(const char *when, const char *text) {
  int n = snprintf(g_waiting + g_waiting_len, WAITING_MAX - g_waiting_len,
                   "%s%s\n", when, text);

  if(n > 0 && (size_t)n < WAITING_MAX - g_waiting_len) {
    g_waiting_len += (size_t)n;
  }                                    /* else there is no room: left out */
}

/* Writes how often the last line came again. Call with g_lock held. */
static void
put_again(void) {
  char text[64];

  if(g_again) {
    snprintf(text, sizeof(text), "(the same %d more time%s)", g_again,
             g_again == 1 ? "" : "s");
    put(g_last_stamp, text);
    g_again = 0;
  }
}

static void
add(const char *text) {
  char when[24], line[LINE_MAX_LEN];
  char *p;

  snprintf(line, sizeof(line), "%s", text);
  for(p = line; *p; p++) {             /* one line is one event */
    if((unsigned char)*p < 0x20 || *p == 0x7f) {
      *p = ' ';
    }
  }
  stamp(when);
  pthread_mutex_lock(&g_lock);
  if(!strcmp(line, g_last)) {
    g_again++;
    memcpy(g_last_stamp, when, sizeof(g_last_stamp));
  } else {
    put_again();
    put(when, line);
    memcpy(g_last, line, sizeof(g_last));
  }
  pthread_mutex_unlock(&g_lock);
}

void
journal_flush(void) {
  static char lines[WAITING_MAX];      /* g_file_lock's */
  size_t n;

  pthread_mutex_lock(&g_file_lock);
  pthread_mutex_lock(&g_lock);
  n = g_fd < 0 ? 0 : g_waiting_len;
  memcpy(lines, g_waiting, n);
  g_waiting_len -= n;
  pthread_mutex_unlock(&g_lock);
  if(n && g_size + n > JOURNAL_FULL) {
    shorten();
  }
  if(n && g_size + n <= JOURNAL_FULL && write(g_fd, lines, n) == (ssize_t)n) {
    g_size += n;
  }
  pthread_mutex_unlock(&g_file_lock);
}

void
journal(const char *fmt, ...) {
  char text[LINE_MAX_LEN];
  va_list ap;

  va_start(ap, fmt);
  vsnprintf(text, sizeof(text), fmt, ap);
  va_end(ap);
  add(text);
}


/* ---- a crash of blep itself ---------------------------------------------- */

static size_t
text_at(char *out, const char *text) {
  size_t n = strlen(text);

  memcpy(out, text, n);
  return n;
}

static size_t
hex_at(char *out, uint64_t v) {
  size_t n = 0;
  int i;

  for(i = 60; i > 0 && !(v >> i & 15); i -= 4) {
  }
  for(; i >= 0; i -= 4) {
    out[n++] = "0123456789abcdef"[v >> i & 15];
  }
  return n;
}

/* Where in the code, as a distance from main: nm on a build of the same
   source that is not stripped has the rest. Only what is allowed in a
   handler: no lock, no allocation. */
static void
crashed(int sig, siginfo_t *info, void *context) {
  const ucontext_t *uc = context;
  char line[CRASH_MAX];
  uint64_t pc = 0, base = (uint64_t)(uintptr_t)main;
  size_t n;

#if defined(__APPLE__) && defined(__aarch64__)
  pc = (uint64_t)__darwin_arm_thread_state64_get_pc(uc->uc_mcontext->__ss);
#elif defined(__APPLE__)
  pc = uc->uc_mcontext->__ss.__rip;
#elif defined(__FreeBSD__) || defined(__PROSPERO__)
  pc = (uint64_t)uc->uc_mcontext.mc_rip;
#else
  (void)uc;
#endif
  n = stamp(line);
  n += text_at(line + n, "blep crashed: signal ");
  n = (size_t)(digits(line + n, sig, 2) - line);
  n += text_at(line + n, " at main");
  n += text_at(line + n, pc < base ? "-0x" : "+0x");
  n += hex_at(line + n, pc < base ? base - pc : pc - base);
  n += text_at(line + n, ", address 0x");
  n += hex_at(line + n, (uint64_t)(uintptr_t)info->si_addr);
  line[n++] = '\n';
  if(g_fd >= 0 && (write(g_fd, g_waiting, g_waiting_len) < 0 ||
                   write(g_fd, line, n) < 0)) {
    /* nothing more can be done */
  }
  raise(sig);                          /* now without this handler */
}

void
journal_start(void) {
  static const int SIGNALS[] = { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT };
  char path[256], firmware[32], *text, *p;
  struct sigaction sa;
  size_t len, i;
  int fd, ended = 1;

  pthread_mutex_lock(&g_file_lock);
  file_path(path, sizeof(path), "");
  if((fd=open(path, O_WRONLY | O_CREAT | O_APPEND, 0600)) >= 0) {
    off_t size = lseek(fd, 0, SEEK_END);

    g_size = size > 0 ? (size_t)size : 0;
  }
  if((text=load(g_size > JOURNAL_MAX ? g_size - JOURNAL_MAX : 0, &len))) {
    int cut = len && text[len - 1] != '\n';

    if(cut && fd >= 0 && write(fd, "\n", 1) == 1) {
      g_size++;              /* the next line is one of its own */
    } else if(len) {
      text[len - 1] = 0;
    }
    p = strrchr(text, '\n');
    p = p ? p + 1 : text;
    ended = !len || (!cut && (strstr(p, ENDED) || strstr(p, "blep crashed")));
    free(text);
  }
  g_fd = fd;
  pthread_mutex_unlock(&g_file_lock);
  if(!ended) {
    journal("the last run did not end by itself: the console went off or "
            "crashed, or blep was stopped");
  }
  platform_firmware(firmware, sizeof(firmware));
  journal("blep " BLEP_VERSION " started, firmware %s", firmware);
  journal_flush();

  memset(&sa, 0, sizeof(sa));
  sa.sa_sigaction = crashed;
  /* Once, and not blocked meanwhile: a fault in the handler ends blep. */
  sa.sa_flags = SA_SIGINFO | (int)SA_RESETHAND | SA_NODEFER;
  sigemptyset(&sa.sa_mask);
  for(i = 0; i < sizeof(SIGNALS) / sizeof(*SIGNALS); i++) {
    sigaction(SIGNALS[i], &sa, NULL);
  }
}

void
journal_end(const char *why) {
  journal(ENDED ": %s", why);
  journal_flush();
}

int
journal_read(char **text, size_t *len) {
  pthread_mutex_lock(&g_lock);
  put_again();
  pthread_mutex_unlock(&g_lock);
  journal_flush();
  pthread_mutex_lock(&g_file_lock);
  *text = load(0, len);
  pthread_mutex_unlock(&g_file_lock);
  return *text ? 0 : -1;
}
