/* blep - tls: a TLS 1.2 and 1.3 client that checks certificates.

   mbedTLS (third_party/mbedtls, configured by blep_mbedtls_config.h) over a
   pair of read/write functions, so this file knows nothing about sockets.
   A server is accepted only when its certificate chains to one of the
   roots built into blep (Mozilla's list, third_party/roots), names the
   host that was asked for, and is valid at the current time.

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#ifndef BLEP_TLS_H
#define BLEP_TLS_H

#include <stddef.h>

/* 0 once the library can be used. The first call (main does it before
   blep accepts anything) checks the random source, seeds the generator and
   loads the roots. When that fails, err says why and nothing in blep makes
   a TLS connection: there is no unchecked substitute. A failure of the
   random source is final for this run; running out of memory is tried
   again after a minute. Nothing a server sends has a part in this. */
int tls_ready(char *err, size_t errsz);

/* How a connection moves bytes. Both return the bytes moved (> 0), or
   TLS_IO_TIMEOUT, or TLS_IO_ERROR; recv returns 0 when the peer closed. */
#define TLS_IO_TIMEOUT (-1)
#define TLS_IO_ERROR   (-2)

typedef struct tls_io {
  void *ctx;
  long (*send)(void *ctx, const unsigned char *buf, size_t n);
  long (*recv)(void *ctx, unsigned char *buf, size_t n);
} tls_io_t;

enum {
  TLS_E_LOCAL = -1,      /* blep's side: library not usable, no memory */
  TLS_E_CERT = -2,       /* the certificate was refused */
  TLS_E_TIMEOUT = -3,
  TLS_E_IO = -4,         /* the connection broke */
  TLS_E_PROTOCOL = -5,   /* the handshake failed for another reason */
};

typedef struct tls tls_t;

/* The handshake with host over io, certificate checked. Returns the
   connection, or NULL with *why (one of TLS_E_*) and err set. For
   TLS_E_CERT err holds only the reason, such as "expired; the console's
   date is 2031-03-04". io's functions must stay usable until tls_close. */
tls_t *tls_open(const tls_io_t *io, const char *host, int *why, char *err,
                size_t errsz);

/* Bytes read (> 0); 0 when the server ended the connection properly; or
   TLS_E_*. A connection cut without the closing message is TLS_E_IO, so a
   shortened answer is never taken for a whole one. */
long tls_read(tls_t *t, void *buf, size_t n);

/* Sends all n bytes. Returns 0, or TLS_E_*. */
int tls_write(tls_t *t, const void *buf, size_t n);

/* The protocol version and cipher suite, such as
   "TLSv1.3 TLS1-3-AES-128-GCM-SHA256". */
void tls_describe(tls_t *t, char *out, size_t outsz);

void tls_close(tls_t *t);

#endif
