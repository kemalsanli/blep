/* blep: the list of packages sent to the console.

   blep cannot see the console's download queue; it only has the
   installer's status reports for a content id, and the relay's traffic.
   Both can pause (rest mode, a busy installer), so states change on time,
   not on a single missed report:
   - a job is done when the installer reported the whole package and then
     stopped reporting it;
   - it is handed over when the installer stayed silent for a minute
     without that; blep keeps asking now and then, and picks the job up
     again if the installer reports it later;
   - it failed when the installer returned an error, or reported the same
     error twice in a row.

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#include <ctype.h>
#include <errno.h>
#include <ifaddrs.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include "captcha.h"
#include "debrid.h"
#include "fast.h"
#include "jobs.h"
#include "journal.h"
#include "title.h"
#include "util.h"


#define POLL_ACTIVE_MS    1000
#define POLL_HANDED_MS   10000
#define FINISH_AFTER_MS   3000   /* silent after reporting the whole file */
#define HANDED_SEEN_MS   60000   /* silent after earlier reports */
#define HANDED_UNSEEN_MS 120000  /* never reported */
#define GONE_REPORTS     3       /* so often "none" in a row, and the user has
                                    cancelled it on the console, when the
                                    rest cannot have come: see unfinished() */
#define GONE_SPEED       150000  /* bytes a ms: no download is faster */
#define GONE_PAUSED_MS   2000    /* a paused one does not go on and end within
                                    so short a time */
#define SLEPT_MS         5000    /* the clock on the wall went on by so much
                                    more: blep stood still, in rest mode */
#define RELAY_ACTIVE_MS  30000
#define RELAY_DONE_MS    10000   /* relay finished, installer never seen */
#define CALL_SLOW_MS     10000
#define COVERS_MAX 8               /* pictures kept, of 1 MiB at most */
#define TITLE_MS          4000   /* for reading a package's name and picture */
#define THERE_MS          3000   /* between questions about an installed title */
#define NOT_THERE_MS     30000   /* after an install, for the console to list it */
#define BUSY_MS           8000   /* a server that answers "busy" (429, 503) is
                                    asked again for so long */
#define BUSY_PAUSE_MS      400

typedef enum job_state {
  JOB_CAPTCHA,      /* its link is behind a check the user must pass */
  JOB_WAITING,      /* the link is there, its server is too busy */
  JOB_QUEUED,       /* received, not yet handed to the installer */
  JOB_STARTING,     /* handed over, no progress reported yet */
  JOB_DOWNLOADING,
  JOB_INSTALLING,
  JOB_DONE,
  JOB_HANDED,       /* the installer went silent; see Downloads */
  JOB_FAILED,
} job_state_t;

typedef enum job_route {
  ROUTE_DIRECT,  /* the console downloads the link itself */
  ROUTE_RELAY,   /* the console downloads from blep, which fetches the
                    link */
} job_route_t;

typedef struct job {
  int id;                       /* 0 = free slot */
  char url[URL_MAX];            /* what the installer gets */
  char link[URL_MAX];           /* what was sent: url, or the hoster link
                                   that debrid or captcha.c turned into url */
  char file[CAPTCHA_FILE_MAX];  /* behind a check: the package's name there */
  int debrid;                   /* url came from the debrid service */
  char name[NAME_MAX_LEN];
  int named;                    /* the sender chose the name; else it is the
                                   file's, until the package's own is read */
  char icon[URL_MAX];
  char cover[TITLE_ID_MAX];     /* the package's own picture, see
                                   jobs_cover(); empty: none */
  job_route_t route;
  job_state_t state;
  char content_id[CONTENT_ID_MAX];
  char system[32];
  int error;
  int error_pending;            /* seen once, not yet confirmed */
  int paused;                   /* the user paused it on the console */
  int gone;                     /* reports in a row that the installer does
                                   not have it any more */
  int64_t gone_ms;              /* when the last of them came */
  int vague;                    /* the last one said so too, but it may have
                                   been installed meanwhile */
  int64_t asked_ms;             /* when the installer was asked for the last
                                   report that it had it */
  time_t asked_at;              /* the same on the clock on the wall */
  int cancel;                   /* the user cancelled it: asked for while the
                                   installer looks at the link, and then
                                   done when the state is JOB_FAILED */
  char message[160];
  uint64_t done;
  uint64_t total;
  uint64_t size;                /* from the check, 0 when unknown */
  int conns;                    /* connections at once the debrid service
                                   allows for url, 0 when unknown */
  int fast;                     /* what the relay serves it with:
                                   FAST_MODE_* */
  int hand_back;                /* the fast relay may give it back to the
                                   installer: it would have gone direct,
                                   and nobody asked for the relay */
  uint64_t relay_done;          /* bytes the relay has served */
  uint64_t relay_total;
  int64_t relay_at;             /* last relay activity, 0 = none */
  int seen;
  int noted;                    /* its end is in the journal */
  int there;                    /* when done: 1 when the console has the
                                   title, -1 when not any more, 0 = not
                                   known */
  int64_t there_ms;             /* when that was last asked, 0 = never */
  int64_t started_ms;
  int64_t seen_ms;
  int64_t next_poll_ms;
  time_t created;
} job_t;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_wake;
static job_t g_jobs[JOBS_MAX];
static int g_next_id = 1;
static int g_port;
/* Pictures of the last packages. The console asks for one when it shows the
   download, which can be after the job has left the list. */
static struct {
  char id[TITLE_ID_MAX];
  unsigned char *png;
  size_t len;
} g_covers[COVERS_MAX];
static int g_cover_next;
static int g_call_job;          /* job inside an installer call, 0 = none */
static int64_t g_call_since;


static const char *
state_name(job_state_t s) {
  switch(s) {
  case JOB_CAPTCHA:     return "captcha";
  case JOB_WAITING:     return "waiting";
  case JOB_QUEUED:      return "queued";
  case JOB_STARTING:    return "starting";
  case JOB_DOWNLOADING: return "downloading";
  case JOB_INSTALLING:  return "installing";
  case JOB_DONE:        return "done";
  case JOB_HANDED:      return "handed";
  case JOB_FAILED:      return "failed";
  }
  return "unknown";
}

static int
is_finished(job_state_t s) {
  return s == JOB_DONE || s == JOB_HANDED || s == JOB_FAILED;
}

/* The installer may still be asking the relay for bytes. */
static int
is_loading(job_state_t s) {
  return s == JOB_STARTING || s == JOB_DOWNLOADING;
}

/* Measured on firmware 4.03 (2026-12-20): the console's downloader fetches
   http:// and https:// links itself, with the system's certificate checks,
   and follows redirects. But it appends "?&product=0287&serverIpAddr=…&r=…"
   (and "&threadId=0" to a link that has a query) to every request, the
   redirect target included, so a signed link (cloud storage, GitHub release
   assets) is refused with HTTP 403. Links with a query go through the relay,
   and so does a link that redirects (found by the check). */
static job_route_t
default_route(const char *url) {
  return strchr(url, '?') ? ROUTE_RELAY : ROUTE_DIRECT;
}

/* 1 when host names this console: loopback, or one of its own addresses. */
static int
host_is_console(const char *host) {
  struct ifaddrs *list, *ifa;
  struct in_addr addr;
  int self = 0;

  if(!strncmp(host, "127.", 4) || !strcasecmp(host, "localhost") ||
     !strcmp(host, "[::1]") || !strcmp(host, "0.0.0.0")) {
    return 1;
  }
  if(inet_pton(AF_INET, host, &addr) != 1 || getifaddrs(&list)) {
    return 0;
  }
  for(ifa = list; ifa && !self; ifa = ifa->ifa_next) {
    if(ifa->ifa_addr && ifa->ifa_addr->sa_family == AF_INET &&
       ((struct sockaddr_in *)ifa->ifa_addr)->sin_addr.s_addr ==
       addr.s_addr) {
      self = 1;
    }
  }
  freeifaddrs(list);
  return self;
}

int
jobs_port(void) {
  return g_port;
}

