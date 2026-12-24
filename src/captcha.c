/* blep - captcha: the hoster's page and the thread that waits for its link;
   see captcha.h.

   A job goes through two stages. In the state "captcha" it needs the user:
   its page is open and blep looks for the link. These jobs take turns, one
   page at a time, oldest first. Once blep has the link, the user is never
   asked again for as long as it works: when the server that keeps the file
   is too busy to answer, the job is "waiting", with no page open, and holds
   up no other. A link stays known after its job is over.

   The thread sleeps for good while there are no such jobs.

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include "captcha.h"
#include "http.h"
#include "jobs.h"
#include "platform.h"
#include "tls.h"
#include "util.h"

#define PASS_MS       (10 * 60 * 1000)   /* for the user, per opened page */
#define LOOK_MS       1000               /* between looks into the browser */
#define QUIET_US      1000               /* a look costs 0.3 s of CPU time: none
                                            while the browser's process ran
                                            for less. An idle page takes 0.1 ms
                                            a second, a link's arrival 6 ms */
#define QUIET_MS      10000              /* but one at least so often */
#define AGAIN_MS      5000               /* before a link that cannot be used is
                                            tried again; up to three times as
                                            long after that */
#define LOST_TIMES    3                  /* so often in a row a link must be of
                                            no use before the user is asked for
                                            another */
#define CLOSED_MS     8000               /* no page for so long: it was closed */
#define GONE_MS       30000              /* and for so long: the user does not
                                            want it. Until then its link can
                                            still come, or the page again */
#define OPEN_MS       2500               /* until a page that was opened is up:
                                            1.5 s measured. Before that it
                                            cannot be closed */
#define BUSY_PAUSE_MS 30000              /* the longest pause between two tries
                                            of a link whose server is busy */
#define BUSY_END_MS   (60 * 60 * 1000)   /* for how long it is tried */
#define FIRST_TRY_MS  8000               /* how long one try may ask a busy */
#define NEXT_TRY_MS   3000               /* server */
#define LINKS_KEPT    64
#define LOST_KEPT     64
#define ANSWER_MAX    4096
#define PASS_IT       "pass the check in the console's browser"

typedef struct candidate {
  char link[CAPTCHA_LINK_MAX];
  int64_t next_ms;          /* not tried before */
  int tries;                /* without success */
  int sure;                 /* it is this job's: known, or it came while the
                               page was open. Others were in the browser */
} candidate_t;

/* A job that has its link, but the server that keeps the file does not give
   it. */
typedef struct waiting {
  jobs_captcha_t job;       /* id 0: free */
  char link[CAPTCHA_LINK_MAX];
  int64_t next_ms, end_ms;
  int pause_ms;
  int lost;                 /* so often in a row it was of no use */
} waiting_t;

/* The link a page gave, so that nobody has to pass its check twice. */
typedef struct known {
  char page[96];
  char link[CAPTCHA_LINK_MAX];
  int doubt;                /* its server did not give the file for an hour:
                               next time only a try, not a reason to wait */
} known_t;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_wake = PTHREAD_COND_INITIALIZER;
static int g_running;       /* the thread was started */
static int g_new;           /* a job came in */
static int g_again;         /* the page on the TV is to be opened again */
static int g_page_job;      /* whose page that is */

/* Only the thread uses these. */
static jobs_captcha_t g_job;               /* whose page it is */
static candidate_t g_found[LINKS_KEPT];
static int g_found_count;
static int g_paged;                        /* its page was opened */
static int g_crowded;                      /* more links than fit before it
                                              was: a new one can be old */
static int g_came;                         /* the link that was taken is new,
                                              not one that began to work */
static int64_t g_opened_ms;                /* the last page was opened */
static int g_looks;
static platform_browser_t g_looked;        /* the browser at the last look */
static int64_t g_looked_ms;
static waiting_t g_waiting[JOBS_MAX];
static known_t g_known[JOBS_MAX];
static int g_known_next;
static uint64_t g_lost[LOST_KEPT];         /* links that were given up: these
                                              count only when they work */
static int g_lost_next;


/* ---- VikingFile ---------------------------------------------------------- */

static const char SITE[] = "https://vikingfile.com";

/* The hoster's names: links to files carry the first one, its pages open
   under the second. */
static const char *const ORIGINS[] = {
  SITE, "https://vik1ngf1le.online", NULL
};

