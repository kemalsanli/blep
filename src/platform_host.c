/* blep: a simulated console for desktop builds (make host).

   The installer is replaced by a small downloader that behaves like the
   console's: it reads the package in 16 MiB Range requests and reports its
   progress through platform_install_status. Only http:// URLs work in
   this stand-in for the console's HTTP library; blep's own client
   (http.c, tls.c) is the same code as on the console. Nothing is
   installed.

   With BLEP_SIM_PATTERN (or a job name that starts with "sim:") the
   downloader instead follows what was measured of the console's installer
   on firmware 4.03: its probes, its grid of 18 MiB (PS5 packages) or
   16 MiB (PS4 packages) requests, two in flight on connections it keeps,
   and what it does on a redirect, a short response, a pause and a cancel.
   See "the installer's measured patterns" below.

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <sys/types.h>
#ifdef __APPLE__
#include <sys/random.h>
#include <sys/sysctl.h>
#endif

#include "http.h"
#include "platform.h"
#include "stackfix.h"
#include "util.h"
#include "version.h"


void
platform_init(void) {
}

void
platform_firmware(char *out, size_t outsz) {
  snprintf(out, outsz, "none (desktop build)");
}

const char *
platform_state_dir(void) {
  const char *tmp = getenv("TMPDIR");

  return tmp && tmp[0] ? tmp : "/tmp";
}

/* BLEP_APP_DIR: a folder that stands for /user/app (tests). Without it
   there is none, so the tile cannot be added. BLEP_APP_REFUSED=<code> is
   what the console's installer answers. */
const char *
platform_app_dir(void) {
  const char *dir = getenv("BLEP_APP_DIR");

  return dir && dir[0] ? dir : "/nonexistent";
}

int
platform_app_register(const char *title_id) {
  const char *code = getenv("BLEP_APP_REFUSED");

  platform_log("app %s registered", title_id);
  return code ? (int)strtoul(code, NULL, 16) : 0;
}

/* Installed is what has a folder in BLEP_APP_DIR. */
int
platform_app_exists(const char *title_id) {
  char path[1024];

  if(!getenv("BLEP_APP_DIR")) {
    return -1;
  }
  snprintf(path, sizeof(path), "%s/%s", platform_app_dir(), title_id);
  return !access(path, F_OK);
}

static const char *const SPACE_PATHS[] = { "/", NULL };

/* BLEP_FAKE_FREE=<bytes> pretends the disk has that much room (tests). */
static int
fake_free_space(uint64_t *free_bytes, uint64_t *total_bytes, char *where,
                size_t wheresz) {
  const char *fake = getenv("BLEP_FAKE_FREE");

  if(!fake || !fake[0]) {
    return -1;
  }
  *free_bytes = strtoull(fake, NULL, 10);
  *total_bytes = *free_bytes * 2;
  snprintf(where, wheresz, "/fake");
  return 0;
}

int
platform_free_space(uint64_t *free_bytes, uint64_t *total_bytes,
                    char *where, size_t wheresz) {
  int i, found = -1;

  *free_bytes = 0;
  *total_bytes = 0;
  if(!fake_free_space(free_bytes, total_bytes, where, wheresz)) {
    return 0;
  }
  for(i = 0; SPACE_PATHS[i]; i++) {
    struct statvfs sv;
    uint64_t avail;

    struct stat st, parent;
    char up[64];
    uint64_t unit;

    /* An empty mount point reports its parent's disk: skip it. */
    snprintf(up, sizeof(up), "%s/..", SPACE_PATHS[i]);
    if(stat(SPACE_PATHS[i], &st) || (i && !stat(up, &parent) &&
                                      st.st_dev == parent.st_dev)) {
      continue;
    }
    if(statvfs(SPACE_PATHS[i], &sv) || !sv.f_blocks) {
      continue;
    }
    unit = sv.f_frsize ? sv.f_frsize : sv.f_bsize;
    avail = (uint64_t)sv.f_bavail * unit;
    if(found < 0 || avail > *free_bytes) {
      *free_bytes = avail;
      *total_bytes = (uint64_t)sv.f_blocks * unit;
      snprintf(where, wheresz, "%s", SPACE_PATHS[i]);
      found = 0;
    }
  }
  return found;
}

int
platform_process_start(int pid, int64_t *start_us) {
#ifdef __APPLE__
  int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PID, pid };
  struct kinfo_proc kp;
  size_t len = sizeof(kp);

  memset(&kp, 0, sizeof(kp));
  if(sysctl(mib, 4, &kp, &len, NULL, 0) || len < sizeof(kp) ||
     kp.kp_proc.p_pid != pid) {
    return -1;
  }
  *start_us = (int64_t)kp.kp_proc.p_starttime.tv_sec * 1000000 +
    kp.kp_proc.p_starttime.tv_usec;
  return 0;
#else
  char path[64], buf[1024], *p;
  unsigned long long ticks;
  FILE *f;
  int i;

  snprintf(path, sizeof(path), "/proc/%d/stat", pid);
  if(!(f=fopen(path, "r"))) {
    return -1;
  }
  p = fgets(buf, sizeof(buf), f);
  fclose(f);
  if(!p || !(p=strrchr(buf, ')'))) {
    return -1;
  }
  for(i = 0; i < 20 && p; i++) {   /* field 22: start time in ticks */
    p = strchr(p + 1, ' ');
  }
  if(!p || sscanf(p, " %llu", &ticks) != 1) {
    return -1;
  }
  *start_us = (int64_t)ticks;
  return 0;
#endif
}

void
platform_log(const char *fmt, ...) {
  static int quiet = -1;
  va_list ap;

  if(quiet < 0) {
    quiet = getenv("BLEP_LOG_QUIET") != NULL;   /* tests with many rounds */
  }
  if(quiet) {
    return;
  }

  flockfile(stderr);     /* a line stays in one piece, whoever else writes */
  fprintf(stderr, "[blep] ");
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fprintf(stderr, "\n");
  funlockfile(stderr);
}

void
platform_notify(const char *fmt, ...) {
  va_list ap;

  flockfile(stderr);
  fprintf(stderr, "[blep] notify: ");
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fprintf(stderr, "\n");
  funlockfile(stderr);
}