int
jobs_link_is_self(const char *url) {
  const char *host = strstr(url, "://");
  const char *end, *at;
  char name[256];
  size_t n;
  int port, https;

  if(!host) {
    return 0;
  }
  https = !strncasecmp(url, "https", 5);
  host += 3;
  end = host + strcspn(host, "/?#");
  /* user:password@host */
  if((at=memchr(host, '@', (size_t)(end - host)))) {
    const char *last = at;

    while((at=memchr(last + 1, '@', (size_t)(end - last - 1)))) {
      last = at;
    }
    host = last + 1;
  }
  if(*host == '[') {
    n = strcspn(host, "]");
    if(host[n] != ']') {
      return 0;
    }
    n++;
  } else {
    n = strcspn(host, ":/?#");
  }
  if(!n || n >= sizeof(name)) {
    return 0;
  }
  memcpy(name, host, n);
  name[n] = 0;
  port = host[n] == ':' ? atoi(host + n + 1) : (https ? 443 : 80);
  return port == g_port && host_is_console(name);
}

/* ---- upstream requests --------------------------------------------------- */

#define FETCHES_MAX 4   /* requests to other servers at once: relay and checks */

static pthread_mutex_t g_fetch_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_fetch_free;
static int g_fetches;

/* Waits on cond for at most ms, on a clock that does not jump. */
static void
cond_wait_ms(pthread_cond_t *cond, pthread_mutex_t *lock, int ms) {
  struct timespec until;

#ifdef __APPLE__
  until.tv_sec = ms / 1000;
  until.tv_nsec = (long)(ms % 1000) * 1000000;
  pthread_cond_timedwait_relative_np(cond, lock, &until);
#else
  clock_gettime(CLOCK_MONOTONIC, &until);
  until.tv_sec += ms / 1000;
  until.tv_nsec += (long)(ms % 1000) * 1000000;
  if(until.tv_nsec >= 1000000000) {
    until.tv_sec++;
    until.tv_nsec -= 1000000000;
  }
  pthread_cond_timedwait(cond, lock, &until);
#endif
}

static void
cond_init_monotonic(pthread_cond_t *cond) {
  pthread_condattr_t attr;

  pthread_condattr_init(&attr);
#ifndef __APPLE__
  /* The console's clock can jump when it syncs; waits must not. */
  pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
#endif
  pthread_cond_init(cond, &attr);
  pthread_condattr_destroy(&attr);
}

int
jobs_fetch_slot_take(int wait_ms) {
  int64_t deadline = now_ms() + wait_ms;
  int ok;

  pthread_mutex_lock(&g_fetch_lock);
  while(g_fetches >= FETCHES_MAX && now_ms() < deadline) {
    cond_wait_ms(&g_fetch_free, &g_fetch_lock, 1000);
  }
  ok = g_fetches < FETCHES_MAX;
  if(ok) {
    g_fetches++;
  }
  pthread_mutex_unlock(&g_fetch_lock);
  return ok ? 0 : -1;
}

void
jobs_fetch_slot_give(void) {
  pthread_mutex_lock(&g_fetch_lock);
  g_fetches--;
  pthread_cond_signal(&g_fetch_free);
  pthread_mutex_unlock(&g_fetch_lock);
}

/* What the installer's error codes mean, where known. Sources: kursadrrr's
   ps5dl and etaHEN's error_translator.hpp. */
static const char *
install_error_text(unsigned code) {
  switch(code) {
  case 0x80A30002: case 0x80B21104: case 0x80B21105: case 0x80B21108:
    return "not enough free space";
  case 0x80A30004: case 0x80A3000A: case 0x80A30017:
    return "install the base game first";
  case 0x80A30008: case 0x80A30009:
    return "the package is damaged or of an unsupported kind";
  case 0x80A3000C: return "close the game first";
  case 0x80A3000D: return "the console's system software is too old";
  case 0x80A3000F: return "this update is for a different game";
  case 0x80A30011: return "the installed game's version does not match";
  case 0x80A30016: return "already installed";
  case 0x80A30019: return "the update package is invalid";
  case 0x80990015: return "already being downloaded";
  case 0x80B21121: return "the console is not connected to the network";
  case 0x80B21122: return "the server answered with an error";
  case 0x80B21124: return "the download was interrupted";
  case 0x80B2116F: return "the installer refused the package (invalid slot)";
  case 0x80A31000: return "the installer service is not ready";
  }
  return NULL;
}

/* A reason for an error code: the table above, or 0x80B22xxx, which
   carries the HTTP status the console's downloader got (0x80B22403: 403). */
static void
describe_error(unsigned code, char *out, size_t outsz, const char *fallback) {
  const char *text = install_error_text(code);

  if(text) {
    snprintf(out, outsz, "%s", text);
  } else if((code & 0xFFFFF000u) == 0x80B22000u) {
    snprintf(out, outsz, "the server answered HTTP %X", code & 0xFFFu);
  } else {
    snprintf(out, outsz, "%s", fallback);
  }
}

static job_t *
find_job(int id) {
  int i;

  for(i = 0; i < JOBS_MAX; i++) {
    if(g_jobs[i].id == id) {
      return &g_jobs[i];
    }
  }
  return NULL;
}

/* A free slot, else the oldest done or failed job, else the oldest handed
   one. Jobs in progress are never dropped. */
static job_t *
take_slot(void) {
  job_t *oldest = NULL, *oldest_handed = NULL;
  int i;

  for(i = 0; i < JOBS_MAX; i++) {
    job_t *j = &g_jobs[i];

    if(!j->id) {
      return j;
    }
    if((j->state == JOB_DONE || j->state == JOB_FAILED) &&
       (!oldest || j->id < oldest->id)) {
      oldest = j;
    }
    if(j->state == JOB_HANDED && (!oldest_handed || j->id < oldest_handed->id)) {
      oldest_handed = j;
    }
  }
  return oldest ? oldest : oldest_handed;
}

void
jobs_format_size(uint64_t bytes, char *out, size_t outsz) {
  static const char *units[] = { "B", "KB", "MB", "GB", "TB" };
  double v = (double)bytes;
  int u = 0;

  while(v >= 1024 && u < 4) {
    v /= 1024;
    u++;
  }
  snprintf(out, outsz, u ? "%.1f %s" : "%.0f %s", v, units[u]);
}

/* 1 for the first bytes of a PS4 or PS5 package. */
static int
pkg_magic(const unsigned char *b) {
  return b[0] == 0x7F && (!memcmp(b + 1, "CNT", 3) ||
                          !memcmp(b + 1, "FIH", 3) ||
                          !memcmp(b + 1, "LIH", 3));
}

/* The console stores a package about as large as the file. Returns 0 when
   there is room for size bytes, or -1 with a reason. */
static int
check_space(uint64_t size, add_result_t *res, char *err, size_t errsz) {
  char need_s[32], free_s[32], where[64];
  uint64_t free_bytes, total_bytes, need;

  if(!size || platform_free_space(&free_bytes, &total_bytes, where,
                                  sizeof(where))) {
    return 0;
  }
  need = size + size / 100 + 64ULL * 1024 * 1024;
  if(free_bytes >= need) {
    return 0;
  }
  jobs_format_size(need, need_s, sizeof(need_s));
  jobs_format_size(free_bytes, free_s, sizeof(free_s));
  snprintf(err, errsz, "not enough space: needs %s, %s free", need_s, free_s);
  res->code = "no_space";
  res->needed = need;
  res->free_bytes = free_bytes;
  return -1;
}

/* Asks the server for the first four bytes. Returns 0 to go on, or -1
   with a reason. With follow 0, a redirect is reported in *redirected and
   then followed. A check that blep itself cannot make (no HTTP client)
   lets the link through: the installer will tell. A server that is too busy
   is asked again for busy_ms: storage behind file hosters answers 503 to
   one request and serves the next. */