/* The desktop build's tests put their own server here. */
static const char *
test_site(void) {
#ifdef BLEP_HOST
  const char *site = getenv("BLEP_CAPTCHA_SITE");

  return site && site[0] ? site : NULL;
#else
  return NULL;
#endif
}

static int64_t
pass_time(void) {
#ifdef BLEP_HOST
  const char *ms = getenv("BLEP_CAPTCHA_PASS_MS");

  if(ms) {
    return atoi(ms);
  }
#endif
  return PASS_MS;
}

static const char *const *
origins(void) {
  static const char *test[2];

  if(!test_site()) {
    return ORIGINS;
  }
  test[0] = test_site();
  return test;
}

static const char *
site(void) {
  return test_site() ? test_site() : SITE;
}

static int
own_host(const http_url_t *u) {
  const char *const *o;

  for(o = origins(); *o; o++) {
    http_url_t known;

    if(!http_url_split(*o, &known) &&
       (!strcasecmp(u->host, known.host) ||
        (!strncasecmp(u->host, "www.", 4) &&
         !strcasecmp(u->host + 4, known.host)))) {
      return 1;
    }
  }
  return 0;
}

int
captcha_handles(const char *url, char *page, size_t pagesz) {
  http_url_t u;
  size_t n = 0;

  if(http_url_split(url, &u) || !own_host(&u) || u.path_len < 3 ||
     strncmp(u.path, "/f/", 3)) {
    return 0;
  }
  while(n < u.path_len - 3 &&
        strchr("0123456789abcdefghijklmnopqrstuvwxyz"
               "ABCDEFGHIJKLMNOPQRSTUVWXYZ", u.path[3 + n])) {
    n++;
  }
  if(n < 4 || n > 40 ||
     (n < u.path_len - 3 && !strchr("/?", u.path[3 + n]))) {
    return 0;
  }
  snprintf(page, pagesz, "%s/f/%.*s", site(), (int)n, u.path + 3);
  return 1;
}

/* The answer of the site's API to a question about one file. Returns the
   HTTP status, or -1 with err. */
static int
ask(const char *id, char *answer, size_t answersz, char *err, size_t errsz) {
  static const http_opts_t opts = {
    .connect_ms = 15 * 1000,
    .io_ms = 20 * 1000,
    .total_ms = 30 * 1000,
  };
  http_answer_t *a = malloc(sizeof(*a));
  http_t *h = http_new(&opts);
  char url[256], form[64];
  size_t len = 0;
  long n = 0;
  int rc = -1;

  snprintf(url, sizeof(url), "%s/api/check-file", site());
  snprintf(form, sizeof(form), "hash=%s", id);
  if(!a || !h) {
    snprintf(err, errsz, "out of memory");
  } else if(!strncmp(url, "https:", 6) && tls_ready(err, errsz)) {
    /* err has the reason */
  } else if(!http_request(h, "POST", url, NULL, NULL, form, a, err, errsz)) {
    while(len < answersz - 1 &&
          (n=http_read(h, answer + len, answersz - 1 - len)) > 0) {
      len += (size_t)n;
    }
    if(n < 0) {
      snprintf(err, errsz, "the answer was cut off");
    } else if(len == answersz - 1) {
      snprintf(err, errsz, "the answer is too long");
    } else {
      rc = a->status;
    }
  }
  answer[len] = 0;
  http_close(h);
  free(a);
  return rc;
}

static int
is_pkg(const char *file) {
  size_t n = strlen(file);

  return n > 4 && file[n - 4] == '.' && (file[n - 3] | 32) == 'p' &&
    (file[n - 2] | 32) == 'k' && (file[n - 1] | 32) == 'g';
}

