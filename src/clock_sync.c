/* blep - clock: the checks; see clock.h.

   One thread asks the servers in order and takes the first valid answer.
   When the clock is SNTP_SET_MIN_US or more off, it sets the clock, asks
   the same server again to see that the time took, logs both offsets and
   shows one notification. The last check is kept for GET /api/clock.

   The transmit timestamp of a request is 64 random bits rather than this
   clock's time: a server only copies it back, so it tells nothing about
   the console, and an answer forged by someone who does not see the
   request cannot carry it. The answer's arrival is timed on the monotonic
   clock from the moment the request left, so a jump of the wall clock in
   between does not count.

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <sys/socket.h>

#include "clock.h"
#include "jobs.h"
#include "journal.h"
#include "platform.h"
#include "util.h"

#define SERVERS_MAX 8
#define SERVER_MAX  64    /* "host" or "host:port" */
#define REASON_MAX  128
#define ERROR_MAX   320

static char g_servers[SERVERS_MAX][SERVER_MAX];
static int g_server_count;

/* What a check found. */
typedef struct check {
  int done;
  int64_t at;                 /* Unix seconds, by the clock after it */
  char server[SERVER_MAX];    /* whose answer was used, "" when none */
  int64_t offset_ms;          /* true time minus the clock, before */
  int set;                    /* the clock was set */
  int verified;               /* the server was asked again after it */
  int64_t after_ms;           /* with verified: the offset then */
  char error[ERROR_MAX];      /* why no server answered, why the clock
                                 could not be set, or that it is still
                                 off after it; "" when none of these */
} check_t;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static check_t g_last;