static int
preflight(const char *url, int follow, int busy_ms, add_result_t *res,
          int *redirected, char *err, size_t errsz) {
  uint64_t *size = &res->size;
  unsigned char magic[4];
  int64_t busy_until = now_ms() + busy_ms;
  char why[256];
  fetch_head_t fh;
  fetch_t *f;
  size_t got = 0;
  long n = 0;

  *size = 0;
  res->unchecked = 0;
  if(jobs_fetch_slot_take(30000)) {
    platform_log("check skipped for %s: too many requests at once", url);
    res->unchecked = 1;
    return 0;
  }
  while((f=platform_fetch_open(url, follow ? 0 : FETCH_NO_REDIRECT,
                               "bytes=0-3", &fh, why, sizeof(why))) &&
        (fh.status == 429 || fh.status == 503) && now_ms() < busy_until) {
    platform_fetch_close(f);
    usleep(BUSY_PAUSE_MS * 1000);
  }
  if(!f) {
    jobs_fetch_slot_give();
    if(fh.local) {
      platform_log("check skipped for %s: %s", url, why);
      res->unchecked = 1;
      return 0;
    }
    snprintf(err, errsz, "the link cannot be reached: %s", why);
    res->code = "unreachable";
    return -1;
  }
  if(fh.status >= 300 && fh.status < 400 && !follow) {
    platform_fetch_close(f);
    jobs_fetch_slot_give();
    *redirected = 1;
    return preflight(url, 1, busy_ms, res, redirected, err, errsz);
  }
  if(fh.status == 206 && fh.content_range[0]) {
    const char *slash = strchr(fh.content_range, '/');

    *size = slash ? strtoull(slash + 1, NULL, 10) : 0;
  } else if(fh.status == 200 && fh.length > 0) {
    *size = (uint64_t)fh.length;
  }
  if(fh.status >= 200 && fh.status < 300) {
    while(got < sizeof(magic) &&
          (n=platform_fetch_read(f, magic + got, sizeof(magic) - got)) > 0) {
      got += (size_t)n;
    }
  }
  platform_fetch_close(f);
  jobs_fetch_slot_give();

  if(fh.status < 200 || fh.status >= 300) {
    snprintf(err, errsz, "the server answered HTTP %d", fh.status);
    res->code = "http_status";
    res->http_status = fh.status;
    return -1;
  }
  if(n < 0) {
    snprintf(err, errsz, "the link cannot be reached: the answer was cut "
             "off");
    res->code = "unreachable";
    return -1;
  }
  if(got < sizeof(magic) || !pkg_magic(magic)) {
    snprintf(err, errsz, "the link is not a PKG file");
    res->code = "not_package";
    return -1;
  }
  if(*size > (1ULL << 42)) {
    snprintf(err, errsz, "the server reports an impossible size");
    res->code = "not_package";
    return -1;
  }
  return check_space(*size, res, err, errsz);
}

/* The job already holding this link, or 0. Call with g_lock held. */
static int
find_in_progress(const char *url) {
  int i;

  for(i = 0; i < JOBS_MAX; i++) {
    if(g_jobs[i].id && !is_finished(g_jobs[i].state) &&
       (!strcmp(g_jobs[i].url, url) || !strcmp(g_jobs[i].link, url))) {
      return g_jobs[i].id;
    }
  }
  return 0;
}

/* A name for the list and the TV, from anywhere. */
static void
clean_name(char *name, size_t namesz) {
  size_t i;

  for(i = 0; name[i]; i++) {
    if((unsigned char)name[i] < 0x20 || name[i] == 0x7F) {
      name[i] = '_';
    }
  }
  utf8_clean(name);   /* names end up in JSON and on the TV */
  if(!name[0]) {
    snprintf(name, namesz, "package");
  }
}

/* 1 when a sender's name is not just the file's, with or without .pkg:
   pages name a link so when they know nothing better. */
static int
is_chosen(const char *name, const char *file) {
  size_t n = name ? strlen(name) : 0;

  return n && (strncasecmp(name, file, n) ||
               (file[n] && strcasecmp(file + n, ".pkg")));
}

static void
note_refusal(const char *url, const char *why) {
  char host[128];

  url_host(url, host, sizeof(host));
  journal("refused a link to %s: %s", host, strchr(why, '@') ?
          "it cannot be reached" : why);    /* user:password@host */
}

/* Adds a job for a file's page at a hoster with a check: it waits for its
   link (captcha.c). Returns as jobs_add does. */
static int
add_captcha(const char *page, const char *name, const char *icon,
            job_route_t route, add_result_t *res, char *err, size_t errsz) {
  char file[CAPTCHA_FILE_MAX], clean[NAME_MAX_LEN];
  uint64_t size;
  job_t *j;
  int id;

  pthread_mutex_lock(&g_lock);
  id = find_in_progress(page);
  pthread_mutex_unlock(&g_lock);
  if(!id) {
    if(captcha_look_up(page, file, sizeof(file), &size, &res->code,
                       &res->http_status, err, errsz) ||
       check_space(size, res, err, errsz)) {
      platform_log("refused %s: %s", page, err);
      note_refusal(page, err);
      return -1;
    }
    res->code = NULL;
    res->size = size;
    snprintf(clean, sizeof(clean), "%s", name && name[0] ? name : file);
    clean_name(clean, sizeof(clean));
  }

  pthread_mutex_lock(&g_lock);
  if(id || (id=find_in_progress(page))) {
    j = find_job(id);
    if(!j || j->state != JOB_CAPTCHA) {
      page = NULL;
    }
    pthread_mutex_unlock(&g_lock);
    res->duplicate = 1;
    if(page) {
      captcha_again(id);
    }
    return id;
  }
  if(!(j=take_slot())) {
    pthread_mutex_unlock(&g_lock);
    snprintf(err, errsz, "too many packages in progress");
    res->code = "too_many";
    return -1;
  }
  memset(j, 0, sizeof(*j));
  j->id = id = g_next_id++;
  snprintf(j->url, sizeof(j->url), "%s", page);
  snprintf(j->link, sizeof(j->link), "%s", page);
  snprintf(j->file, sizeof(j->file), "%s", file);
  snprintf(j->name, sizeof(j->name), "%s", clean);
  j->named = is_chosen(name, file);
  snprintf(j->icon, sizeof(j->icon), "%s", icon);
  j->route = route;
  j->size = size;
  j->state = JOB_CAPTCHA;
  j->created = time(NULL);
  pthread_mutex_unlock(&g_lock);
  platform_log("job %d: %s waits for its link", id, page);
  if(captcha_wake()) {
    jobs_captcha_fail(id, "blep could not start a thread for it");
  }
  return id;
}

int
jobs_captcha_next(int not_id, jobs_captcha_t *c) {
  job_t *j = NULL;
  int i;

  pthread_mutex_lock(&g_lock);
  for(i = 0; i < JOBS_MAX; i++) {
    if(g_jobs[i].id && g_jobs[i].id != not_id &&
       g_jobs[i].state == JOB_CAPTCHA && (!j || g_jobs[i].id < j->id)) {
      j = &g_jobs[i];
    }
  }
  if(j && c) {
    c->id = j->id;
    snprintf(c->page, sizeof(c->page), "%s", j->link);
    snprintf(c->file, sizeof(c->file), "%s", j->file);
    c->size = j->size;
    snprintf(c->name, sizeof(c->name), "%s", j->name);
  }
  pthread_mutex_unlock(&g_lock);
  return j != NULL;
}

/* The job, while captcha.c has it. Call with g_lock held. */
static job_t *
find_captcha(int id) {
  job_t *j = find_job(id);

  return j && (j->state == JOB_CAPTCHA || j->state == JOB_WAITING) ? j : NULL;
}

int
jobs_captcha_say(int id, int has_link, const char *message) {
  job_t *j;

  pthread_mutex_lock(&g_lock);
  if((j=find_captcha(id)) && message) {
    j->state = has_link ? JOB_WAITING : JOB_CAPTCHA;
    snprintf(j->message, sizeof(j->message), "%s", message);
  }
  pthread_mutex_unlock(&g_lock);
  return j != NULL;
}

int
jobs_captcha_check(const jobs_captcha_t *c, const char *link, int busy_ms,
                   char *err, size_t errsz) {
  add_result_t res;
  int redirected;

  memset(&res, 0, sizeof(res));
  if(strlen(link) >= URL_MAX || url_check(link) || jobs_link_is_self(link)) {
    snprintf(err, errsz, "it is a link blep cannot use");
    return JOBS_LINK_LOST;
  }
  if(!preflight(link, 1, busy_ms, &res, &redirected, err, errsz)) {
    if(res.unchecked) {
      snprintf(err, errsz, "blep could not check it");
      return JOBS_LINK_UNSURE;
    }
    if(!res.size) {
      snprintf(err, errsz, "the server does not say how large the file is");
      return JOBS_LINK_LOST;
    }
    if(res.size == c->size) {
      return JOBS_LINK_WORKS;
    }
  } else if(!strcmp(res.code, "unreachable")) {
    return JOBS_LINK_UNSURE;
  } else if(res.http_status) {
    return res.http_status == 429 || res.http_status == 503 ? JOBS_LINK_BUSY :
      res.http_status >= 500 || res.http_status == 408 ? JOBS_LINK_UNSURE :
      JOBS_LINK_LOST;
  } else if(res.size == c->size) {
    return JOBS_LINK_REFUSED;
  }
  snprintf(err, errsz, "the link leads to another file");
  return JOBS_LINK_LOST;
}

