/* Tests for src/clock.c: the SNTP request, the checks of an answer, the
   offset and the decision, on answers made up here. No sockets, no clock.

       make build/host/test_clock && build/host/test_clock

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "clock.h"

#define S  1000000LL               /* a second in microseconds */
#define MS 1000LL
#define T0 (1797733918LL * S + 123456)   /* 2026-12-20, a made-up moment */

static int g_failed, g_checks;
static const char *g_case = "";

#define CHECK(cond) \
  do { \
    g_checks++; \
    if(!(cond)) { \
      if(g_failed++ < 40) \
        printf("FAIL %s: %s:%d: %s\n", g_case, __FILE__, __LINE__, #cond); \
    } \
  } while(0)

#define CHECK_EQ(a, b) \
  do { \
    long long a_ = (long long)(a), b_ = (long long)(b); \
    g_checks++; \
    if(a_ != b_) { \
      if(g_failed++ < 40) \
        printf("FAIL %s: %s:%d: %s = %lld, expected %s = %lld\n", g_case, \
               __FILE__, __LINE__, #a, a_, #b, b_); \
    } \
  } while(0)

#define CHECK_STR(a, b) \
  do { \
    g_checks++; \
    if(strcmp((a), (b))) { \
      if(g_failed++ < 40) \
        printf("FAIL %s: %s:%d: %s = \"%s\", expected \"%s\"\n", g_case, \
               __FILE__, __LINE__, #a, (a), (b)); \
    } \
  } while(0)


/* ---- a made-up server --------------------------------------------------- */

static void
put64(unsigned char *p, uint64_t v) {
  int i;

  for(i = 7; i >= 0; i--) {
    p[i] = (unsigned char)v;
    v >>= 8;
  }
}

static uint64_t
get64(const unsigned char *p) {
  uint64_t v = 0;
  int i;

  for(i = 0; i < 8; i++) {
    v = (v << 8) | p[i];
  }
  return v;
}

/* An answer as a server would send it: leap indicator, version 4, mode,
   stratum, and the three timestamps. */
static void
answer(unsigned char out[SNTP_PACKET], int leap, int mode, int stratum,
       uint64_t originate, int64_t receive_us, int64_t transmit_us) {
  memset(out, 0, SNTP_PACKET);
  out[0] = (unsigned char)((leap << 6) | (4 << 3) | mode);
  out[1] = (unsigned char)stratum;
  memcpy(out + 12, "GPS\0", 4);
  put64(out + 24, originate);
  put64(out + 32, clock_to_ntp(receive_us));
  put64(out + 40, clock_to_ntp(transmit_us));
}

#define XMIT 0x0123456789ABCDEFULL


/* ---- tests -------------------------------------------------------------- */

static void
test_timestamps(void) {
  static const int64_t times[] = {
    0, 1, 999999, T0, 4102444800LL * S + 999999,   /* 2100-01-01 */
    2085978495LL * S + 999999, 2085978496LL * S,   /* the 2036 wrap */
    -1, -S - 1
  };
  size_t i;

  g_case = "timestamps";
  CHECK_EQ(clock_to_ntp(0) >> 32, 2208988800LL);
  CHECK_EQ(clock_to_ntp(0) & 0xFFFFFFFFu, 0);
  CHECK_EQ(clock_to_ntp(S / 2) & 0xFFFFFFFFu, 0x80000000u);
  /* NTP's seconds wrap on 2036-02-07 06:28:16; after it they count from
     0 again, and still read as that time. */
  CHECK_EQ(clock_to_ntp(2085978496LL * S), 0);
  CHECK_EQ(clock_from_ntp(0), 2085978496LL * S);
  CHECK_EQ(clock_from_ntp(0xFFFFFFFFULL << 32), 2085978495LL * S);
  for(i = 0; i < sizeof(times) / sizeof(times[0]); i++) {
    CHECK_EQ(clock_from_ntp(clock_to_ntp(times[i])), times[i]);
  }
}

static void
test_request(void) {
  unsigned char req[SNTP_PACKET];
  int i, others = 0;

  g_case = "request";
  memset(req, 0xAA, sizeof(req));
  clock_request(req, XMIT);
  CHECK_EQ(req[0], 0x23);   /* leap 0, version 4, mode 3 (client) */
  CHECK_EQ(get64(req + 40), XMIT);
  for(i = 1; i < 40; i++) {
    others |= req[i];
  }
  CHECK_EQ(others, 0);
}

static void
test_valid_answers(void) {
  unsigned char buf[SNTP_PACKET];
  clock_answer_t ans;
  char why[128];

  g_case = "valid answers";
  answer(buf, 0, 4, 2, XMIT, T0 + 100 * S, T0 + 100 * S + 7);
  CHECK_EQ(clock_parse(buf, sizeof(buf), XMIT, &ans, why, sizeof(why)), 0);
  CHECK_EQ(ans.stratum, 2);
  CHECK_EQ(ans.receive_us, T0 + 100 * S);
  CHECK_EQ(ans.transmit_us, T0 + 100 * S + 7);

  /* A leap second announced (1, 2) is still the time; stratum 1 and 15
     are the ends of the range. */
  answer(buf, 1, 4, 1, XMIT, T0, T0);
  CHECK_EQ(clock_parse(buf, sizeof(buf), XMIT, &ans, why, sizeof(why)), 0);
  answer(buf, 2, 4, 15, XMIT, T0, T0);
  CHECK_EQ(clock_parse(buf, sizeof(buf), XMIT, &ans, why, sizeof(why)), 0);
  CHECK_EQ(ans.stratum, 15);
}

static void
test_invalid_answers(void) {
  unsigned char buf[SNTP_PACKET + 1];
  clock_answer_t ans;
  char why[128];

  g_case = "invalid answers";
  answer(buf, 0, 4, 2, XMIT, T0, T0);
  buf[SNTP_PACKET] = 0;
  CHECK_EQ(clock_parse(buf, SNTP_PACKET - 1, XMIT, &ans, why, sizeof(why)),
           -1);
  CHECK_STR(why, "the answer is 47 bytes, not 48");
  CHECK_EQ(clock_parse(buf, SNTP_PACKET + 1, XMIT, &ans, why, sizeof(why)),
           -1);
  CHECK_EQ(clock_parse(buf, 0, XMIT, &ans, why, sizeof(why)), -1);

  answer(buf, 0, 3, 2, XMIT, T0, T0);   /* a client's packet */
  CHECK_EQ(clock_parse(buf, SNTP_PACKET, XMIT, &ans, why, sizeof(why)), -1);
  CHECK_STR(why, "not a server's answer (mode 3)");
  answer(buf, 0, 5, 2, XMIT, T0, T0);   /* broadcast */
  CHECK_EQ(clock_parse(buf, SNTP_PACKET, XMIT, &ans, why, sizeof(why)), -1);

  answer(buf, 3, 4, 2, XMIT, T0, T0);
  CHECK_EQ(clock_parse(buf, SNTP_PACKET, XMIT, &ans, why, sizeof(why)), -1);
  CHECK_STR(why, "the server is not synchronized");

  answer(buf, 0, 4, 0, XMIT, T0, T0);
  memcpy(buf + 12, "RATE", 4);
  CHECK_EQ(clock_parse(buf, SNTP_PACKET, XMIT, &ans, why, sizeof(why)), -1);
  CHECK_STR(why, "the server refused (RATE)");
  memcpy(buf + 12, "\x01\"\x7F" "A", 4);   /* not printable: not copied */
  CHECK_EQ(clock_parse(buf, SNTP_PACKET, XMIT, &ans, why, sizeof(why)), -1);
  CHECK_STR(why, "the server refused (?\"?A)");

  answer(buf, 0, 4, 16, XMIT, T0, T0);
  CHECK_EQ(clock_parse(buf, SNTP_PACKET, XMIT, &ans, why, sizeof(why)), -1);
  CHECK_STR(why, "stratum 16, not 1 to 15");

  answer(buf, 0, 4, 2, XMIT ^ 1, T0, T0);
  CHECK_EQ(clock_parse(buf, SNTP_PACKET, XMIT, &ans, why, sizeof(why)), -1);
  CHECK_STR(why, "not an answer to this request");

  answer(buf, 0, 4, 2, XMIT, T0, T0);
  memset(buf + 40, 0, 8);
  CHECK_EQ(clock_parse(buf, SNTP_PACKET, XMIT, &ans, why, sizeof(why)), -1);
  CHECK_STR(why, "the answer has no time");

  /* No receive time: read as 2036, it would set the clock years ahead. */
  answer(buf, 0, 4, 2, XMIT, T0, T0);
  memset(buf + 32, 0, 8);
  CHECK_EQ(clock_parse(buf, SNTP_PACKET, XMIT, &ans, why, sizeof(why)), -1);
  CHECK_STR(why, "the answer has no time");

  /* Sent before it was received, or held for more than a second. */
  answer(buf, 0, 4, 2, XMIT, T0 + 1 * MS, T0);
  CHECK_EQ(clock_parse(buf, SNTP_PACKET, XMIT, &ans, why, sizeof(why)), -1);
  CHECK_STR(why, "the server's two times do not fit together");
  answer(buf, 0, 4, 2, XMIT, T0, T0 + SNTP_SERVER_MAX_US + 1 * MS);
  CHECK_EQ(clock_parse(buf, SNTP_PACKET, XMIT, &ans, why, sizeof(why)), -1);
  CHECK_STR(why, "the server's two times do not fit together");
  answer(buf, 0, 4, 2, XMIT, T0, T0 + SNTP_SERVER_MAX_US - 1 * MS);
  CHECK_EQ(clock_parse(buf, SNTP_PACKET, XMIT, &ans, why, sizeof(why)), 0);
}

static void
test_offset(void) {
  clock_answer_t ans;
  int64_t offset, delay;

  g_case = "offset";
  /* The true time is 100 s ahead; 10 ms there, 1 ms at the server, 10 ms
     back. */
  ans.receive_us = T0 + 100 * S + 10 * MS;
  ans.transmit_us = ans.receive_us + 1 * MS;
  clock_offset(T0, &ans, T0 + 21 * MS, &offset, &delay);
  CHECK_EQ(offset, 100 * S);
  CHECK_EQ(delay, 20 * MS);

  /* The console's clock 78 minutes fast, a slower way back. */
  ans.receive_us = T0 - 4680 * S + 5 * MS;
  ans.transmit_us = ans.receive_us;
  clock_offset(T0, &ans, T0 + 25 * MS, &offset, &delay);
  CHECK_EQ(offset, -4680 * S - 7500);
  CHECK_EQ(delay, 25 * MS);
}

static void
test_should_set(void) {
  g_case = "should set";
  CHECK_EQ(clock_should_set(0), 0);
  CHECK_EQ(clock_should_set(2 * S - 1), 0);
  CHECK_EQ(clock_should_set(-2 * S + 1), 0);
  CHECK_EQ(clock_should_set(2 * S), 1);
  CHECK_EQ(clock_should_set(-2 * S), 1);
  CHECK_EQ(clock_should_set(INT64_MAX), 1);
  CHECK_EQ(clock_should_set(INT64_MIN), 1);
}

static void
test_describe(void) {
  char out[48];

  g_case = "describe";
  clock_describe(13260 * MS, out, sizeof(out));
  CHECK_STR(out, "13 s slow");
  clock_describe(-2 * S, out, sizeof(out));
  CHECK_STR(out, "2 s fast");
  clock_describe(100 * S, out, sizeof(out));
  CHECK_STR(out, "100 s slow");
  clock_describe(119 * S + 400 * MS, out, sizeof(out));
  CHECK_STR(out, "119 s slow");
  clock_describe(119 * S + 600 * MS, out, sizeof(out));
  CHECK_STR(out, "2 min slow");
  clock_describe(-4680 * S, out, sizeof(out));
  CHECK_STR(out, "78 min fast");
  clock_describe(-5 * 3600 * S, out, sizeof(out));
  CHECK_STR(out, "5 h fast");
  clock_describe(412 * 86400 * S, out, sizeof(out));
  CHECK_STR(out, "412 days slow");
  clock_describe(INT64_MIN, out, sizeof(out));
  CHECK(strstr(out, "days fast") != NULL);
}

/* A whole exchange as clock_sync.c runs it, against a server 78 minutes
   behind the console's clock. */
static void
test_exchange(void) {
  unsigned char req[SNTP_PACKET], buf[SNTP_PACKET];
  int64_t t1 = T0, t4 = T0 + 30 * MS, offset, delay;
  int64_t truth = T0 - 4680 * S;   /* at t1 */
  clock_answer_t ans;
  char why[128], desc[48];

  g_case = "exchange";
  clock_request(req, XMIT);
  answer(buf, 0, 4, 3, get64(req + 40), truth + 15 * MS, truth + 15 * MS);
  CHECK_EQ(clock_parse(buf, sizeof(buf), XMIT, &ans, why, sizeof(why)), 0);
  clock_offset(t1, &ans, t4, &offset, &delay);
  CHECK_EQ(offset, -4680 * S);
  CHECK_EQ(delay, 30 * MS);
  CHECK_EQ(clock_should_set(offset), 1);
  clock_describe(offset, desc, sizeof(desc));
  CHECK_STR(desc, "78 min fast");
}

int
main(void) {
  test_timestamps();
  test_request();
  test_valid_answers();
  test_invalid_answers();
  test_offset();
  test_should_set();
  test_describe();
  test_exchange();
  printf("test_clock: %d checks, %d failed\n", g_checks, g_failed);
  return g_failed ? 1 : 0;
}