/* ---- upstream HTTP client (http:// only) -------------------------------- */

struct fetch {
  int fd;
  char *pending;      /* body bytes read together with the headers */
  size_t pending_len;
  size_t pending_off;
  int64_t remaining;  /* -1 when the length is unknown */
};

static int
parse_url(const char *url, char *host, size_t hostsz, char *port,
          size_t portsz, const char **path) {
  const char *p, *slash, *colon;
  size_t n;

  if(strncmp(url, "http://", 7)) {
    return -1;
  }
  p = url + 7;
  slash = strchr(p, '/');
  *path = slash ? slash : "/";
  n = slash ? (size_t)(slash - p) : strlen(p);
  colon = memchr(p, ':', n);
  if(colon) {
    snprintf(port, portsz, "%.*s", (int)(n - (size_t)(colon - p) - 1),
             colon + 1);
    n = (size_t)(colon - p);
  } else {
    snprintf(port, portsz, "80");
  }
  if(!n || n >= hostsz) {
    return -1;
  }
  memcpy(host, p, n);
  host[n] = 0;
  return 0;
}

static void
header_value(const char *headers, const char *name, char *out, size_t outsz) {
  size_t name_len = strlen(name);
  const char *p = headers;

  out[0] = 0;
  while((p=strchr(p, '\n'))) {
    p++;
    if(!strncasecmp(p, name, name_len) && p[name_len] == ':') {
      const char *v = p + name_len + 1;
      size_t n;

      while(*v == ' ') {
        v++;
      }
      n = strcspn(v, "\r\n");
      if(n >= outsz) {
        n = outsz - 1;
      }
      memcpy(out, v, n);
      out[n] = 0;
      return;
    }
  }
}

/* BLEP_TEST_HOSTS="name=ip,...": names the tests point at this computer. */
static const char *
mapped_host(const char *host, char *mapped, size_t mappedsz) {
  const char *map = getenv("BLEP_TEST_HOSTS");
  size_t hl = strlen(host);
  const char *p = map;

  while(p && *p) {
    size_t n = strcspn(p, ",");

    if(n > hl + 1 && !strncasecmp(p, host, hl) && p[hl] == '=' &&
       n - hl - 1 < mappedsz) {
      snprintf(mapped, mappedsz, "%.*s", (int)(n - hl - 1), p + hl + 1);
      return mapped;
    }
    p += n;
    if(*p == ',') {
      p++;
    }
  }
  return host;
}

int
platform_resolve(const char *host, int port, platform_addr_t *addrs,
                 int max) {
  struct addrinfo hints, *res, *ai;
  char mapped[64], service[16];
  int n = 0;

  host = mapped_host(host, mapped, sizeof(mapped));
  snprintf(service, sizeof(service), "%d", port);
  memset(&hints, 0, sizeof(hints));
  hints.ai_socktype = SOCK_STREAM;
  if(getaddrinfo(host, service, &hints, &res)) {
    return -1;
  }
  for(ai = res; ai && n < max; ai = ai->ai_next) {
    if(ai->ai_addrlen > sizeof(addrs[n].sa)) {
      continue;
    }
    memset(&addrs[n], 0, sizeof(addrs[n]));
    memcpy(&addrs[n].sa, ai->ai_addr, ai->ai_addrlen);
    addrs[n].len = ai->ai_addrlen;
    n++;
  }
  freeaddrinfo(res);
  return n ? n : -1;
}

int
platform_random(void *buf, size_t len) {
  unsigned char *p = buf;

  while(len) {
    size_t n = len > 256 ? 256 : len;   /* getentropy's limit per call */

    if(getentropy(p, n)) {
      return -1;
    }
    p += n;
    len -= n;
  }
  return 0;
}


/* ---- the clock ---------------------------------------------------------- */

/* The computer's clock is never changed. The time blep sets is kept as a
   difference to it, which platform_time_us adds. */
static _Atomic int64_t g_clock_shift;

static int64_t
computer_time_us(void) {
  struct timeval tv;

  gettimeofday(&tv, NULL);
  return (int64_t)tv.tv_sec * 1000000 + tv.tv_usec;
}

int64_t
platform_time_us(void) {
  return computer_time_us() + atomic_load(&g_clock_shift);
}

int
platform_set_time(int64_t unix_us) {
  int64_t shift = unix_us - computer_time_us();

  atomic_store(&g_clock_shift, shift);
  platform_log("simulated clock set: %+lld ms from the computer's clock",
               (long long)(shift / 1000));
  return 0;
}

static int
connect_to(const char *host, const char *port) {
  struct timeval tv = { 30, 0 };
  platform_addr_t addrs[8];
  int i, n, fd = -1;

  n = platform_resolve(host, atoi(port), addrs, 8);
  for(i = 0; i < n; i++) {
    if((fd=socket(addrs[i].sa.ss_family, SOCK_STREAM, 0)) < 0) {
      continue;
    }
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    if(!connect(fd, (struct sockaddr *)&addrs[i].sa, addrs[i].len)) {
      break;
    }
    close(fd);
    fd = -1;
  }
  return fd;
}