static int64_t
mono_us(void) {
  struct timespec ts;

  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

/* Microseconds as milliseconds, rounded. */
static long long
to_ms(int64_t us) {
  return (long long)((us < 0 ? us - 500 : us + 500) / 1000);
}

/* "host" or "host:port". */
static void
server_split(const char *server, char *host, size_t hostsz, int *port) {
  const char *colon = strrchr(server, ':');

  *port = SNTP_PORT;
  if(colon && colon[1] &&
     strspn(colon + 1, "0123456789") == strlen(colon + 1)) {
    *port = atoi(colon + 1);
    snprintf(host, hostsz, "%.*s", (int)(colon - server), server);
  } else {
    snprintf(host, hostsz, "%s", server);
  }
}

/* Asks one server. Returns 0 with how far the true time is ahead of this
   clock and the round trip, or -1 with the reason in why. */
/* What one answer says. */
typedef struct sample {
  int64_t offset_us;    /* true time minus this clock */
  int64_t delay_us;     /* the round trip */
  int64_t truth_us;     /* the true time ... */
  int64_t mono_us;      /* ... at this moment of the monotonic clock */
} sample_t;

/* Asks one server, at the address in *addr when have_addr, else at the one
   its name gives (left in *addr). Returns 0 with the sample, or -1 with
   the reason in why. */
static int
ask(const char *server, platform_addr_t *addr, int have_addr, sample_t *out,
    char *why, size_t whysz) {
  unsigned char req[SNTP_PACKET], buf[SNTP_PACKET * 2];
  char host[SERVER_MAX];
  clock_answer_t ans;
  int64_t t1, t4 = 0, m1, m4 = 0, deadline;
  uint64_t xmit = 0;
  ssize_t n = -1;
  int fd, port;

  server_split(server, host, sizeof(host), &port);
  if(!have_addr && platform_resolve(host, port, addr, 1) < 1) {
    snprintf(why, whysz, "name not found");
    return -1;
  }
  if((fd=socket(addr->sa.ss_family, SOCK_DGRAM, 0)) < 0) {
    snprintf(why, whysz, "no socket (errno %d)", errno);
    return -1;
  }
  /* Connected, so only the server's own datagrams arrive, and an ICMP
     error ends the wait at once. */
  if(connect(fd, (struct sockaddr *)&addr->sa, addr->len)) {
    snprintf(why, whysz, "cannot reach it (errno %d)", errno);
    close(fd);
    return -1;
  }
  if(platform_random(&xmit, sizeof(xmit)) || !xmit) {
    xmit = clock_to_ntp(platform_time_us());
  }
  clock_request(req, xmit);
  t1 = platform_time_us();
  m1 = mono_us();
  if(send(fd, req, sizeof(req), 0) != (ssize_t)sizeof(req)) {
    snprintf(why, whysz, "cannot send (errno %d)", errno);
    close(fd);
    return -1;
  }
  deadline = now_ms() + SNTP_TIMEOUT_MS;
  for(;;) {
    int64_t left = deadline - now_ms();
    struct pollfd pfd;
    int rc;

    if(left <= 0) {
      snprintf(why, whysz, "no answer in %d s", SNTP_TIMEOUT_MS / 1000);
      break;
    }
    pfd.fd = fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    if((rc=poll(&pfd, 1, (int)left)) < 0 && errno != EINTR) {
      snprintf(why, whysz, "poll failed (errno %d)", errno);
      break;
    }
    if(rc <= 0) {
      continue;
    }
    n = recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
    m4 = mono_us();
    t4 = t1 + (m4 - m1);
    if(n >= 0) {
      break;
    }
    if(errno == ECONNREFUSED) {
      snprintf(why, whysz, "refused (nothing listens on port %d)", port);
      break;
    }
    if(errno != EINTR && errno != EAGAIN) {
      snprintf(why, whysz, "receive failed (errno %d)", errno);
      break;
    }
  }
  close(fd);
  if(n < 0 || clock_parse(buf, (size_t)n, xmit, &ans, why, whysz)) {
    return -1;
  }
  clock_offset(t1, &ans, t4, &out->offset_us, &out->delay_us);
  /* A slow round trip, or an answer read late, says little: half of the
     time could be taken for an offset. */
  if(out->delay_us > SNTP_DELAY_MAX_US || m4 - m1 > SNTP_DELAY_MAX_US) {
    snprintf(why, whysz, "the round trip took %lld ms",
             (long long)((m4 - m1) / 1000));
    return -1;
  }
  /* The true time when the answer arrived: the server's, plus half of the
     round trip. Kept against the monotonic clock, so a change of the wall
     clock meanwhile is not counted twice. */
  out->truth_us = ans.transmit_us + (out->delay_us > 0 ? out->delay_us / 2 : 0);
  out->mono_us = m4;
  return 0;
}

/* Sleeps on the monotonic clock, so setting the wall clock neither
   stretches nor cuts the wait. */
static void
sleep_ms(int64_t ms) {
  int64_t until = now_ms() + ms, left;

  while((left=until - now_ms()) > 0) {
    if(left >= 1000) {
      sleep(left >= 60000 ? 60 : (unsigned)(left / 1000));
    } else {
      usleep((useconds_t)left * 1000);
    }
  }
}

static void
record(check_t *c) {
  c->done = 1;
  c->at = platform_time_us() / 1000000;
  pthread_mutex_lock(&g_lock);
  g_last = *c;
  pthread_mutex_unlock(&g_lock);
}

/* One check: the servers in order, the first valid answer, and the clock
   set when it is far enough off. Returns -1 when no server answered. */
static int
check(void) {
  char why[REASON_MAX], reasons[ERROR_MAX] = "", desc[48];
  sample_t first, again;
  platform_addr_t addr;
  int64_t offset = 0, after = 0;
  const char *server = NULL;
  check_t c;
  int i;

  memset(&c, 0, sizeof(c));
  for(i = 0; i < g_server_count; i++) {
    size_t len = strlen(reasons);

    if(!ask(g_servers[i], &addr, 0, &first, why, sizeof(why))) {
      server = g_servers[i];
      offset = first.offset_us;
      break;
    }
    platform_log("clock: %s: %s", g_servers[i], why);
    snprintf(reasons + len, sizeof(reasons) - len, "%s%s: %s",
             len ? "; " : "", g_servers[i], why);
  }
  if(!server) {
    snprintf(c.error, sizeof(c.error), "no server answered: %s", reasons);
    platform_log("clock: no server answered");
    record(&c);
    return -1;
  }

  snprintf(c.server, sizeof(c.server), "%s", server);
  c.offset_ms = to_ms(offset);
  platform_log("clock: %s: %+lld ms off, round trip %lld ms", server,
               to_ms(offset), to_ms(first.delay_us));
  if(clock_should_set(offset)) {
    if(platform_set_time(first.truth_us + (mono_us() - first.mono_us))) {
      snprintf(c.error, sizeof(c.error),
               "the clock could not be set (errno %d)", errno);
      platform_log("clock: %s", c.error);
      journal("%s", c.error);
    } else {
      c.set = 1;
      sleep_ms(SNTP_AGAIN_MS);
      /* The same address: another machine behind the name could disagree
         for reasons of its own. */
      if(!ask(server, &addr, 1, &again, why, sizeof(why))) {
        after = again.offset_us;
        c.verified = 1;
        c.after_ms = to_ms(after);
        platform_log("clock: set from %s: %+lld ms off before, %+lld ms "
                     "after", server, to_ms(offset), to_ms(after));
      } else {
        platform_log("clock: set from %s: %+lld ms off before; asking "
                     "again failed: %s", server, to_ms(offset), why);
      }
      if(c.verified && clock_should_set(after)) {
        snprintf(c.error, sizeof(c.error),
                 "the clock was set but is still %+lld ms off",
                 (long long)c.after_ms);
        platform_log("clock: %s", c.error);
        journal("%s", c.error);
      } else {
        clock_describe(offset, desc, sizeof(desc));
        journal("the clock was %s and is set: the times above are off by "
                "that", desc);
        platform_notify("blep: clock was %s, set from %s", desc, server);
      }
    }
  }
  record(&c);
  return 0;
}

static void *
clock_main(void *arg) {
  sleep_ms(SNTP_FIRST_MS);
  for(;;) {
    sleep_ms(check() ? SNTP_RETRY_MS : SNTP_EVERY_MS);
  }
  return NULL;    /* never; GCC asks for it */
}

/* The servers to ask, in order. */
static void
load_servers(void) {
#ifdef BLEP_HOST
  /* The desktop build asks only the servers a test names. */
  const char *p = getenv("BLEP_NTP_SERVERS");

  while(p && *p && g_server_count < SERVERS_MAX) {
    size_t n = strcspn(p, ",");

    if(n && n < SERVER_MAX) {
      snprintf(g_servers[g_server_count++], SERVER_MAX, "%.*s", (int)n, p);
    }
    p += n;
    if(*p == ',') {
      p++;
    }
  }
#else
  static const char *const list[] = {
    "time.cloudflare.com", "time.google.com", "pool.ntp.org"
  };
  size_t i;

  for(i = 0; i < sizeof(list) / sizeof(list[0]); i++) {
    snprintf(g_servers[g_server_count++], SERVER_MAX, "%s", list[i]);
  }
#endif
}

int
clock_start(void) {
  pthread_attr_t attr;
  pthread_t tid;
  int rc;

  load_servers();
  if(!g_server_count) {
    platform_log("clock: no servers to ask, so it is not checked");
    return 0;
  }
  /* A thread created without attributes gets 64 KiB on the console. */
  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, THREAD_STACK);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  rc = pthread_create(&tid, &attr, clock_main, NULL);
  pthread_attr_destroy(&attr);
  return rc ? -1 : 0;
}

