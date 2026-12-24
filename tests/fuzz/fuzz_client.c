/* libFuzzer harness for src/http.c (make fuzz): a whole exchange, the
   request and the reading of the answer's body, against a server that
   sends arbitrary bytes.

   The "server" is one end of a socket pair that already holds the fuzz
   input when the request is made; http_adopt hands the other end to the
   client as its open connection. So this runs the real http_request and
   http_read: framing by length, chunked and to the end of the connection,
   the rules for a 206, kept connections and what is left in the buffer.
   The body is read into a buffer of exactly the size asked for, so the
   sanitizer sees any byte written past it.

   The first two bytes of the input choose the request; the rest is what
   the server sends.

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/socket.h>

#include "http.h"
#include "platform.h"
#include "tls.h"

/* What http.c needs besides util.c: no names are looked up (a new
   connection always fails) and there is no TLS. */
int
platform_resolve(const char *host, int port, platform_addr_t *addrs,
                 int max) {
  (void)host; (void)port; (void)addrs; (void)max;
  return -1;
}

int
tls_ready(char *err, size_t errsz) {
  if(err && errsz) {
    err[0] = 0;
  }
  return -1;
}

tls_t *
tls_open(const tls_io_t *io, const char *host, int *why, char *err,
         size_t errsz) {
  (void)io; (void)host; (void)err; (void)errsz;
  *why = TLS_E_LOCAL;
  return NULL;
}

long tls_read(tls_t *t, void *buf, size_t n) { (void)t; (void)buf; (void)n; return TLS_E_IO; }
int tls_write(tls_t *t, const void *buf, size_t n) { (void)t; (void)buf; (void)n; return TLS_E_IO; }
void tls_describe(tls_t *t, char *out, size_t outsz) { (void)t; if(outsz) { out[0] = 0; } }
void tls_close(tls_t *t) { (void)t; }

static const char *const RANGES[] = {
  NULL, "bytes=0-99", "bytes=0-0", "bytes=5-", "bytes=-10", "bytes=10-19",
  "bytes=0-18446744073709551614", "",
};

/* One request and its body. Returns 1 when the connection can be used
   again. */
static int
one(http_t *h, const char *method, const char *range, size_t piece) {
  static http_answer_t a;
  char err[128], *buf;
  uint64_t got = 0;
  long n = 0;

  if(http_request(h, method, "http://fuzz.test/x", range, NULL, NULL, &a, err,
                  sizeof(err))) {
    return 0;
  }
  if(a.body_length < -1 || a.status < 200 || a.status > 999 ||
     (a.status == 206 && range && range[0] && !a.has_range)) {
    abort();
  }
  if(!(buf=malloc(piece))) {
    return 0;
  }
  while((n=http_read(h, buf, piece)) > 0) {
    if((size_t)n > piece) {
      abort();
    }
    got += (uint64_t)n;
    if(a.body_length >= 0 && got > (uint64_t)a.body_length) {
      abort();   /* more than was announced */
    }
  }
  free(buf);
  /* A body that ended properly is as long as was announced, and a 206 as
     long as its range. */
  if(n == 0 && a.body_length >= 0 && got != (uint64_t)a.body_length) {
    abort();
  }
  if(n == 0 && a.status == 206 && a.has_range && strcmp(method, "HEAD") &&
     got != a.last - a.first + 1) {
    abort();
  }
  return n == 0 && http_reusable(h);
}

int
LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  static const http_opts_t opts = {
    .io_ms = 200, .total_ms = 1000, .keep_alive = 1, .max_redirects = 2,
  };
  int sv[2], big = 256 * 1024, tries;
  const char *method, *range;
  size_t piece;
  http_t *h;

  if(size < 2) {
    return 0;
  }
  signal(SIGPIPE, SIG_IGN);
  method = data[0] & 0x80 ? "HEAD" : "GET";
  range = RANGES[data[0] & 7];
  piece = (size_t)data[1] + 1;   /* 1 to 256 bytes a read */
  data += 2;
  size -= 2;

  if(socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) {
    return 0;
  }
  setsockopt(sv[1], SOL_SOCKET, SO_SNDBUF, &big, sizeof(big));
  setsockopt(sv[0], SOL_SOCKET, SO_RCVBUF, &big, sizeof(big));
  /* All the server will ever say is in the socket before the request. */
  if((size && write(sv[1], data, size) != (ssize_t)size) ||
     shutdown(sv[1], SHUT_WR) || !(h=http_new(&opts))) {
    close(sv[0]);
    close(sv[1]);
    return 0;
  }
  if(http_adopt(h, sv[0], "http://fuzz.test/x")) {
    close(sv[0]);
  } else {
    /* Up to three answers from the same bytes, over the kept connection. */
    for(tries = 0; tries < 3 && one(h, method, range, piece); tries++) {
      method = "GET";
    }
  }
  http_close(h);
  close(sv[1]);
  return 0;
}