static fetch_t *
fetch_open(const char *url, int flags, const char *range, fetch_head_t *head,
           char *err, size_t errsz) {
  int head_only = flags & FETCH_HEAD;
  char current[4096];
  int hops;

  memset(head, 0, sizeof(*head));
  head->length = -1;
  snprintf(current, sizeof(current), "%s", url);

  for(hops = 0; hops < 6; hops++) {
    char host[256], port[16], req[4608], buf[16384], value[2048];
    const char *path;
    size_t len = 0;
    char *end = NULL;
    fetch_t *f;
    int fd, n;

    if(parse_url(current, host, sizeof(host), port, sizeof(port), &path)) {
      snprintf(err, errsz, "only http:// works in the desktop build");
      head->local = 1;
      return NULL;
    }
    if((fd=connect_to(host, port)) < 0) {
      snprintf(err, errsz, "cannot connect to %s:%s", host, port);
      return NULL;
    }
    n = snprintf(req, sizeof(req),
                 "%s %s HTTP/1.0\r\nHost: %s:%s\r\nUser-Agent: blep/%s\r\n"
                 "%s%s%s\r\n",
                 head_only ? "HEAD" : "GET", path, host, port, BLEP_VERSION,
                 range ? "Range: " : "", range ? range : "",
                 range ? "\r\n" : "");
    if(n < 0 || (size_t)n >= sizeof(req) || send(fd, req, (size_t)n, 0) != n) {
      close(fd);
      snprintf(err, errsz, "send failed");
      return NULL;
    }
    while(len < sizeof(buf) - 1) {
      ssize_t r = recv(fd, buf + len, sizeof(buf) - 1 - len, 0);

      if(r <= 0) {
        break;
      }
      len += (size_t)r;
      buf[len] = 0;
      if((end=strstr(buf, "\r\n\r\n"))) {
        break;
      }
    }
    if(!end) {
      close(fd);
      snprintf(err, errsz, "bad response");
      return NULL;
    }
    end[2] = 0;
    if(sscanf(buf, "HTTP/%*d.%*d %d", &head->status) != 1) {
      close(fd);
      snprintf(err, errsz, "bad status line");
      return NULL;
    }

    if(head->status >= 300 && head->status < 400 &&
       !(flags & FETCH_NO_REDIRECT)) {
      header_value(buf, "Location", value, sizeof(value));
      close(fd);
      if(!value[0]) {
        snprintf(err, errsz, "redirect without Location");
        return NULL;
      }
      if(value[0] == '/') {
        char base[2048];

        snprintf(base, sizeof(base), "http://%s:%s%s", host, port, value);
        snprintf(current, sizeof(current), "%s", base);
      } else {
        snprintf(current, sizeof(current), "%s", value);
      }
      continue;
    }

    if(!(f=calloc(1, sizeof(*f)))) {
      close(fd);
      snprintf(err, errsz, "out of memory");
      return NULL;
    }
    f->fd = fd;
    f->remaining = -1;
    header_value(buf, "Content-Length", value, sizeof(value));
    if(value[0]) {
      head->length = strtoll(value, NULL, 10);
      f->remaining = head_only ? 0 : head->length;
    }
    header_value(buf, "Content-Range", head->content_range,
                 sizeof(head->content_range));
    header_value(buf, "Last-Modified", head->last_modified,
                 sizeof(head->last_modified));
    header_value(buf, "Accept-Ranges", value, sizeof(value));
    head->accept_ranges = !strcasecmp(value, "bytes");
    if(head_only) {
      f->remaining = 0;
    }
    len -= (size_t)(end + 4 - buf);
    if(len && !head_only) {
      if(!(f->pending=malloc(len))) {
        platform_fetch_close(f);
        snprintf(err, errsz, "out of memory");
        return NULL;
      }
      memcpy(f->pending, end + 4, len);
      f->pending_len = len;
    }
    return f;
  }

  snprintf(err, errsz, "too many redirects");
  return NULL;
}

fetch_t *
platform_fetch_open(const char *url, int flags, const char *range,
                    fetch_head_t *head, char *err, size_t errsz) {
  return fetch_open(url, flags, range, head, err, errsz);
}

long
platform_fetch_read(fetch_t *f, void *buf, size_t n) {
  ssize_t r;

  if(f->remaining == 0) {
    return 0;
  }
  if(f->remaining > 0 && (int64_t)n > f->remaining) {
    n = (size_t)f->remaining;
  }
  if(f->pending_off < f->pending_len) {
    size_t left = f->pending_len - f->pending_off;

    if(n > left) {
      n = left;
    }
    memcpy(buf, f->pending + f->pending_off, n);
    f->pending_off += n;
    r = (ssize_t)n;
  } else {
    r = recv(f->fd, buf, n, 0);
    if(r < 0) {
      return -1;
    }
    if(r == 0) {
      return f->remaining > 0 ? -1 : 0;
    }
  }
  if(f->remaining > 0) {
    f->remaining -= r;
  }
  return (long)r;
}

void
platform_fetch_close(fetch_t *f) {
  if(!f) {
    return;
  }
  close(f->fd);
  free(f->pending);
  free(f);
}


/* ---- simulated installer ------------------------------------------------ */

#define SIM_MAX   64
#define SIM_CHUNK (16 * 1024 * 1024)

/* Simulated error codes; they are not the console's codes. */
#define SIM_ERR_FETCH 0x80990033
#define SIM_ERR_URI   0x80990001

typedef struct sim {
  int used;
  char content_id[CONTENT_ID_MAX];
  char uri[4096];
  uint64_t done;
  uint64_t total;
  int error;
  char error_text[128];
  int finished;
  int cancelled;      /* by the user, on the console */
  int held;           /* paused there */
  int mute;           /* its status is never told */
  time_t finished_at;
} sim_t;

static pthread_mutex_t g_sim_lock = PTHREAD_MUTEX_INITIALIZER;
static sim_t g_sims[SIM_MAX];
static int g_sim_counter;

static void
sim_fail(sim_t *s, const char *why) {
  pthread_mutex_lock(&g_sim_lock);
  s->error = SIM_ERR_FETCH;
  snprintf(s->error_text, sizeof(s->error_text), "%s", why);
  s->finished = 1;
  s->finished_at = time(NULL);
  pthread_mutex_unlock(&g_sim_lock);
}