static void
json_string_or_null(sbuf_t *sb, const char *s) {
  if(!s[0]) {
    sb_printf(sb, "null");
    return;
  }
  sb_printf(sb, "\"");
  sb_json(sb, s);
  sb_printf(sb, "\"");
}

void
clock_json(sbuf_t *sb) {
  check_t c;

  pthread_mutex_lock(&g_lock);
  c = g_last;
  pthread_mutex_unlock(&g_lock);
  if(!c.done) {
    sb_printf(sb, "\"checked\":null,\"server\":null,\"offset_ms\":null,"
              "\"set\":false,\"offset_after_ms\":null,\"error\":null");
    return;
  }
  sb_printf(sb, "\"checked\":%lld,\"server\":", (long long)c.at);
  json_string_or_null(sb, c.server);
  if(c.server[0]) {
    sb_printf(sb, ",\"offset_ms\":%lld", (long long)c.offset_ms);
  } else {
    sb_printf(sb, ",\"offset_ms\":null");
  }
  sb_printf(sb, ",\"set\":%s,\"offset_after_ms\":", c.set ? "true" : "false");
  if(c.verified) {
    sb_printf(sb, "%lld", (long long)c.after_ms);
  } else {
    sb_printf(sb, "null");
  }
  sb_printf(sb, ",\"error\":");
  json_string_or_null(sb, c.error);
}