void
jobs_captcha_go(const jobs_captcha_t *c, const char *link) {
  job_route_t route = ROUTE_RELAY;
  int fast = FAST_MODE_NONE;
  fast_hint_t hint;
  char err[160];
  job_t *j;

  pthread_mutex_lock(&g_lock);
  if((j=find_captcha(c->id))) {
    route = j->route;
  }
  pthread_mutex_unlock(&g_lock);
  if(!j) {
    return;                  /* cancelled */
  }
  if(route == ROUTE_RELAY) {
    memset(&hint, 0, sizeof(hint));
    hint.job = 1;
    fast = fast_probe(link, &hint, c->size, NULL, err, sizeof(err));
  }
  pthread_mutex_lock(&g_lock);
  if((j=find_captcha(c->id))) {
    snprintf(j->url, sizeof(j->url), "%s", link);
    j->fast = fast;
    j->message[0] = 0;
    j->state = JOB_QUEUED;
    pthread_cond_signal(&g_wake);
  }
  pthread_mutex_unlock(&g_lock);
  if(!j) {                   /* cancelled in the meantime */
    if(route == ROUTE_RELAY) {
      fast_forget(link);
    }
    return;
  }
  platform_log("job %d: has its link, via %s%s", c->id,
               route == ROUTE_RELAY ? "relay" : "direct",
               fast == FAST_MODE_WINDOW ? " (fast: window)" :
               fast == FAST_MODE_PLAIN ? " (fast: plain)" : "");
}

void
jobs_captcha_fail(int id, const char *message) {
  char name[NAME_MAX_LEN] = "";
  job_t *j;

  pthread_mutex_lock(&g_lock);
  if((j=find_captcha(id))) {
    j->state = JOB_FAILED;
    snprintf(j->message, sizeof(j->message), "%s", message);
    snprintf(name, sizeof(name), "%s", j->name);
  }
  pthread_mutex_unlock(&g_lock);
  if(name[0]) {
    platform_notify("Not installed: %s: %s", name, message);
  }
}

int
jobs_add(const char *link, const add_options_t *opt, add_result_t *res,
         char *err, size_t errsz) {
  static const add_options_t defaults = { NULL, NULL, NULL, 1 };
  const char *name, *icon, *route;
  int check;
  char url[URL_MAX + 1], clean[NAME_MAX_LEN];
  char given[URL_MAX + 1] = "", file[NAME_MAX_LEN] = "";
  char enc[URL_MAX * 3 + 1], icon_buf[URL_MAX + 1], page[URL_MAX];
  char debrid_err[200] = "";
  int conns = 0;
  add_result_t dummy;
  uint64_t size = 0;
  int named, explicit_route, redirected = 0, fast = FAST_MODE_NONE, probed = 0;
  fast_hint_t hint;
  char fast_err[160];
  const char *why;
  job_route_t r;
  job_t *j;
  size_t i;
  int id;

  if(!res) {
    res = &dummy;
  }
  memset(res, 0, sizeof(*res));
  if(!opt) {
    opt = &defaults;
  }
  name = opt->name;
  icon = opt->icon && opt->icon[0] ? opt->icon : "";
  route = opt->route;
  check = opt->check;
  if(icon[0] && url_check(icon)) {
    snprintf(err, errsz, "the icon must be an http:// or https:// link");
    res->code = "bad_request";
    return -1;
  }
  /* Non-ASCII goes as %XX, as browsers send it; the job list stays
     ASCII. */
  link_encode(icon, enc, sizeof(enc));
  if(strlen(enc) >= URL_MAX) {
    snprintf(err, errsz, "the icon link is too long");
    res->code = "bad_request";
    return -1;
  }
  snprintf(icon_buf, sizeof(icon_buf), "%s", enc);
  icon = icon_buf;
  /* HTTP:// and http:// are the same; the installer gets lower case. */
  snprintf(url, sizeof(url), "%s", link);
  for(i = 0; url[i] && i < 5 && url[i] != ':'; i++) {
    url[i] = (char)tolower((unsigned char)url[i]);
  }
  if(strlen(link) >= URL_MAX) {
    snprintf(err, errsz, "the link is too long");
    res->code = "bad_url";
    return -1;
  }
  if((why=url_check(url))) {
    snprintf(err, errsz, "%s", why);
    res->code = "bad_url";
    return -1;
  }
  link_encode(url, enc, sizeof(enc));
  if(strlen(enc) >= URL_MAX) {
    snprintf(err, errsz, "the link is too long");
    res->code = "bad_url";
    return -1;
  }
  snprintf(url, sizeof(url), "%s", enc);
  if(jobs_link_is_self(url)) {
    snprintf(err, errsz, "the link points at blep itself");
    res->code = "bad_url";
    return -1;
  }

  if(route && route[0] && strcmp(route, "direct") && strcmp(route, "relay")) {
    snprintf(err, errsz, "route must be direct or relay");
    res->code = "bad_request";
    return -1;
  }

  /* A file hoster's link goes through the debrid account, if one is set:
     the installer gets the direct link it answers with. */
  if(debrid_handles(url)) {
    char direct[URL_MAX + 1];

    pthread_mutex_lock(&g_lock);
    id = find_in_progress(url);
    pthread_mutex_unlock(&g_lock);
    if(id) {
      res->duplicate = 1;
      return id;
    }
    if(debrid_resolve(url, direct, sizeof(direct), file, sizeof(file),
                      &conns, debrid_err, sizeof(debrid_err))) {
      /* The link may be direct already (a Dropbox or MediaFire file link):
         it is checked as it is, and if that fails too, Real-Debrid's
         reason is the one given. */
      platform_log("debrid: %s: %s; trying the link itself", url, debrid_err);
      file[0] = 0;
    } else {
      link_encode(direct, enc, sizeof(enc));
      if(strlen(enc) >= URL_MAX || url_check(enc) || jobs_link_is_self(enc)) {
        snprintf(err, errsz, "Real-Debrid gave a link blep cannot use");
        platform_log("refused %s: %s", url, err);
        note_refusal(url, err);
        res->code = "debrid";
        return -1;
      }
      platform_log("debrid: %s resolved (%d connections allowed)", url,
                   conns);
      snprintf(given, sizeof(given), "%s", url);
      snprintf(url, sizeof(url), "%s", enc);
      if(!(name && name[0]) && file[0]) {
        name = file;
      }
    }
  } else if(captcha_handles(url, page, sizeof(page))) {
    return add_captcha(page, name, icon,
                       route && !strcmp(route, "direct") ? ROUTE_DIRECT :
                       ROUTE_RELAY, res, err, errsz);
  }

  url_file_name(url, clean, sizeof(clean));
  named = is_chosen(opt->name, clean) && is_chosen(opt->name, file);
  explicit_route = route && route[0];
  if(!explicit_route) {
    r = default_route(url);
  } else if(!strcmp(route, "direct")) {
    r = ROUTE_DIRECT;
  } else if(!strcmp(route, "relay")) {
    r = ROUTE_RELAY;
  } else {
    snprintf(err, errsz, "route must be direct or relay");
    res->code = "bad_request";
    return -1;
  }

  if(name && name[0]) {
    snprintf(clean, sizeof(clean), "%s", name);
  }
  clean_name(clean, sizeof(clean));

  /* The same link sent again while it is in progress is the same package:
     answer with the job that has it. */
  pthread_mutex_lock(&g_lock);
  id = find_in_progress(url);
  if(!id && given[0]) {
    id = find_in_progress(given);
  }
  pthread_mutex_unlock(&g_lock);
  if(id) {
    res->duplicate = 1;
    return id;
  }
  if(check && preflight(url, r == ROUTE_RELAY && explicit_route, BUSY_MS, res,
                        &redirected, err, errsz)) {
    if(debrid_err[0]) {
      snprintf(err, errsz, "%s", debrid_err);
      res->code = "debrid";
    } else if(debrid_list_missing(url, debrid_err, sizeof(debrid_err))) {
      size_t n = strlen(err);

      /* Why Real-Debrid was not asked, when the last try to fetch its
         list of hosters said. */
      snprintf(err + n, errsz > n ? errsz - n : 0, " (%s)", debrid_err[0] ?
               debrid_err :
               "Real-Debrid's list of hosters could not be fetched");
    }
    platform_log("refused %s: %s", url, err);
    note_refusal(url, err);
    return -1;
  }
  if(redirected && !explicit_route) {
    /* The downloader would append its query to the redirect target. */
    r = ROUTE_RELAY;
  }
  size = res->size;

  /* The fast relay (fast.h). A link that is relayed anyway is looked at
     now, so its first requests are answered from what the probe learnt;
     it is never handed back to the installer, which cannot fetch it (a
     query, a redirect) or was not wanted (the user asked for the relay).

     A debrid link that would go direct is moved to the relay only when a
     window is reserved for it: that is several times faster than the
     installer alone. Anything less (no place for a window left, the link
     on a lower rung) is not worth leaving the direct route, on which it
     is never slower than without blep. */
  memset(&hint, 0, sizeof(hint));
  hint.conns = given[0] ? conns : 0;
  hint.job = 1;
  if(r == ROUTE_RELAY) {
    fast = fast_probe(url, &hint, size, NULL, fast_err, sizeof(fast_err));
    probed = 1;
  } else if(!explicit_route && given[0] && conns >= FAST_MIN_CHUNKS) {
    hint.hand_back = 1;
    fast = fast_probe(url, &hint, size, NULL, fast_err, sizeof(fast_err));
    if(fast == FAST_MODE_WINDOW) {
      r = ROUTE_RELAY;
      probed = 1;
    } else {
      fast = FAST_MODE_NONE;
      hint.hand_back = 0;
      fast_forget(url);
    }
  }

  pthread_mutex_lock(&g_lock);
  if((id=find_in_progress(url)) ||   /* added while this one was checked */
     (given[0] && (id=find_in_progress(given)))) {
    pthread_mutex_unlock(&g_lock);
    res->duplicate = 1;
    return id;
  }
  if(!(j=take_slot())) {
    pthread_mutex_unlock(&g_lock);
    if(probed) {
      fast_forget(url);   /* no job will end and do it */
    }
    snprintf(err, errsz, "too many packages in progress");
    res->code = "too_many";
    return -1;
  }
  memset(j, 0, sizeof(*j));
  j->id = id = g_next_id++;
  snprintf(j->url, sizeof(j->url), "%s", url);
  snprintf(j->link, sizeof(j->link), "%s", given[0] ? given : url);
  snprintf(j->name, sizeof(j->name), "%s", clean);
  j->named = named;
  snprintf(j->icon, sizeof(j->icon), "%s", icon);
  j->route = r;
  j->size = size;
  j->conns = given[0] ? conns : 0;
  j->debrid = given[0] != 0;
  j->fast = fast;
  j->hand_back = hint.hand_back;
  j->state = JOB_QUEUED;
  j->created = time(NULL);
  pthread_cond_signal(&g_wake);
  pthread_mutex_unlock(&g_lock);

  platform_log("job %d: %s via %s%s%s", id, given[0] ? given : url,
               r == ROUTE_RELAY ? "relay" : "direct",
               fast == FAST_MODE_WINDOW ? " (fast: window)" :
               fast == FAST_MODE_PLAIN ? " (fast: plain)" : "",
               given[0] ? " (debrid)" : "");
  return id;
}