int
captcha_look_up(const char *page, char *file, size_t filesz, uint64_t *size,
                const char **code, int *status, char *err, size_t errsz) {
  const char *id = strrchr(page, '/') + 1;
  char answer[ANSWER_MAX], why[160] = "";
  long n = 0;
  int rc;

  file[0] = 0;
  *size = 0;
  *code = "unreachable";
  *status = 0;
  if(jobs_fetch_slot_take(30 * 1000)) {
    snprintf(err, errsz, "too busy");
    return -1;
  }
  rc = ask(id, answer, sizeof(answer), why, sizeof(why));
  jobs_fetch_slot_give();
  if(rc < 0) {
    snprintf(err, errsz, "VikingFile did not answer: %s", why);
    return -1;
  }
  if(rc != 200) {
    snprintf(err, errsz, "VikingFile answered HTTP %d", rc);
    *code = "http_status";
    *status = rc;
    return -1;
  }
  if(json_is_false(answer, "exist")) {
    snprintf(err, errsz, "the file is no longer on VikingFile");
    *code = "http_status";
    *status = 404;
    return -1;
  }
  if(!json_get_string(answer, "name", file, filesz) ||
     strlen(file) >= filesz - 1 || !json_get_int(answer, "size", &n) ||
     n <= 0 || (uint64_t)n > 1ULL << 52) {
    snprintf(err, errsz, "VikingFile's answer could not be read");
    return -1;
  }
  *size = (uint64_t)n;
  if(!is_pkg(file)) {
    snprintf(err, errsz, "the file on VikingFile is not a PKG file");
    *code = "not_package";
    return -1;
  }
  return 0;
}


/* ---- the browser --------------------------------------------------------- */

/* Adds a link to those to try. When there are too many, one that was of no
   use makes room. */
static void
keep(const char *link, void *ctx) {
  candidate_t *c = NULL;
  int i;

  for(i = 0; i < g_found_count; i++) {
    if(!strcmp(g_found[i].link, link)) {
      return;
    }
    if(g_found[i].tries && (!c || g_found[i].tries > c->tries)) {
      c = &g_found[i];
    }
  }
  if(g_found_count < LINKS_KEPT) {
    c = &g_found[g_found_count++];
  } else if(!g_paged) {
    g_crowded = 1;
  }
  if(c) {
    memset(c, 0, sizeof(*c));
    snprintf(c->link, sizeof(c->link), "%s", link);
    c->sure = g_paged && !g_crowded;
  }
}

static int
scan(const unsigned char *b, size_t len, void *ctx) {
  captcha_scan(b, len, origins(), g_job.file, keep, NULL);
  return 0;
}

/* Looks for the job's link in the browser, unless nothing can have come
   since the last look. */
static void
look(const platform_browser_t *b) {
  int64_t start = now_ms(), bytes;

  if(g_looks && b->pid == g_looked.pid && b->ran_us >= g_looked.ran_us &&
     b->ran_us - g_looked.ran_us < QUIET_US &&
     start - g_looked_ms < QUIET_MS) {
    return;
  }
  if((bytes=platform_browser_memory(b, scan, NULL)) < 0) {
    return;
  }
  g_looked = *b;
  g_looked_ms = start;

  if(!g_looks++) {
    platform_log("captcha: job %d: read %lld KiB of the browser's memory in "
                 "%lld ms, %d link(s)", g_job.id, (long long)(bytes / 1024),
                 (long long)(now_ms() - start), g_found_count);
  }
}

static known_t *
known(const char *page) {
  int i;

  for(i = 0; i < JOBS_MAX; i++) {
    if(g_known[i].page[0] && !strcmp(g_known[i].page, page)) {
      return &g_known[i];
    }
  }
  return NULL;
}

static uint64_t
hash(const char *page, const char *link) {
  uint64_t h = 14695981039346656037ULL;

  for(; *page; page++) {
    h = (h ^ (unsigned char)*page) * 1099511628211ULL;
  }
  for(; *link; link++) {
    h = (h ^ (unsigned char)*link) * 1099511628211ULL;
  }
  return h;
}

/* The entry of a link that was given up for a page, or NULL. */
static uint64_t *
given_up(const char *page, const char *link) {
  uint64_t h = hash(page, link);
  int i;

  for(i = 0; i < LOST_KEPT; i++) {
    if(g_lost[i] == h) {
      return &g_lost[i];
    }
  }
  return NULL;
}

static void
remember(const char *page, const char *link) {
  known_t *k = known(page);
  uint64_t *lost = given_up(page, link);

  if(lost) {
    *lost = 0;
  }
  if(!k) {
    k = &g_known[g_known_next++ % JOBS_MAX];
  }
  snprintf(k->page, sizeof(k->page), "%s", page);
  snprintf(k->link, sizeof(k->link), "%s", link);
  k->doubt = 0;
}

static void
give_up(const char *page, const char *link) {
  known_t *k = known(page);

  if(k && !strcmp(k->link, link)) {
    k->page[0] = 0;
  }
  if(!given_up(page, link)) {
    g_lost[g_lost_next++ % LOST_KEPT] = hash(page, link);
  }
}