/* Reads the whole package the way the console does: in Range chunks. */
static void *
sim_main(void *arg) {
  sim_t *s = arg;
  enum { BUF_SIZE = 256 * 1024 };
  char *buf;
  uint64_t offset = 0, total = 0;
  char range[64], err[256];
  fetch_head_t head;
  int cancelled = 0;
  fetch_t *f;
  long n;

  if(!(f=platform_fetch_open(s->uri, 0, "bytes=0-0", &head, err,
                             sizeof(err)))) {
    sim_fail(s, err);
    return NULL;
  }
  platform_fetch_close(f);
  if(head.status == 206 && head.content_range[0]) {
    const char *slash = strchr(head.content_range, '/');

    total = slash ? strtoull(slash + 1, NULL, 10) : 0;
  } else if(head.status == 200 && head.length > 0) {
    total = (uint64_t)head.length;
  }
  if(!total) {
    snprintf(err, sizeof(err), "HTTP %d", head.status);
    sim_fail(s, err);
    return NULL;
  }
  pthread_mutex_lock(&g_sim_lock);
  s->total = total;
  pthread_mutex_unlock(&g_sim_lock);

  if(!(buf=malloc(BUF_SIZE))) {
    sim_fail(s, "out of memory");
    return NULL;
  }
  while(offset < total) {
    uint64_t last = offset + SIM_CHUNK - 1;

    if(last >= total) {
      last = total - 1;
    }
    snprintf(range, sizeof(range), "bytes=%llu-%llu",
             (unsigned long long)offset, (unsigned long long)last);
    if(!(f=platform_fetch_open(s->uri, 0, range, &head, err, sizeof(err)))) {
      free(buf);
      sim_fail(s, err);
      return NULL;
    }
    if(head.status != 206 && head.status != 200) {
      platform_fetch_close(f);
      free(buf);
      snprintf(err, sizeof(err), "HTTP %d", head.status);
      sim_fail(s, err);
      return NULL;
    }
    while(!cancelled && (n=platform_fetch_read(f, buf, BUF_SIZE)) > 0) {
      offset += (uint64_t)n;
      pthread_mutex_lock(&g_sim_lock);
      s->done = offset;
      cancelled = s->cancelled;
      pthread_mutex_unlock(&g_sim_lock);
    }
    platform_fetch_close(f);
    if(cancelled) {
      platform_log("sim: cancelled at %llu", (unsigned long long)offset);
      break;
    }
    if(n < 0 || (offset <= last && offset < total)) {
      free(buf);
      sim_fail(s, n < 0 ? "read failed" : "short read");
      return NULL;
    }
  }
  free(buf);

  pthread_mutex_lock(&g_sim_lock);
  s->finished = 1;
  s->finished_at = time(NULL);
  pthread_mutex_unlock(&g_sim_lock);
  return NULL;
}

/* ---- the installer's measured patterns -----------------------------------

   BLEP_SIM_PATTERN=<pattern>[:<n>[:<m>]], measured on the console unless
   said otherwise:

   ps5      bytes=0-3; bytes=0-65535 three times; a 64 KiB block 11 MiB
            before the end three times; those last 11 MiB; then the file
            from byte 0 in requests of 18 MiB, two in flight, each lane on
            a connection it keeps.
   ps4      bytes=0-3; bytes=0-65535 five times; bytes=65536-7340031; then
            requests of 16 MiB from byte 7340032, two in flight.
   pause:<seconds>[:<MiB>]   ps5; after <MiB> (64) it stops reading for
            that long, connections open, then goes on. It stops at the start
            of a request: the end of one can fit into the sockets' buffers
            (10 MiB on Linux), and then no response is left hanging.
   cancel:<MiB>[:<seconds>]  ps5; after <MiB> it closes its connections;
            <seconds> (8) later it does not know the install any more.
   hold:<seconds>[:<MiB>]    ps5; the user pauses it under Downloads after
            <MiB> (8): it closes its connections, reports "paused", and
            goes on that much later from the first missing byte.
   slow:<KiB per second>     ps5, read at that rate.
   mute     ps5, but the installer never says a word about it. Not measured:
            a firmware whose answers blep cannot read.
   silent   ps5, but once it is installed it does not say "playable", it does
            not know it any more. Not measured: what blep sees when it asks
            too late.
   seek     ps5, but the first requests of the grid are asked for out of
            order on one lane (forward, back, forward, ...), then the rest
            on two lanes. Not measured; a client that does not read in
            order.

   In every pattern, as measured: a 302 is followed and that lane asks the
   redirect's target from then on; a response that ends short is asked for
   again from exactly the first missing byte, on a new connection.

   With BLEP_SIM_VERIFY=1 every byte read is checked against the test
   server's /gen/ files, whose 8-byte words hold their own offsets. */

#define PAT_BUF      (256 * 1024)
#define PAT_LANES    2
#define PAT_PROBE    65536
#define PAT_TAIL     (11u << 20)
#define PAT_EMPTY_MAX 5      /* tries in a row that brought no byte */
#define PAT_HANGS    (16u << 20)  /* more than the sockets' buffers take */

typedef struct pattern {
  sim_t *s;
  char kind[16];
  long arg, arg2;
  int verify;
  uint64_t total;
  uint64_t grid, body;        /* request length; where the grid starts */
  pthread_mutex_t lock;
  pthread_mutex_t turn;       /* held from taking a request's number until it
                                 is answered: they reach the relay in order */
  uint64_t *order;            /* request numbers, in the order asked */
  uint64_t count, taken;
  uint64_t read_bytes;        /* body bytes read, of the grid */
  int64_t started_at, pause_until;
  int paused;
  atomic_int hold;            /* counts the user's pauses: 0 or 1 */
  atomic_int cancel, failed;  /* read by the lanes without the lock */
  char err[128];
} pattern_t;

typedef struct lane {
  pattern_t *p;
  http_t *h;
  char base[4096];            /* what this lane asks */
  char *buf;
} lane_t;

static http_t *
lane_client(void) {
  http_opts_t opts;

  memset(&opts, 0, sizeof(opts));
  opts.keep_alive = 1;
  opts.io_ms = 150000;   /* the installer waits long for bytes */
  return http_new(&opts);
}

static void
pattern_fail(pattern_t *p, const char *fmt, ...) {
  va_list ap;

  pthread_mutex_lock(&p->lock);
  if(!p->failed) {
    p->failed = 1;
    va_start(ap, fmt);
    vsnprintf(p->err, sizeof(p->err), fmt, ap);
    va_end(ap);
  }
  pthread_mutex_unlock(&p->lock);
}

/* 0 when buf holds the bytes a /gen/ file has at offset pos. */
static int
gen_check(const unsigned char *buf, size_t n, uint64_t pos, uint64_t *bad) {
  size_t i;

  for(i = 0; i < n; i++) {
    uint64_t at = pos + i, word = at & ~7ULL;
    unsigned char want = word ? (unsigned char)(word >> (8 * (at & 7))) :
                         (unsigned char)"\x7f" "CNT\0\0\0\0"[at];

    if(buf[i] != want) {
      *bad = at;
      return -1;
    }
  }
  return 0;
}