void
jobs_relay_progress(const char *url, uint64_t bytes, uint64_t total) {
  job_t *j = NULL;
  int i;

  pthread_mutex_lock(&g_lock);
  for(i = 0; i < JOBS_MAX; i++) {
    if(g_jobs[i].id && g_jobs[i].route == ROUTE_RELAY &&
       !strcmp(g_jobs[i].url, url) && (!j || g_jobs[i].id > j->id)) {
      j = &g_jobs[i];
    }
  }
  if(j) {
    if(total) {
      j->relay_total = total;
    }
    /* Counted, whatever part it was: the installer reads the last one early
       and one from the beginning at the very end. A few it reads twice. */
    j->relay_done += bytes;
    j->relay_at = now_ms();
    if(j->state == JOB_HANDED && j->content_id[0]) {
      j->state = j->seen ? JOB_DOWNLOADING : JOB_STARTING;
      j->message[0] = 0;
    }
  }
  pthread_mutex_unlock(&g_lock);
}

void
jobs_link_hint(const char *url, fast_hint_t *hint) {
  int i, id = 0;

  memset(hint, 0, sizeof(*hint));
  pthread_mutex_lock(&g_lock);
  for(i = 0; i < JOBS_MAX; i++) {
    if(g_jobs[i].id > id && !strcmp(g_jobs[i].url, url)) {
      id = g_jobs[i].id;
      hint->conns = g_jobs[i].conns;
      hint->hand_back = g_jobs[i].hand_back;
      hint->job = !is_finished(g_jobs[i].state);
    }
  }
  pthread_mutex_unlock(&g_lock);
}

void
jobs_relay_fast(const char *url, int mode) {
  int i;

  pthread_mutex_lock(&g_lock);
  for(i = 0; i < JOBS_MAX; i++) {
    if(g_jobs[i].id && g_jobs[i].route == ROUTE_RELAY &&
       !is_finished(g_jobs[i].state) && !strcmp(g_jobs[i].url, url)) {
      g_jobs[i].fast = mode;
    }
  }
  pthread_mutex_unlock(&g_lock);
}

/* Call with g_lock held. */
static void
set_cancelled(job_t *j, const char *message) {
  j->cancel = 1;
  j->state = JOB_FAILED;
  j->error = 0;
  snprintf(j->message, sizeof(j->message), "%s", message);
}

/* The console dropped the install that job id has. It keeps one install per
   package, so other jobs that wait for the same one are over too. */
static void
install_cancelled(int id, const char *content_id) {
  char url[URL_MAX];
  int i, more;

  do {
    more = 0;
    url[0] = 0;
    pthread_mutex_lock(&g_lock);
    for(i = 0; i < JOBS_MAX && !more; i++) {
      job_t *j = &g_jobs[i];

      if(!j->id || strcmp(j->content_id, content_id) ||
         j->state == JOB_DONE || j->state == JOB_FAILED ||
         (j->state == JOB_HANDED && j->id != id)) {
        continue;
      }
      if(j->route == ROUTE_RELAY) {
        snprintf(url, sizeof(url), "%s", j->url);
      }
      set_cancelled(j, "cancelled");
      more = 1;
    }
    pthread_mutex_unlock(&g_lock);
    if(url[0]) {
      fast_forget(url);
    }
  } while(more);
}

int
jobs_cancel(int id, int *gone, char *err, size_t errsz) {
  char content_id[CONTENT_ID_MAX] = "", url[URL_MAX] = "";
  int rc = 0;
  job_t *j;

  *gone = 0;
  pthread_mutex_lock(&g_lock);
  j = id > 0 ? find_job(id) : NULL;
  if(!j || j->state == JOB_DONE || j->state == JOB_FAILED) {
    pthread_mutex_unlock(&g_lock);
    *gone = 1;
    snprintf(err, errsz, "there is no such job in progress");
    return -1;
  }
  if(j->content_id[0]) {
    snprintf(content_id, sizeof(content_id), "%s", j->content_id);
    j->cancel = 1;           /* what the installer reports from now on is
                                no failure */
  } else if(j->state == JOB_STARTING) {
    /* The installer is looking at the link; submit_next() goes on. */
    j->cancel = 1;
    snprintf(j->message, sizeof(j->message), "cancelling");
  } else if(j->state == JOB_HANDED) {
    rc = -1;
  } else {
    if(j->state == JOB_QUEUED && j->route == ROUTE_RELAY) {
      snprintf(url, sizeof(url), "%s", j->url);
    }
    set_cancelled(j, "cancelled");
  }
  pthread_mutex_unlock(&g_lock);

  if(content_id[0]) {
    if((rc=platform_install_cancel(content_id))) {
      pthread_mutex_lock(&g_lock);
      if((j=find_job(id)) && j->cancel && j->state == JOB_FAILED) {
        rc = 0;                 /* cancelled twice at once: the other did */
      } else if(j) {
        j->cancel = 0;
      }
      pthread_mutex_unlock(&g_lock);
    } else {
      install_cancelled(id, content_id);
    }
  }
  if(url[0]) {
    fast_forget(url);
  }
  if(rc) {
    if(rc == -1) {
      snprintf(err, errsz, "blep cannot cancel it; cancel it under Downloads "
               "on the console");
    } else {
      snprintf(err, errsz, "the console did not cancel it (0x%08X); cancel it "
               "under Downloads there", (unsigned)rc);
    }
    return -1;
  }
  platform_log("job %d: cancelled", id);
  return 0;
}