/* ---- jobs that have their link ------------------------------------------- */

/* What the list shows for such a job. 0 when it was cancelled. */
static int
say_waiting(int id, int rc) {
  return jobs_captcha_say(id, 1, rc == JOBS_LINK_BUSY ?
                          "the link is there; the server with the file is too "
                          "busy, blep keeps asking" :
                          "the link is there; the server with the file does "
                          "not give it, blep keeps asking");
}

/* From here on the user has nothing to do, whatever the server answers. */
static void
wait_for_server(const char *link, int rc) {
  int i;

  if(!say_waiting(g_job.id, rc)) {
    return;
  }
  for(i = 0; i < JOBS_MAX; i++) {
    waiting_t *w = &g_waiting[i];

    if(!w->job.id) {
      w->job = g_job;
      snprintf(w->link, sizeof(w->link), "%s", link);
      w->pause_ms = AGAIN_MS;
      w->lost = 0;
      w->next_ms = now_ms() + AGAIN_MS;
      w->end_ms = now_ms() + BUSY_END_MS;
      platform_notify("%s: the link is there. The server with the file is "
                      "busy, blep keeps asking.", g_job.name);
      return;
    }
  }
  jobs_captcha_fail(g_job.id, "too many packages wait for their server");
}

/* Tries the link of one job. Returns whether the job still waits. */
static int
try_one(waiting_t *w) {
  known_t *k;
  char err[256];
  int rc = jobs_captcha_check(&w->job, w->link, NEXT_TRY_MS, err, sizeof(err));

  if(rc == JOBS_LINK_WORKS) {
    jobs_captcha_go(&w->job, w->link);
    return 0;
  }
  if(rc == JOBS_LINK_REFUSED) {
    jobs_captcha_fail(w->job.id, err);
    return 0;
  }
  w->lost = rc == JOBS_LINK_LOST ? w->lost + 1 : 0;
  if(w->lost >= LOST_TIMES) {
    /* The link is of no use after all: back to the page. */
    platform_log("captcha: job %d: the link is lost: %s", w->job.id, err);
    give_up(w->job.page, w->link);
    jobs_captcha_say(w->job.id, 0, "");
    return 0;
  }
  if(now_ms() >= w->end_ms) {
    if(rc == JOBS_LINK_BUSY) {
      jobs_captcha_fail(w->job.id, "the server with the file stayed too busy; "
                        "send the link again later, the check is passed");
    } else {
      if((k=known(w->job.page))) {
        k->doubt = 1;
      }
      jobs_captcha_fail(w->job.id, "the server with the file did not give it "
                        "for an hour; send the link again later");
    }
    return 0;
  }
  w->pause_ms = w->lost ? AGAIN_MS :
    w->pause_ms * 2 < BUSY_PAUSE_MS ? w->pause_ms * 2 : BUSY_PAUSE_MS;
  w->next_ms = now_ms() + w->pause_ms;
  platform_log("captcha: job %d: %s; again in %d s", w->job.id, err,
               w->pause_ms / 1000);
  return say_waiting(w->job.id, rc);
}

/* Tries one link that is due, no more: the page on the TV must not wait for
   long. Returns how many jobs still wait. */
static int
try_waiting(void) {
  static int last;
  int n, left = 0, tried = 0;

  for(n = 0; n < JOBS_MAX; n++) {
    int i = (last + 1 + n) % JOBS_MAX;
    waiting_t *w = &g_waiting[i];

    if(!w->job.id) {
      continue;
    }
    if(!jobs_captcha_say(w->job.id, 0, NULL)) {          /* cancelled */
      w->job.id = 0;
      continue;
    }
    if(!tried && now_ms() >= w->next_ms) {
      tried = i + 1;
      if(!try_one(w)) {
        w->job.id = 0;
        continue;
      }
    }
    left++;
  }
  if(tried) {
    last = tried - 1;                /* the others come first next time */
  }
  return left;
}


/* ---- jobs that need the user --------------------------------------------- */

enum {
  GOT_NONE,
  GOT_LINK,
  GOT_WAITING,      /* a link whose server does not give the file now */
  GOT_OVER          /* the job was cancelled, or failed */
};

/* Tries what was found and is due, new links first. link gets the one that
   is the job's; *why, with GOT_WAITING, what its check returned. */