/* Called after every read of the grid, with the bytes its request still has
   to bring: the pause, the pace, the cancel. */
static void
pattern_pace(pattern_t *p, size_t n, uint64_t left) {
  int64_t wait_until = 0, now = now_ms();

  pthread_mutex_lock(&p->lock);
  p->read_bytes += n;
  pthread_mutex_lock(&g_sim_lock);
  p->s->done = p->read_bytes < p->total ? p->read_bytes : p->total - 1;
  pthread_mutex_unlock(&g_sim_lock);
  if(!strcmp(p->kind, "pause") && !p->paused && left >= PAT_HANGS &&
     p->read_bytes >= (uint64_t)(p->arg2 ? p->arg2 : 64) << 20) {
    p->paused = 1;
    p->pause_until = now + p->arg * 1000;
    platform_log("sim: the installer stops reading for %ld s", p->arg);
  }
  if(!strcmp(p->kind, "hold") && !p->hold &&
     p->read_bytes >= (uint64_t)(p->arg2 ? p->arg2 : 8) << 20) {
    p->pause_until = now + p->arg * 1000;
    p->hold = 1;
    pthread_mutex_lock(&g_sim_lock);
    p->s->held = 1;
    pthread_mutex_unlock(&g_sim_lock);
    platform_log("sim: paused for %ld s; the installer closes its "
                 "connections", p->arg);
  }
  if(!strcmp(p->kind, "cancel") && !p->cancel &&
     p->read_bytes >= (uint64_t)p->arg << 20) {
    p->cancel = 1;
    platform_log("sim: the installer cancels and closes its connections");
  }
  if(!strcmp(p->kind, "slow") && p->arg > 0) {
    wait_until = p->started_at +
      (int64_t)(p->read_bytes * 1000 / ((uint64_t)p->arg * 1024));
  }
  if(p->pause_until > wait_until && !p->hold) {
    wait_until = p->pause_until;
  }
  pthread_mutex_unlock(&p->lock);
  while(wait_until > now && !p->failed) {
    usleep(wait_until - now > 100 ? 100000 : (useconds_t)(wait_until - now) *
           1000);
    now = now_ms();
  }
}

/* While the user holds the download: no connection, then on. */
static void
pattern_hold(lane_t *l) {
  pattern_t *p = l->p;
  int64_t until;

  if(!p->hold) {
    return;
  }
  pthread_mutex_lock(&p->lock);
  until = p->pause_until;
  pthread_mutex_unlock(&p->lock);
  if(now_ms() >= until) {
    return;
  }
  if(l->h) {
    http_close(l->h);
    l->h = NULL;
  }
  while(now_ms() < until && !p->failed && !p->cancel) {
    pthread_mutex_lock(&g_sim_lock);
    if(p->s->cancelled) {
      p->cancel = 1;
    }
    pthread_mutex_unlock(&g_sim_lock);
    usleep(50000);
  }
  pthread_mutex_lock(&g_sim_lock);
  p->s->held = 0;
  pthread_mutex_unlock(&g_sim_lock);
}

/* Reads [first, last] on a lane, as the installer does. 0, or -1 when the
   install is over (failed or cancelled). grid: 1 for a request of the grid,
   2 when the lane holds p->turn as well, which goes back with the answer. */
static int
lane_get(lane_t *l, uint64_t first, uint64_t last, int grid) {
  pattern_t *p = l->p;
  http_answer_t *a = malloc(sizeof(*a));
  uint64_t pos = first, bad = 0;
  char range[64], err[256];
  int empty = 0, hops = 0;

  if(!a) {
    pattern_fail(p, "out of memory");
    if(grid == 2) {
      pthread_mutex_unlock(&p->turn);
    }
    return -1;
  }
  while(pos <= last && !p->failed && !p->cancel) {
    uint64_t before = pos;
    long n = 0;
    int rc;

    pattern_hold(l);
    if(!l->h && !(l->h=lane_client())) {
      pattern_fail(p, "out of memory");
      break;
    }
    snprintf(range, sizeof(range), "bytes=%llu-%llu",
             (unsigned long long)pos, (unsigned long long)last);
    rc = http_request(l->h, "GET", l->base, range, NULL, NULL, a, err,
                      sizeof(err));
    if(grid == 2) {
      pthread_mutex_unlock(&p->turn);
      grid = 1;
    }
    if(!rc && a->status >= 301 && a->status <= 308 && a->location[0]) {
      /* The lane asks the redirect's target from now on. */
      char next[4096];

      if(++hops > 5 || http_url_resolve(l->base, a->location, next,
                                        sizeof(next))) {
        pattern_fail(p, "bad redirect");
        break;
      }
      platform_log("sim: a lane follows a redirect for %s", range);
      snprintf(l->base, sizeof(l->base), "%s", next);
      http_close(l->h);
      l->h = NULL;
      continue;
    }
    if(!rc && a->status != 206) {
      pattern_fail(p, "HTTP %d", a->status);
      break;
    }
    if(!rc && (!a->has_range || a->first != pos || a->last > last ||
               (p->total && a->has_total && a->total != p->total))) {
      pattern_fail(p, "asked for %s, got bytes %llu-%llu", range,
                   (unsigned long long)a->first, (unsigned long long)a->last);
      break;
    }
    if(!rc && !p->total) {
      p->total = a->has_total ? a->total : 0;
    }
    while(!rc && pos <= last && !p->cancel &&
          (n=http_read(l->h, l->buf, PAT_BUF)) > 0) {
      if(p->verify && gen_check((unsigned char *)l->buf, (size_t)n, pos,
                                &bad)) {
        pattern_fail(p, "wrong byte at offset %llu",
                     (unsigned long long)bad);
        break;
      }
      pos += (uint64_t)n;
      if(grid) {
        pattern_pace(p, (size_t)n, last + 1 - pos);
        if(p->hold && now_ms() < p->pause_until) {
          break;
        }
      }
    }
    if(p->failed || p->cancel || pos > last) {
      break;
    }
    /* The response ended short, or there was none: a new connection, and
       the rest from the first missing byte. */
    http_close(l->h);
    l->h = NULL;
    if(pos > before) {
      empty = 0;
      platform_log("sim: a response ended at byte %llu; asking for the "
                   "rest", (unsigned long long)pos);
    } else if(++empty >= PAT_EMPTY_MAX) {
      pattern_fail(p, "no bytes for %s", range);
      break;
    } else {
      usleep(200000);
    }
  }
  if(grid == 2) {
    pthread_mutex_unlock(&p->turn);   /* it was over before it asked */
  }
  free(a);
  return p->failed || p->cancel ? -1 : 0;
}