void
jobs_clear_finished(void) {
  int i;

  pthread_mutex_lock(&g_lock);
  for(i = 0; i < JOBS_MAX; i++) {
    if(g_jobs[i].id && is_finished(g_jobs[i].state)) {
      g_jobs[i].id = 0;
    }
  }
  pthread_mutex_unlock(&g_lock);
}

/* Appends one job as a JSON object. Call with g_lock held. */
static void
job_json(const job_t *j, int64_t now, sbuf_t *sb) {
  uint64_t done = j->seen ? j->done : j->relay_done;
  uint64_t total = j->seen && j->total ? j->total :
    j->relay_total ? j->relay_total : j->size;
  char message[192];

  snprintf(message, sizeof(message), "%s", j->message);
  if(j->state == JOB_STARTING && g_call_job == j->id && !j->cancel &&
     now - g_call_since >= CALL_SLOW_MS) {
    snprintf(message, sizeof(message),
             "waiting for the console's installer (%d s)",
             (int)((now - g_call_since) / 1000));
  }
  if(total && done > total) {
    done = total;
  }

  sb_printf(sb, "{\"id\":%d,\"name\":\"", j->id);
  sb_json(sb, j->name);
  sb_printf(sb, "\",\"url\":\"");
  sb_json(sb, j->link);
  sb_printf(sb, "\",%s\"icon\":\"",
            j->debrid ? "\"debrid\":true," : "");
  sb_json(sb, j->icon);
  if(j->cover[0]) {
    sb_printf(sb, "\",\"cover\":\"/cover/%s.png", j->cover);
  }
  sb_printf(sb, "\",\"route\":\"%s\",%s\"state\":\"%s\",\"content_id\":\"",
            j->route == ROUTE_RELAY ? "relay" : "direct",
            j->route != ROUTE_RELAY ? "" :
            j->fast == FAST_MODE_WINDOW ? "\"fast\":\"window\"," :
            j->fast == FAST_MODE_PLAIN ? "\"fast\":\"plain\"," : "",
            state_name(j->state));
  sb_json(sb, j->content_id);
  sb_printf(sb, "\",\"system\":\"");
  sb_json(sb, j->system);
  sb_printf(sb, "\",\"done\":%llu,\"total\":%llu,",
            (unsigned long long)done, (unsigned long long)total);
  if(j->error) {
    sb_printf(sb, "\"error\":\"0x%08X\",", (unsigned)j->error);
  } else {
    sb_printf(sb, "\"error\":null,");
  }
  if(j->cancel && j->state == JOB_FAILED) {
    sb_printf(sb, "\"cancelled\":true,");
  }
  if(j->paused && is_loading(j->state)) {
    sb_printf(sb, "\"paused\":true,");
  }
  if(j->state == JOB_DONE && j->there) {
    sb_printf(sb, "\"installed\":%s,", j->there > 0 ? "true" : "false");
  }
  sb_printf(sb, "\"message\":\"");
  sb_json(sb, message);
  sb_printf(sb, "\",\"created\":%lld}", (long long)j->created);
}

/* Asks the console whether the titles of finished jobs are still there: the
   user can delete them at any time. id 0: of every job. The question takes
   it less than a millisecond, and is not repeated for THERE_MS. */
static void
look_for_titles(int id) {
  struct { int id; char title[10]; } ask[JOBS_MAX];
  int64_t now = now_ms();
  int i, n = 0, there;

  pthread_mutex_lock(&g_lock);
  for(i = 0; i < JOBS_MAX; i++) {
    job_t *j = &g_jobs[i];

    /* IV9999-EZRC00001_00-EZREMOTECLIENT01: the title is in the middle */
    if(j->id && (!id || j->id == id) && j->state == JOB_DONE &&
       strlen(j->content_id) > 16 && j->content_id[6] == '-' &&
       (!j->there_ms || now - j->there_ms >= THERE_MS)) {
      ask[n].id = j->id;
      snprintf(ask[n].title, sizeof(ask[n].title), "%.9s",
               j->content_id + 7);
      j->there_ms = now;
      n++;
    }
  }
  pthread_mutex_unlock(&g_lock);
  for(i = 0; i < n; i++) {
    job_t *j;

    if((there=platform_app_exists(ask[i].title)) < 0) {
      continue;
    }
    pthread_mutex_lock(&g_lock);
    /* Just after an install the console may not list it yet: that is not
       "deleted". */
    if((j=find_job(ask[i].id)) &&
       (there || j->there || now - j->seen_ms >= NOT_THERE_MS)) {
      j->there = there ? 1 : -1;
    }
    pthread_mutex_unlock(&g_lock);
  }
}

void
jobs_json(sbuf_t *sb) {
  job_t *order[JOBS_MAX];
  int64_t now = now_ms();
  int count = 0, i, k;

  look_for_titles(0);
  pthread_mutex_lock(&g_lock);
  for(i = 0; i < JOBS_MAX; i++) {
    if(g_jobs[i].id) {
      order[count++] = &g_jobs[i];
    }
  }
  for(i = 1; i < count; i++) {   /* newest first */
    for(k = i; k > 0 && order[k]->id > order[k - 1]->id; k--) {
      job_t *t = order[k];

      order[k] = order[k - 1];
      order[k - 1] = t;
    }
  }
  sb_printf(sb, "[");
  for(i = 0; i < count; i++) {
    sb_printf(sb, "%s", i ? "," : "");
    job_json(order[i], now, sb);
  }
  sb_printf(sb, "]");
  pthread_mutex_unlock(&g_lock);
}

int
jobs_json_one(int id, sbuf_t *sb) {
  job_t *j;
  int rc = -1;

  if(id > 0) {
    look_for_titles(id);
  }
  pthread_mutex_lock(&g_lock);
  if(id > 0 && (j=find_job(id))) {
    job_json(j, now_ms(), sb);
    rc = 0;
  }
  pthread_mutex_unlock(&g_lock);
  return rc;
}


/* ---- worker ------------------------------------------------------------- */

static void
relay_uri(const char *url, char *out, size_t outsz) {
  char encoded[RELAY_URI_MAX];

  b64url_encode(url, strlen(url), encoded, sizeof(encoded));
  snprintf(out, outsz, "http://127.0.0.1:%d/relay/%s/package.pkg", g_port,
           encoded);
}

static void
keep_cover(title_t *t) {
  int i;

  pthread_mutex_lock(&g_lock);
  for(i = 0; i < COVERS_MAX && strcmp(g_covers[i].id, t->content_id); i++) {
  }
  if(i == COVERS_MAX) {
    i = g_cover_next;
    g_cover_next = (g_cover_next + 1) % COVERS_MAX;
  }
  free(g_covers[i].png);
  snprintf(g_covers[i].id, sizeof(g_covers[i].id), "%s", t->content_id);
  g_covers[i].png = t->icon;
  g_covers[i].len = t->icon_len;
  t->icon = NULL;
  pthread_mutex_unlock(&g_lock);
}

unsigned char *
jobs_cover(const char *id, size_t *len) {
  unsigned char *png = NULL;
  int i;

  pthread_mutex_lock(&g_lock);
  for(i = 0; i < COVERS_MAX && id[0]; i++) {
    if(g_covers[i].png && !strcmp(g_covers[i].id, id) &&
       (png=malloc(g_covers[i].len))) {
      memcpy(png, g_covers[i].png, g_covers[i].len);
      *len = g_covers[i].len;
      break;
    }
  }
  pthread_mutex_unlock(&g_lock);
  return png;
}

/* Gives job id the name and the picture that its package has, where the
   sender gave none. The install goes on without them when the server does
   not answer soon. */
static void
read_title(int id, const char *url, int want_name, int want_icon) {
  int64_t start = now_ms();
  unsigned char *first;
  title_t t;
  job_t *j;
  int rc;

  if(!want_name && !want_icon) {
    return;
  }
  if(jobs_fetch_slot_take(TITLE_MS)) {
    return;
  }
  if((first=malloc(TITLE_PART)) && !fast_start(url, first, TITLE_PART)) {
    free(first);
    first = NULL;
  }
  rc = title_read(url, want_icon, TITLE_MS, 0, first, &t);
  free(first);
  jobs_fetch_slot_give();
  if(rc) {
    platform_log("job %d: no name in the package (%d ms)", id,
                 (int)(now_ms() - start));
    return;
  }
  platform_log("job %d: it is %s, picture of %zu bytes (%d ms)", id,
               t.name[0] ? t.name : "(no name)", t.icon_len,
               (int)(now_ms() - start));
  if(t.icon && t.content_id[0]) {
    keep_cover(&t);
  }
  free(t.icon);
  pthread_mutex_lock(&g_lock);
  if((j=find_job(id))) {
    if(want_name && t.name[0]) {
      snprintf(j->name, sizeof(j->name), "%s", t.name);
      clean_name(j->name, sizeof(j->name));
    }
    if(t.icon_len) {         /* kept under its content id, if it has one */
      snprintf(j->cover, sizeof(j->cover), "%s", t.content_id);
    }
  }
  pthread_mutex_unlock(&g_lock);
}