static int
try_found(char *link, size_t linksz, int *why) {
  int i, again, got = GOT_NONE;

  for(again = 0; again < 2; again++) {
    for(i = 0; i < g_found_count; i++) {
      candidate_t *c = &g_found[i];
      char err[256], text[160];
      int rc;

      if((c->tries > 0) != again || now_ms() < c->next_ms) {
        continue;
      }
      rc = jobs_captcha_check(&g_job, c->link, got ? NEXT_TRY_MS :
                              FIRST_TRY_MS, err, sizeof(err));
      if(rc == JOBS_LINK_WORKS || (rc == JOBS_LINK_REFUSED && c->sure)) {
        snprintf(link, linksz, "%s", c->link);
        remember(g_job.page, link);
        g_came = !c->tries;
        if(rc == JOBS_LINK_WORKS) {
          return GOT_LINK;
        }
        jobs_captcha_fail(g_job.id, err);
        return GOT_OVER;
      }
      c->tries++;
      c->next_ms = now_ms() + AGAIN_MS * (c->tries < 3 ? c->tries : 3);
      platform_log("captcha: job %d: a link to %s: %s", g_job.id, g_job.file,
                   err);
      if(rc == JOBS_LINK_LOST || rc == JOBS_LINK_REFUSED) {
        if(c->tries >= LOST_TIMES) {
          give_up(g_job.page, c->link);
        }
        if(g_paged && c->sure) {
          snprintf(text, sizeof(text), "the page gave a link, but %s", err);
          jobs_captcha_say(g_job.id, 0, text);
        }
      } else if(!got && !given_up(g_job.page, c->link) &&
                (c->sure || rc == JOBS_LINK_BUSY)) {
        snprintf(link, linksz, "%s", c->link);
        *why = rc;
        g_came = c->tries == 1;
        got = GOT_WAITING;
      }
    }
  }
  if(got) {
    remember(g_job.page, link);
  }
  return got;
}

/* Sleeps for ms, or until the job's page is to be opened again: then it
   returns 1. */
static int
pause_ms(int ms) {
  int again = 0;

  for(; ms > 0 && !again; ms -= 100) {
    usleep(100 * 1000);
    pthread_mutex_lock(&g_lock);
    again = g_again;
    g_again = 0;
    pthread_mutex_unlock(&g_lock);
  }
  return again;
}

static int
open_page(void) {
  char text[96];
  int rc = platform_browser_open(g_job.page);

  if(rc) {
    snprintf(text, sizeof(text), "the console's browser could not be opened "
             "(0x%08X)", (unsigned)rc);
    jobs_captcha_fail(g_job.id, text);
    return -1;
  }
  g_opened_ms = now_ms();
  platform_log("captcha: job %d: opened %s", g_job.id, g_job.page);
  jobs_captcha_say(g_job.id, 0, PASS_IT);
  return 0;
}

/* Closes the page, unless the user did. One that was just opened comes up
   first, unless was_up says that it did. */
static void
close_page(int was_up) {
  platform_browser_t b;
  int rc;

  for(;;) {
    int64_t age = now_ms() - g_opened_ms;

    if(platform_browser_find(&b)) {
      return;
    }
    if(b.pages && (was_up || age >= OPEN_MS)) {
      break;
    }
    if(was_up || age >= CLOSED_MS) {
      return;
    }
    usleep(100 * 1000);
  }
  rc = platform_browser_close();
  platform_log("captcha: page closed (0x%08X)", (unsigned)rc);
}

/* Takes g_job from its page to its link; returns GOT_*. *opened says whether
   a page that blep opened is on the TV. */