static void *
lane_main(void *arg) {
  lane_t *l = arg;
  pattern_t *p = l->p;

  for(;;) {
    uint64_t k, first, last;

    pthread_mutex_lock(&p->turn);
    pthread_mutex_lock(&p->lock);
    if(p->taken >= p->count || p->failed || p->cancel) {
      pthread_mutex_unlock(&p->lock);
      pthread_mutex_unlock(&p->turn);
      break;
    }
    k = p->order[p->taken++];
    pthread_mutex_unlock(&p->lock);
    first = p->body + k * p->grid;
    last = first + p->grid - 1 < p->total - 1 ? first + p->grid - 1 :
           p->total - 1;
    if(lane_get(l, first, last, 2)) {
      break;
    }
  }
  if(l->h) {
    http_close(l->h);
    l->h = NULL;
  }
  return NULL;
}

static void
sim_end(sim_t *s, int error, const char *text, int cancelled) {
  pthread_mutex_lock(&g_sim_lock);
  s->error = error;
  snprintf(s->error_text, sizeof(s->error_text), "%s", text);
  s->cancelled = cancelled;
  if(!error && !cancelled) {
    s->done = s->total;
  }
  s->finished = 1;
  s->finished_at = time(NULL);
  pthread_mutex_unlock(&g_sim_lock);
}

static void *
pattern_main(void *arg) {
  pattern_t *p = arg;
  lane_t lane[PAT_LANES];
  pthread_t tid[PAT_LANES];
  uint64_t i, k, n;
  int ps4 = !strcmp(p->kind, "ps4"), seek = !strcmp(p->kind, "seek");
  int j, rc, started = 0;

  memset(lane, 0, sizeof(lane));
  for(j = 0; j < PAT_LANES; j++) {
    lane[j].p = p;
    snprintf(lane[j].base, sizeof(lane[j].base), "%s", p->s->uri);
    if(!(lane[j].buf=malloc(PAT_BUF))) {
      pattern_fail(p, "out of memory");
    }
  }
  /* The probes, one after another on the first lane. */
  rc = p->failed ? -1 : lane_get(&lane[0], 0, 3, 0);
  if(!rc && !p->total) {
    pattern_fail(p, "the server did not name the file's size");
    rc = -1;
  }
  if(!rc) {
    pthread_mutex_lock(&g_sim_lock);
    p->s->total = p->total;
    pthread_mutex_unlock(&g_sim_lock);
    for(j = 0; j < (ps4 ? 5 : 3) && !rc; j++) {
      rc = lane_get(&lane[0], 0, (p->total < PAT_PROBE ? p->total :
                                  PAT_PROBE) - 1, 0);
    }
  }
  if(!rc && ps4) {
    p->grid = 16u << 20;
    p->body = 7340032;
    if(p->total > p->body) {
      rc = lane_get(&lane[0], PAT_PROBE, p->body - 1, 0);
    } else {
      p->body = 0;
    }
  } else if(!rc) {
    p->grid = 18u << 20;
    p->body = 0;
    if(p->total > PAT_TAIL + PAT_PROBE) {
      uint64_t tail = p->total - PAT_TAIL;

      for(j = 0; j < 3 && !rc; j++) {
        rc = lane_get(&lane[0], tail, tail + PAT_PROBE - 1, 0);
      }
      if(!rc) {
        rc = lane_get(&lane[0], tail, p->total - 1, 0);
      }
    }
  }
  /* The grid. */
  if(!rc) {
    p->count = (p->total - p->body + p->grid - 1) / p->grid;
    if(!(p->order=malloc((size_t)(p->count + 1) * sizeof(*p->order)))) {
      pattern_fail(p, "out of memory");
      rc = -1;
    }
  }
  if(!rc) {
    static const uint64_t jumps[] = { 0, 1, 10, 2, 12, 3, 14, 4 };

    n = 0;
    if(seek && p->count > 16) {
      for(i = 0; i < 8; i++) {
        p->order[n++] = jumps[i];
      }
    }
    for(k = 0; k < p->count; k++) {
      int listed = 0;

      for(i = 0; seek && p->count > 16 && i < 8; i++) {
        listed |= jumps[i] == k;
      }
      if(!listed) {
        p->order[n++] = k;
      }
    }
    p->started_at = now_ms();
    if(seek && p->count > 16) {
      /* Out of order, on one lane: each request is alone. */
      for(i = 0; i < 8 && !rc; i++) {
        uint64_t first = p->body + p->order[i] * p->grid;

        p->taken = i + 1;
        rc = lane_get(&lane[0], first, first + p->grid - 1, 1);
      }
    }
  }
  for(j = 0; j < PAT_LANES && !rc; j++) {
    if(pthread_create(&tid[j], NULL, lane_main, &lane[j])) {
      pattern_fail(p, "cannot start a lane");
      break;
    }
    started++;
  }
  for(j = 0; j < started; j++) {
    pthread_join(tid[j], NULL);
  }
  for(j = 0; j < PAT_LANES; j++) {
    if(lane[j].h) {
      http_close(lane[j].h);
    }
    free(lane[j].buf);
  }

  if(p->failed) {
    platform_log("sim: the install failed: %s", p->err);
    sim_end(p->s, SIM_ERR_FETCH, p->err, 0);
  } else if(p->cancel) {
    /* The console goes on reporting the package for a moment. */
    sleep((unsigned)(p->arg2 ? p->arg2 : 8));
    sim_end(p->s, 0, "", 1);
  } else {
    platform_log("sim: the install is complete, %llu bytes in %.1f s",
                 (unsigned long long)p->total,
                 (double)(now_ms() - p->started_at) / 1000.0);
    sim_end(p->s, 0, "", !strcmp(p->kind, "silent"));
  }
  free(p->order);
  pthread_mutex_destroy(&p->lock);
  pthread_mutex_destroy(&p->turn);
  free(p);
  return NULL;
}