/* Writes down the jobs that have ended. */
static void
note_ends(void) {
  char line[400];
  int i;

  for(i = 0; i < JOBS_MAX; i++) {
    job_t *j = &g_jobs[i];

    line[0] = 0;
    pthread_mutex_lock(&g_lock);
    if(j->id && !j->noted && (j->state == JOB_DONE ||
                              j->state == JOB_HANDED ||
                              j->state == JOB_FAILED)) {
      j->noted = 1;
      if(j->state != JOB_FAILED) {
        snprintf(line, sizeof(line), "job %d %s", j->id,
                 j->state == JOB_DONE ? "installed" :
                 "is the console's now: blep cannot follow it");
      } else if(j->cancel) {
        snprintf(line, sizeof(line), "job %d cancelled", j->id);
      } else {
        char code[24] = "";

        if(j->error) {
          snprintf(code, sizeof(code), " (0x%08X)", (unsigned)j->error);
        }
        snprintf(line, sizeof(line), "job %d failed%s: %s: %s", j->id, code,
                 j->name, j->message);
      }
    }
    pthread_mutex_unlock(&g_lock);
    if(line[0]) {
      journal("%s", line);
    }
  }
}

static void poll_due(void);

/* Hands the oldest queued job to the installer. Returns 0 when there was
   none. Each step can take seconds, so the installer is asked about the
   others in between: what it says of a package that is ready does not stay
   for long. */
static int
submit_next(void) {
  char url[URL_MAX], name[NAME_MAX_LEN], icon[URL_MAX], uri[RELAY_URI_MAX];
  char content_id[CONTENT_ID_MAX], host[128];
  job_route_t route;
  job_t *j = NULL;
  uint64_t size;
  int i, id, err, want_name, want_icon, forget = 0, cancel = 0;

  pthread_mutex_lock(&g_lock);
  for(i = 0; i < JOBS_MAX; i++) {
    if(g_jobs[i].id && g_jobs[i].state == JOB_QUEUED &&
       (!j || g_jobs[i].id < j->id)) {
      j = &g_jobs[i];
    }
  }
  if(!j) {
    pthread_mutex_unlock(&g_lock);
    return 0;
  }
  j->state = JOB_STARTING;
  j->started_ms = now_ms();
  id = j->id;
  route = j->route;
  snprintf(url, sizeof(url), "%s", j->url);
  want_name = !j->named;
  want_icon = !j->icon[0];
  pthread_mutex_unlock(&g_lock);

  poll_due();
  read_title(id, url, want_name, want_icon);

  pthread_mutex_lock(&g_lock);
  if(!(j=find_job(id)) || j->cancel) {   /* cancelled in the meantime */
    if(j) {
      set_cancelled(j, "cancelled");
    }
    pthread_mutex_unlock(&g_lock);
    if(route == ROUTE_RELAY) {
      fast_forget(url);
    }
    return 1;
  }
  snprintf(name, sizeof(name), "%s", j->name);
  if(j->cover[0]) {
    snprintf(icon, sizeof(icon), "http://127.0.0.1:%d/cover/%s.png", g_port,
             j->cover);
  } else {
    snprintf(icon, sizeof(icon), "%s", j->icon);
  }
  size = j->size;
  j->started_ms = now_ms();
  g_call_job = id;
  g_call_since = j->started_ms;
  pthread_mutex_unlock(&g_lock);

  if(route == ROUTE_RELAY) {
    relay_uri(url, uri, sizeof(uri));
  } else {
    snprintf(uri, sizeof(uri), "%s", url);
  }
  /* Written before the call: whatever comes after it, this is known. */
  url_host(url, host, sizeof(host));
  journal("job %d: %s, %.2f GB from %s, %s", id, name, (double)size / 1e9,
          host, route == ROUTE_RELAY ? "through blep" : "direct");
  journal_flush();
  err = platform_install(uri, name, icon, content_id);

  pthread_mutex_lock(&g_lock);
  g_call_job = 0;
  if((j=find_job(id))) {
    j->started_ms = now_ms();
    j->next_poll_ms = j->started_ms + POLL_ACTIVE_MS;
    if(err) {
      j->state = JOB_FAILED;
      j->error = err;
      forget = route == ROUTE_RELAY;
      describe_error((unsigned)err, j->message, sizeof(j->message),
                     "the console's installer refused the link");
    } else if(content_id[0]) {
      snprintf(j->content_id, sizeof(j->content_id), "%s", content_id);
    } else {
      j->state = JOB_HANDED;
      snprintf(j->message, sizeof(j->message),
               "follow it under Downloads on the console");
    }
    cancel = j->cancel;
    if(cancel && err) {
      set_cancelled(j, "cancelled");
    } else if(cancel && !content_id[0]) {
      cancel = j->cancel = 0;        /* nothing to name it by: it goes on */
    }
  }
  pthread_mutex_unlock(&g_lock);
  if(cancel) {
    if(!err && content_id[0]) {
      if(!platform_install_cancel(content_id)) {
        install_cancelled(id, content_id);
        return 1;
      }
      forget = 0;
      pthread_mutex_lock(&g_lock);
      if((j=find_job(id)) && j->state != JOB_FAILED) {
        j->cancel = 0;
        snprintf(j->message, sizeof(j->message), "the console did not cancel "
                 "it; cancel it under Downloads");
      }
      pthread_mutex_unlock(&g_lock);
    }
    if(forget) {
      fast_forget(url);
    }
    return 1;
  }
  if(forget) {
    fast_forget(url);
  }

  if(err) {
    char text[96];

    describe_error((unsigned)err, text, sizeof(text), "refused");
    platform_notify("%s: install failed: %s (0x%08X)", name, text,
                    (unsigned)err);
  } else {
    platform_notify("Downloading %s", name);
  }
  return 1;
}

/* Whether what was missing at the last report cannot have come until now.
   The installer says "none" after a cancel, but also some time after an
   install, and "playable" in between is only seen by who asks in time. So
   the clock decides, with what a gigabit line can carry: how fast it was so
   far says nothing about its last second. Call with g_lock held. */
static int
unfinished(const job_t *j, int64_t now) {
  int64_t took = now - j->asked_ms;
  uint64_t left = j->total - j->done;

  if(!j->seen || !j->total || j->done >= j->total ||
     (time(NULL) - j->asked_at) * 1000 > took + SLEPT_MS) {
    return 0;
  }
  if(j->paused && took <= GONE_PAUSED_MS) {
    return 1;
  }
  if(j->route == ROUTE_RELAY && left <= FAST_MEM_MAX) {
    return 0;                /* blep can have had it in its memory */
  }
  return left / GONE_SPEED > (uint64_t)took;
}

/* The console keeps one install per package: whether it is a newer job's.
   Call with g_lock held. */
static int
has_newer(const job_t *j) {
  int i;

  for(i = 0; i < JOBS_MAX; i++) {
    if(g_jobs[i].id > j->id && !strcmp(g_jobs[i].content_id, j->content_id)) {
      return 1;
    }
  }
  return 0;
}

/* Applies one status report, or its absence, to a job: asked for at the time
   asked, answered at the time now. Returns the error code when the job has
   just failed. Call with g_lock held. */