static int
get_link(char *link, size_t linksz, int *why, int *opened) {
  int64_t end, page_ms;
  platform_browser_t b;
  int closed = 0, got, n;
  known_t *k;

  pthread_mutex_lock(&g_lock);
  g_page_job = g_job.id;
  g_again = 0;
  pthread_mutex_unlock(&g_lock);
  g_found_count = g_looks = g_paged = g_crowded = 0;
  if((k=known(g_job.page))) {
    keep(k->link, NULL);
    g_found[0].sure = !k->doubt;
  }
  /* The hoster gives one address the same link for a file each time. When
     the browser still has it from before, there is nothing to pass. */
  if(!platform_browser_find(&b) && b.pid) {
    look(&b);
  }
  for(n = 1; !(got=try_found(link, linksz, why)) && known(g_job.page) &&
             n < LOST_TIMES; n++) {
    pause_ms(LOOK_MS);          /* not given up yet: once more */
    g_found[0].next_ms = 0;
    if(!jobs_captcha_say(g_job.id, 0, NULL)) {
      return GOT_OVER;
    }
  }
  if(got) {
    platform_log("captcha: job %d: its link is known", g_job.id);
    return got;
  }
  if(open_page()) {
    return GOT_OVER;
  }
  *opened = g_paged = 1;
  page_ms = now_ms();
  end = page_ms + pass_time();
  for(;;) {
    if(pause_ms(LOOK_MS)) {
      if(open_page()) {
        return GOT_OVER;
      }
      *opened = 1;
      closed = 0;
      page_ms = now_ms();
      end = page_ms + pass_time();
    }
    if(!jobs_captcha_say(g_job.id, 0, NULL)) {
      return GOT_OVER;
    }
    if(platform_browser_find(&b)) {
      memset(&b, 0, sizeof(b));
    }
    if(b.pid) {
      /* Also without a page: the user can close it right after the check. */
      look(&b);
      if((got=try_found(link, linksz, why))) {
        platform_log("captcha: job %d: the link came; looked %d time(s)",
                     g_job.id, g_looks);
        if(g_came) {
          *opened = 1;          /* also when the user opened it again */
        }
        return got;
      }
    }
    if(b.pages) {
      page_ms = now_ms();
      if(closed) {
        closed = 0;
        jobs_captcha_say(g_job.id, 0, PASS_IT);
      }
    } else if(!closed && now_ms() - page_ms >= CLOSED_MS) {
      closed = 1;
      *opened = 0;              /* what comes now is the user's own */
      jobs_captcha_say(g_job.id, 0, "the page was closed: send the link again "
                       "to open it");
    } else if(closed && now_ms() - page_ms >= GONE_MS) {
      /* The next one waits for this one's turn to end. */
      jobs_captcha_fail(g_job.id, "the page was closed before the check was "
                        "passed");
      return GOT_OVER;
    }
    if(now_ms() >= end) {
      jobs_captcha_fail(g_job.id, "the check was not passed within 10 "
                        "minutes");
      return GOT_OVER;
    }
    try_waiting();
  }
}

static void *
captcha_main(void *arg) {
  static char link[CAPTCHA_LINK_MAX];
  int opened = 0, why = 0, got, left;

  for(;;) {
    left = try_waiting();
    if(jobs_captcha_next(0, &g_job)) {
      got = get_link(link, sizeof(link), &why, &opened);
      if(got == GOT_LINK) {
        jobs_captcha_say(g_job.id, 1, "the link is there");
      }
      /* The page of the next job, if there is one, takes this one's place. */
      if(opened && !jobs_captcha_next(g_job.id, NULL)) {
        close_page(got != GOT_OVER && g_came && g_paged);
        opened = 0;
      }
      if(got == GOT_LINK) {
        jobs_captcha_go(&g_job, link);
      } else if(got == GOT_WAITING) {
        wait_for_server(link, why);
      }
      continue;
    }
    g_job.id = 0;
    if(opened) {                /* the next job was cancelled meanwhile */
      close_page(0);
      opened = 0;
    }
    if(left) {
      pause_ms(LOOK_MS);
      continue;
    }
    pthread_mutex_lock(&g_lock);
    while(!g_new) {
      pthread_cond_wait(&g_wake, &g_lock);
    }
    g_new = 0;
    pthread_mutex_unlock(&g_lock);
  }
  return NULL;
}

int
captcha_wake(void) {
  pthread_attr_t attr;
  pthread_t tid;
  int rc = 0;

  pthread_mutex_lock(&g_lock);
  if(!g_running) {
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, THREAD_STACK);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    rc = pthread_create(&tid, &attr, captcha_main, NULL);
    pthread_attr_destroy(&attr);
    g_running = !rc;
  }
  g_new = 1;
  if(g_running) {
    pthread_cond_signal(&g_wake);
  }
  pthread_mutex_unlock(&g_lock);
  return rc ? -1 : 0;
}

void
captcha_again(int id) {
  pthread_mutex_lock(&g_lock);
  if(id == g_page_job) {
    g_again = 1;
  }
  pthread_mutex_unlock(&g_lock);
}
