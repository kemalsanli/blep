/* blep - clock: keeps the console's clock right with SNTP.

   A jailbroken console's clock drifts: the console sets it through PSN,
   which most users block. A wrong clock breaks the dates of certificates
   and the checks of pages such as Cloudflare's Turnstile. So blep asks NTP
   servers over UDP shortly after it starts and then every 6 hours, takes
   the first valid answer (time.cloudflare.com, then time.google.com, then
   pool.ntp.org) and sets the clock when it is 2 seconds or more off. One
   answer is enough: there is no vote between servers. Measured on
   firmware 4.03: the three servers agreed within 2 ms, and settimeofday()
   set the clock (from +13.26 s to -0.003 s).

   clock.c is the protocol alone: the request, the checks of an answer,
   the offset and the decision, with no sockets and no clock of its own,
   so tests/unit/test_clock.c can drive it. clock_sync.c asks the servers,
   sets the clock (platform_set_time) and keeps the last check for
   GET /api/clock.

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#ifndef BLEP_CLOCK_H
#define BLEP_CLOCK_H

#include <stddef.h>
#include <stdint.h>

#include "util.h"

#define SNTP_PORT       123
#define SNTP_PACKET     48                    /* a packet without extensions */
#define SNTP_TIMEOUT_MS 2000                  /* for each server's answer */
#define SNTP_AGAIN_MS   2000                  /* before the same server is
                                                 asked again: ntpd may drop
                                                 requests closer together */
#define SNTP_SET_MIN_US (2 * 1000000LL)       /* set the clock this far off */
#define SNTP_DELAY_MAX_US 1000000LL           /* a slower round trip is not
                                                 used: half of it could be
                                                 taken for an offset */
#define SNTP_SERVER_MAX_US 1000000LL          /* the most time a server may
                                                 say it held the request */
#define SNTP_FIRST_MS   2000                  /* the first check after the
                                                 start ... */
#define SNTP_EVERY_MS   (6 * 3600 * 1000LL)   /* ... then this often ... */
#define SNTP_RETRY_MS   (10 * 60 * 1000LL)    /* ... or this soon when no
                                                 server answered */


/* ---- the protocol (clock.c) --------------------------------------------- */

/* NTP timestamps are seconds since 1900 in 32.32 fixed point. Unix time
   here is in microseconds. A timestamp whose seconds have the top bit
   clear is read as after 2036 (RFC 4330), so 1968 to 2104 work. */
uint64_t clock_to_ntp(int64_t unix_us);
int64_t clock_from_ntp(uint64_t ntp);

/* A client's request (version 4, mode 3) whose transmit timestamp is
   xmit. A server copies it into its answer's originate timestamp, which
   is how an answer is matched with its request. */
void clock_request(unsigned char out[SNTP_PACKET], uint64_t xmit);

typedef struct clock_answer {
  int stratum;
  int64_t receive_us;    /* t2: the server got the request (Unix time) */
  int64_t transmit_us;   /* t3: the server sent the answer */
} clock_answer_t;

/* Checks a server's answer to the request sent with xmit: 48 bytes, mode
   4 (server), not unsynchronized (leap indicator 3), stratum 1 to 15, the
   originate timestamp is xmit, and a transmit timestamp is there. Returns
   0 with ans filled, or -1 with the reason in why. */
int clock_parse(const unsigned char *buf, size_t len, uint64_t xmit,
                clock_answer_t *ans, char *why, size_t whysz);

/* The standard SNTP arithmetic. t1 is this clock when the request left,
   t4 when the answer came. offset = ((t2 - t1) + (t3 - t4)) / 2 is how
   far the true time is ahead of this clock (negative: this clock is
   fast); delay = (t4 - t1) - (t3 - t2) is the round trip without the
   server's own time. */
void clock_offset(int64_t t1, const clock_answer_t *ans, int64_t t4,
                  int64_t *offset_us, int64_t *delay_us);

/* 1 when a clock offset_us off should be set: SNTP_SET_MIN_US or more
   either way. */
int clock_should_set(int64_t offset_us);

/* How far off a clock was, for people: "13 s fast", "78 min slow",
   "5 h fast", "412 days slow". */
void clock_describe(int64_t offset_us, char *out, size_t outsz);


/* ---- the checks (clock_sync.c) ------------------------------------------ */

/* Starts the thread that checks the clock. Returns -1 when it could not be
   started. The desktop build checks only when BLEP_NTP_SERVERS names
   servers ("host[:port],..."); it never changes the computer's clock. */
int clock_start(void);

/* The last check as JSON members, for GET /api/clock. */
void clock_json(sbuf_t *sb);

#endif