static int
apply_status(job_t *j, int found, const install_status_t *st, int64_t asked,
             int64_t now) {
  const char *word = found ? st->system : "";
  int none = 0;

  /* "none": nothing is being installed for this content id. */
  if(found && !strcmp(word, "none") && !st->error) {
    found = 0;
    none = 1;
  }
  if(found) {
    int failing = st->error || !strcmp(word, "error") ||
      !strcmp(word, "canceled") || !strcmp(word, "cancelled") ||
      !strcmp(word, "none");

    j->gone = j->vague = 0;
    j->paused = !strcmp(word, "paused");
    j->seen = 1;
    j->seen_ms = now;
    j->asked_ms = asked;
    j->asked_at = time(NULL);
    j->next_poll_ms = now + POLL_ACTIVE_MS;
    snprintf(j->system, sizeof(j->system), "%s", word);
    j->done = st->done;
    if(st->total) {
      j->total = st->total;
    }
    if(failing) {
      int code = st->error ? st->error : -1;

      if(j->error_pending != code) {
        j->error_pending = code;   /* wait for a second report */
        return 0;
      }
      if(!st->error && !strncmp(word, "cancel", 6)) {
        set_cancelled(j, "cancelled on the console");
        return 0;
      }
      j->state = JOB_FAILED;
      j->error = st->error;
      if(st->error_text[0]) {
        snprintf(j->message, sizeof(j->message), "%s", st->error_text);
      } else {
        describe_error((unsigned)st->error, j->message, sizeof(j->message),
                       "the install failed");
      }
      return code;
    }
    j->error_pending = 0;
    if(j->state == JOB_HANDED) {
      j->message[0] = 0;
    }
    if(!strcmp(word, "playable") || !strcmp(word, "installed")) {
      j->state = JOB_DONE;
    } else if(!strcmp(word, "promoting") ||
              (j->total && j->done >= j->total)) {
      j->state = JOB_INSTALLING;
    } else if(!strcmp(word, "transferring") || j->paused || j->total ||
              j->done) {
      j->state = JOB_DOWNLOADING;
    } else if(j->state == JOB_HANDED) {
      j->state = JOB_STARTING;
    }
    return 0;
  }

  if(!none) {
    j->gone = 0;             /* no answer at all */
  }
  if(j->state == JOB_HANDED) {
    j->next_poll_ms = now + POLL_HANDED_MS;
    return 0;
  }
  if(j->error_pending == -1 && !strncmp(j->system, "cancel", 6)) {
    set_cancelled(j, "cancelled on the console");
    return 0;
  }
  if(j->error_pending) {
    /* It reported an error and then went away: that was its last word. */
    j->state = JOB_FAILED;
    j->error = j->error_pending == -1 ? 0 : j->error_pending;
    describe_error((unsigned)j->error, j->message, sizeof(j->message),
                   "the install failed");
    return j->error_pending;
  }
  j->next_poll_ms = now + POLL_ACTIVE_MS;
  /* The installer had a part of it, and from one moment to the next has
     nothing: the user cancelled it under Downloads. Not while it still
     reads from the relay. */
  if(j->gone && j->relay_at > j->gone_ms) {
    j->gone = 0;
  }
  if(none && (j->gone || unfinished(j, now))) {
    j->gone_ms = now;
    if(++j->gone >= GONE_REPORTS) {
      set_cancelled(j, "cancelled on the console");
    }
    return 0;
  }
  j->vague = none && j->seen && !(j->total && j->done >= j->total);
  {
    int64_t quiet = now - (j->seen ? j->seen_ms : j->started_ms);

    if(j->seen && j->total && j->done >= j->total &&
       quiet >= FINISH_AFTER_MS) {
      j->state = JOB_DONE;
    } else if(!j->seen && j->relay_total && j->relay_done >= j->relay_total &&
              now - j->relay_at >= RELAY_DONE_MS) {
      /* The relay delivered the whole file and the installer never said a
         word: the console has it, but blep cannot follow it. */
      j->state = JOB_HANDED;
      j->next_poll_ms = now + POLL_HANDED_MS;
      snprintf(j->message, sizeof(j->message),
               "delivered; follow it under Downloads on the console");
    } else if(j->relay_at && now - j->relay_at < RELAY_ACTIVE_MS) {
      if(!j->seen) {
        j->state = JOB_DOWNLOADING;
      }
    } else if(quiet >= (j->seen ? HANDED_SEEN_MS : HANDED_UNSEEN_MS)) {
      j->state = JOB_HANDED;
      j->next_poll_ms = now + POLL_HANDED_MS;
      snprintf(j->message, sizeof(j->message), "%s", j->vague ?
               "not under Downloads any more: installed, or cancelled there" :
               "follow it under Downloads on the console");
    }
  }
  return 0;
}

/* The installer does not have job id any more, and it may have finished it or
   not: a title that is not on the console after a while was not installed.
   One that is there can be from before, so that says nothing. Returns 1 when
   the job is over now. */
static int
not_installed(int id) {
  char title[10] = "";
  int over = 0;
  job_t *j;

  pthread_mutex_lock(&g_lock);
  if((j=find_job(id)) && j->vague && is_loading(j->state) &&
     now_ms() - j->seen_ms >= NOT_THERE_MS && strlen(j->content_id) > 16 &&
     j->content_id[6] == '-') {
    snprintf(title, sizeof(title), "%.9s", j->content_id + 7);
  }
  pthread_mutex_unlock(&g_lock);
  if(!title[0] || platform_app_exists(title)) {
    return 0;
  }
  pthread_mutex_lock(&g_lock);
  if((j=find_job(id)) && j->vague && is_loading(j->state)) {
    set_cancelled(j, j->cancel ? "cancelled" : "cancelled on the console");
    over = 1;
  }
  pthread_mutex_unlock(&g_lock);
  return over;
}

/* Asks the installer about every job that is due. */
static void
poll_due(void) {
  char ids[JOBS_MAX][CONTENT_ID_MAX];
  int job_ids[JOBS_MAX];
  int64_t now = now_ms();
  int count = 0, i;

  pthread_mutex_lock(&g_lock);
  for(i = 0; i < JOBS_MAX; i++) {
    job_t *j = &g_jobs[i];

    if(j->id && j->content_id[0] && j->state != JOB_QUEUED &&
       j->state != JOB_DONE && j->state != JOB_FAILED &&
       now >= j->next_poll_ms &&
       !(j->state == JOB_HANDED && has_newer(j))) {
      job_ids[count] = j->id;
      snprintf(ids[count], CONTENT_ID_MAX, "%s", j->content_id);
      count++;
    }
  }
  pthread_mutex_unlock(&g_lock);

  for(i = 0; i < count; i++) {
    char name[NAME_MAX_LEN] = "", url[URL_MAX] = "";
    install_status_t st;
    int64_t asked = now_ms();
    int found = !platform_install_status(ids[i], &st);
    int failed = 0, over = 0;
    job_t *j;

    pthread_mutex_lock(&g_lock);
    if((j=find_job(job_ids[i])) && j->state != JOB_DONE &&
       j->state != JOB_FAILED) {
      int was_loading = is_loading(j->state), ours = j->cancel;

      failed = apply_status(j, found, &st, asked, now_ms());
      if(ours) {             /* with POST /api/cancel, at this moment */
        failed = 0;
        if(j->state == JOB_FAILED) {
          set_cancelled(j, "cancelled");
        }
      }
      snprintf(name, sizeof(name), "%s", j->name);
      if(was_loading && j->route == ROUTE_RELAY) {
        snprintf(url, sizeof(url), "%s", j->url);
        over = !is_loading(j->state);
      }
    }
    pthread_mutex_unlock(&g_lock);
    if((not_installed(job_ids[i]) || over) && url[0]) {
      /* The installer has the whole package, or gave up: what the fast
         relay holds for the link goes now. */
      fast_forget(url);
    }

    if(failed == -1) {
      platform_notify("%s: install failed", name);
    } else if(failed) {
      char text[96];

      describe_error((unsigned)failed, text, sizeof(text), "error");
      platform_notify("%s: install failed: %s (0x%08X)", name, text,
                      (unsigned)failed);
    }
  }
}

static void
wait_ms(int ms) {
  pthread_mutex_lock(&g_lock);
  cond_wait_ms(&g_wake, &g_lock, ms);
  pthread_mutex_unlock(&g_lock);
}

static void *
worker_main(void *arg) {
  (void)arg;
  for(;;) {
    note_ends();
    journal_flush();
    if(submit_next()) {
      poll_due();
      continue;
    }
    poll_due();
    wait_ms(500);
  }
  return NULL;
}

int
jobs_start(int port) {
  pthread_attr_t attr;
  pthread_t tid;
  int rc;

  g_port = port;
  cond_init_monotonic(&g_wake);
  cond_init_monotonic(&g_fetch_free);

  /* A thread created without attributes gets 64 KiB on the console. */
  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, THREAD_STACK);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  rc = pthread_create(&tid, &attr, worker_main, NULL);
  pthread_attr_destroy(&attr);
  return rc ? -1 : 0;
}