/* The pattern for an install: from the job's name ("sim:<pattern>"), else
   from BLEP_SIM_PATTERN. NULL: the plain downloader above. */
static pattern_t *
pattern_for(sim_t *s, const char *name) {
  const char *spec = !strncmp(name, "sim:", 4) ? name + 4 :
                     getenv("BLEP_SIM_PATTERN");
  const char *colon;
  pattern_t *p;

  if(!spec || !spec[0] || !(p=calloc(1, sizeof(*p)))) {
    return NULL;
  }
  snprintf(p->kind, sizeof(p->kind), "%.*s", (int)strcspn(spec, ":"), spec);
  if((colon=strchr(spec, ':'))) {
    p->arg = atol(colon + 1);
    if((colon=strchr(colon + 1, ':'))) {
      p->arg2 = atol(colon + 1);
    }
  }
  p->s = s;
  s->mute = !strcmp(p->kind, "mute");
  p->verify = getenv("BLEP_SIM_VERIFY") != NULL;
  pthread_mutex_init(&p->lock, NULL);
  pthread_mutex_init(&p->turn, NULL);
  return p;
}

int
platform_install(const char *uri, const char *name, const char *icon,
                 char content_id[CONTENT_ID_MAX]) {
  pattern_t *p = NULL;
  pthread_t tid;
  sim_t *s = NULL;
  int i, patterned = !strncmp(name, "sim:", 4) ||
                     (getenv("BLEP_SIM_PATTERN") && getenv("BLEP_SIM_PATTERN")[0]);

  if(icon[0]) {
    platform_log("icon %s", icon);
  }
  content_id[0] = 0;
  /* The patterned installer is built on blep's own client and reads
     https:// as the console's installer does. */
  if(strncmp(uri, "http://", 7) &&
     !(patterned && !strncmp(uri, "https://", 8))) {
    return SIM_ERR_URI;
  }
  pthread_mutex_lock(&g_sim_lock);
  for(i = 0; i < SIM_MAX; i++) {
    if(!g_sims[i].used) {
      s = &g_sims[i];
      break;
    }
  }
  /* All taken: reuse the install that finished first, as a console forgets
     old installs, so long runs do not run out. */
  for(i = 0; !s && i < SIM_MAX; i++) {
    sim_t *o = &g_sims[i];

    if((o->finished || o->error) && o->finished_at &&
       time(NULL) - o->finished_at > 30) {
      s = o;
    }
  }
  if(!s) {
    pthread_mutex_unlock(&g_sim_lock);
    return -1;
  }
  memset(s, 0, sizeof(*s));
  s->used = 1;
  snprintf(s->content_id, sizeof(s->content_id),
           "UP0000-HOST%05d_00-BLEPHOSTTEST00",
           getenv("BLEP_SIM_SAME_ID") ? 1 : ++g_sim_counter);
  snprintf(s->uri, sizeof(s->uri), "%s", uri);
  snprintf(content_id, CONTENT_ID_MAX, "%s", s->content_id);
  pthread_mutex_unlock(&g_sim_lock);

  if(patterned) {
    p = pattern_for(s, name);
  }
  if((patterned && !p) ||
     pthread_create(&tid, NULL, p ? pattern_main : sim_main,
                    p ? (void *)p : (void *)s)) {
    free(p);
    pthread_mutex_lock(&g_sim_lock);
    s->used = 0;
    pthread_mutex_unlock(&g_sim_lock);
    return -1;
  }
  pthread_detach(tid);
  return 0;
}

/* With BLEP_SIM_NO_CANCEL the installer refuses. */
int
platform_install_cancel(const char *content_id) {
  int i, rc = (int)0x80A30009;

  pthread_mutex_lock(&g_sim_lock);
  for(i = 0; i < SIM_MAX && !getenv("BLEP_SIM_NO_CANCEL"); i++) {
    if(g_sims[i].used && !strcmp(g_sims[i].content_id, content_id)) {
      g_sims[i].cancelled = 1;
      rc = 0;
    }
  }
  pthread_mutex_unlock(&g_sim_lock);
  platform_log("cancel %s -> 0x%08X", content_id, (unsigned)rc);
  return rc;
}

/* A finished package stays visible for five seconds, then disappears, as
   it does on the console once the install is done: "none", as for a package
   that it never had. */
int
platform_install_status(const char *content_id, install_status_t *st) {
  int i, rc = -1;

  memset(st, 0, sizeof(*st));
  pthread_mutex_lock(&g_sim_lock);
  for(i = 0; i < SIM_MAX; i++) {
    sim_t *s = &g_sims[i];

    if(!s->used || strcmp(s->content_id, content_id)) {
      continue;
    }
    if(s->finished && time(NULL) - s->finished_at >= 5) {
      s->used = 0;
      break;
    }
    if(s->mute) {
      break;
    }
    /* The console's words: "playable" when done, "error" on failure (its
       own ShellUI reads them, etaHEN's pkg-writeup), "paused", and "none"
       with nothing else once the user has cancelled it (measured on
       2026-12-24, firmware 4.03). */
    snprintf(st->system, sizeof(st->system), "%s",
             s->error ? "error" : s->cancelled ? "none" :
             s->finished ? "playable" : s->held ? "paused" : "transferring");
    if(s->cancelled && !s->error) {
      rc = 0;                /* and no numbers */
      break;
    }
    st->done = s->done;
    st->total = s->total;
    st->error = s->error;
    snprintf(st->error_text, sizeof(st->error_text), "%s", s->error_text);
    rc = 0;
    break;
  }
  pthread_mutex_unlock(&g_sim_lock);
  if(rc) {
    snprintf(st->system, sizeof(st->system), "none");
  }
  return 0;
}


/* ---- the browser's processes -------------------------------------------- */

