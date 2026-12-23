/* blep - clock: the SNTP protocol; see clock.h.

   Nothing here touches a socket or reads a clock: every time is given by
   the caller, so the unit test (tests/unit/test_clock.c) can feed it any
   answer at any time.

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#include <stdio.h>
#include <string.h>

#include "clock.h"

#define NTP_UNIX_DELTA 2208988800LL   /* seconds from 1900 to 1970 */
#define US             1000000LL


/* ---- timestamps --------------------------------------------------------- */

uint64_t
clock_to_ntp(int64_t unix_us) {
  int64_t s = unix_us / US, us = unix_us % US;

  if(us < 0) {   /* before 1970: round the seconds down */
    s--;
    us += US;
  }
  /* The seconds wrap in 2036; clock_from_ntp reads them back. */
  return ((uint64_t)(uint32_t)(s + NTP_UNIX_DELTA) << 32) |
    (((uint64_t)us << 32) / US);
}

int64_t
clock_from_ntp(uint64_t ntp) {
  int64_t s = (int64_t)(ntp >> 32);
  uint64_t frac = ntp & 0xFFFFFFFFu;

  if(s < 0x80000000LL) {   /* the next era, from 2036 */
    s += 0x100000000LL;
  }
  return (s - NTP_UNIX_DELTA) * US + (int64_t)((frac * US + (1u << 31)) >> 32);
}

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


/* ---- the exchange ------------------------------------------------------- */

/* Where the fields are in a packet. */
#define F_FLAGS     0    /* leap indicator (2 bits), version (3), mode (3) */
#define F_STRATUM   1
#define F_REFID     12   /* with stratum 0: the server's reason, in ASCII */
#define F_ORIGINATE 24
#define F_RECEIVE   32
#define F_TRANSMIT  40

void
clock_request(unsigned char out[SNTP_PACKET], uint64_t xmit) {
  memset(out, 0, SNTP_PACKET);
  out[F_FLAGS] = (4 << 3) | 3;   /* no leap warning, version 4, client */
  put64(out + F_TRANSMIT, xmit);
}

int
clock_parse(const unsigned char *buf, size_t len, uint64_t xmit,
            clock_answer_t *ans, char *why, size_t whysz) {
  int leap, mode, stratum;

  memset(ans, 0, sizeof(*ans));
  if(len != SNTP_PACKET) {
    snprintf(why, whysz, "the answer is %zu bytes, not %d", len,
             SNTP_PACKET);
    return -1;
  }
  leap = buf[F_FLAGS] >> 6;
  mode = buf[F_FLAGS] & 7;
  stratum = buf[F_STRATUM];
  if(mode != 4) {
    snprintf(why, whysz, "not a server's answer (mode %d)", mode);
    return -1;
  }
  if(leap == 3) {
    snprintf(why, whysz, "the server is not synchronized");
    return -1;
  }
  if(stratum == 0) {
    char code[5];
    int i;

    /* A "kiss-o'-death": the server will not answer, e.g. RATE. */
    for(i = 0; i < 4; i++) {
      unsigned char c = buf[F_REFID + i];

      code[i] = c >= 0x20 && c < 0x7F ? (char)c : '?';
    }
    code[4] = 0;
    snprintf(why, whysz, "the server refused (%s)", code);
    return -1;
  }
  if(stratum > 15) {
    snprintf(why, whysz, "stratum %d, not 1 to 15", stratum);
    return -1;
  }
  if(get64(buf + F_ORIGINATE) != xmit) {
    snprintf(why, whysz, "not an answer to this request");
    return -1;
  }
  if(!get64(buf + F_TRANSMIT) || !get64(buf + F_RECEIVE)) {
    snprintf(why, whysz, "the answer has no time");
    return -1;
  }
  ans->stratum = stratum;
  ans->receive_us = clock_from_ntp(get64(buf + F_RECEIVE));
  ans->transmit_us = clock_from_ntp(get64(buf + F_TRANSMIT));
  /* The server answers after it got the request, and quickly. */
  if(ans->transmit_us < ans->receive_us ||
     ans->transmit_us - ans->receive_us > SNTP_SERVER_MAX_US) {
    snprintf(why, whysz, "the server's two times do not fit together");
    return -1;
  }
  return 0;
}

void
clock_offset(int64_t t1, const clock_answer_t *ans, int64_t t4,
             int64_t *offset_us, int64_t *delay_us) {
  int64_t t2 = ans->receive_us, t3 = ans->transmit_us;

  *offset_us = ((t2 - t1) + (t3 - t4)) / 2;
  *delay_us = (t4 - t1) - (t3 - t2);
}


/* ---- the decision ------------------------------------------------------- */

int
clock_should_set(int64_t offset_us) {
  return offset_us >= SNTP_SET_MIN_US || offset_us <= -SNTP_SET_MIN_US;
}

void
clock_describe(int64_t offset_us, char *out, size_t outsz) {
  const char *way = offset_us < 0 ? "fast" : "slow";
  uint64_t us = offset_us < 0 ? 0 - (uint64_t)offset_us : (uint64_t)offset_us;
  unsigned long long s = (us + US / 2) / US;

  if(s < 120) {
    snprintf(out, outsz, "%llu s %s", s, way);
  } else if(s < 120 * 60) {
    snprintf(out, outsz, "%llu min %s", (s + 30) / 60, way);
  } else if(s < 48 * 3600) {
    snprintf(out, outsz, "%llu h %s", (s + 1800) / 3600, way);
  } else {
    snprintf(out, outsz, "%llu days %s", (s + 43200) / 86400, way);
  }
}