/* BLEP_BROWSER_DIR=<folder> is the browser of the simulated console: every
   file there whose name is a number is a web process with that pid, and the
   file is its engine's memory. Without it there is no browser. With
   BLEP_BROWSER_NEEDED=0 the firmware does not need the change. */
#define SIM_BASE 0x800000000ull

static int
sim_browser_open(int pid, int flags) {
  const char *dir = getenv("BLEP_BROWSER_DIR");
  char path[1024];

  snprintf(path, sizeof(path), "%s/%d", dir ? dir : "/nonexistent", pid);
  return open(path, flags);
}

static int
sim_browser_list(void *ctx, int64_t now, stackfix_proc_t *out, int max) {
  const char *dir = getenv("BLEP_BROWSER_DIR");
  struct dirent *e;
  DIR *d;
  int n = 0;

  if(!dir) {
    return 0;
  }
  if(!(d=opendir(dir))) {
    return -1;
  }
  while(n < max && (e=readdir(d))) {
    char path[1300];
    struct stat st;

    if(strspn(e->d_name, "0123456789") != strlen(e->d_name)) {
      continue;
    }
    snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
    if(!stat(path, &st)) {
      out[n].pid = atoi(e->d_name);
      out[n++].start = (int64_t)st.st_ino;
    }
  }
  closedir(d);
  return n;
}

static int
sim_browser_engine(void *ctx, int pid, uint64_t *base) {
  struct stat st;
  int fd = sim_browser_open(pid, O_RDONLY), ok;

  if(fd < 0) {
    return -1;
  }
  ok = !fstat(fd, &st) && st.st_size > 0;
  close(fd);
  *base = SIM_BASE;
  return ok ? 0 : -1;
}

static int
sim_browser_read(void *ctx, int pid, uint64_t addr, void *buf, size_t len) {
  int fd = sim_browser_open(pid, O_RDONLY), ok;

  if(fd < 0) {
    return -1;
  }
  ok = pread(fd, buf, len, (off_t)(addr - SIM_BASE)) == (ssize_t)len;
  close(fd);
  return ok ? 0 : -1;
}

static int
sim_browser_write(void *ctx, int pid, uint64_t addr, const void *buf,
                  size_t len) {
  int fd = sim_browser_open(pid, O_WRONLY), ok;

  if(fd < 0) {
    return -1;
  }
  ok = pwrite(fd, buf, len, (off_t)(addr - SIM_BASE)) == (ssize_t)len;
  close(fd);
  return ok ? 0 : -1;
}

int
platform_browser_needed(void) {
  const char *needed = getenv("BLEP_BROWSER_NEEDED");

  return !needed || strcmp(needed, "0");
}

const stackfix_ops_t *
platform_browser_ops(void) {
  static const stackfix_ops_t ops = {
    sim_browser_list, sim_browser_engine, sim_browser_read,
    sim_browser_write, NULL
  };

  return &ops;
}

/* For captcha.c: BLEP_BROWSER_PAGE=<folder>. platform_browser_open writes
   the address to the file "page" there, which is the open page: without it
   the browser is closed; with BLEP_BROWSER_SLOW_MS it comes up that much
   later, as on the console. "memory" is what the process that loads for the
   pages holds. */
static void
sim_page_path(const char *name, char *out, size_t outsz) {
  const char *dir = getenv("BLEP_BROWSER_PAGE");

  snprintf(out, outsz, "%s/%s", dir ? dir : "/nonexistent", name);
}

static int
sim_page_show(const char *url) {
  char path[1024];
  FILE *fp;

  sim_page_path("page", path, sizeof(path));
  if(!(fp=fopen(path, "w"))) {
    return (int)0x80020002;
  }
  fprintf(fp, "%s\n", url);
  return fclose(fp) ? -1 : 0;
}

static void *
sim_page_main(void *arg) {
  char *url = arg;

  usleep((useconds_t)atoi(getenv("BLEP_BROWSER_SLOW_MS")) * 1000);
  sim_page_show(url);
  free(url);
  return NULL;
}

int
platform_browser_open(const char *url) {
  pthread_t tid;
  char *copy;

  platform_log("browser opens %s", url);
  if(!getenv("BLEP_BROWSER_SLOW_MS")) {
    return sim_page_show(url);
  }
  if(!(copy=strdup(url)) || pthread_create(&tid, NULL, sim_page_main, copy)) {
    free(copy);
    return -1;
  }
  pthread_detach(tid);
  return 0;
}

int
platform_browser_close(void) {
  char path[1024];

  sim_page_path("page", path, sizeof(path));
  platform_log("browser closes");
  return unlink(path);
}

int
platform_browser_find(platform_browser_t *b) {
  char path[1024];
  struct stat st;

  memset(b, 0, sizeof(*b));
  sim_page_path("memory", path, sizeof(path));
  if(!stat(path, &st)) {
    b->pid = 1;
#ifdef __APPLE__
    b->ran_us = (int64_t)st.st_mtimespec.tv_sec * 1000000 +
      st.st_mtimespec.tv_nsec / 1000;
#else
    b->ran_us = (int64_t)st.st_mtim.tv_sec * 1000000 +
      st.st_mtim.tv_nsec / 1000;
#endif
  }
  sim_page_path("page", path, sizeof(path));
  b->pages = !access(path, F_OK);
  return 0;
}

int64_t
platform_browser_memory(const platform_browser_t *b,
                        int (*fn)(const unsigned char *data, size_t len,
                                  void *ctx), void *ctx) {
  unsigned char piece[16 * 1024];
  int64_t total = 0;
  char path[1024];
  ssize_t n;
  off_t at;
  int fd;

  sim_page_path("memory", path, sizeof(path));
  if((fd=open(path, O_RDONLY)) < 0) {
    return -1;
  }
  for(at = 0; (n=pread(fd, piece, sizeof(piece), at)) > 0;
      at += (off_t)sizeof(piece) - PLATFORM_BROWSER_OVERLAP) {
    total += n;
    if(fn(piece, (size_t)n, ctx) || n < (ssize_t)sizeof(piece)) {
      break;
    }
  }
  close(fd);
  return total;
}

void
platform_last_access(void) {
}
