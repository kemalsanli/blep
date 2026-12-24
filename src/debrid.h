/* blep - debrid: a file hoster's link becomes a direct link through the
   user's debrid account (Real-Debrid), so the console can download it.

   Only links whose host the service lists go to it; every other link
   stays on the user's network. The token is kept in the state directory
   and never leaves blep except towards the service, over a connection
   whose certificate blep checked itself (http.c, tls.c). Every call to
   the service goes that way or is not made: when the certificate is
   refused, or blep's TLS client cannot be used on this console, the call
   fails and says why.

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#ifndef BLEP_DEBRID_H
#define BLEP_DEBRID_H

#include <stddef.h>

#include "util.h"

/* Loads the saved token. */
void debrid_init(void);

/* 1 when a token is set and the service handles the link's host. */
int debrid_handles(const char *url);

/* 1 when a token is set but the service's list of hosts could not be
   fetched yet, so this link (which could be a hoster's) did not go to it.
   why gets the reason of the last failed fetch, or "". */
int debrid_list_missing(const char *url, char *why, size_t whysz);

#define DEBRID_CONNS_MAX 64

/* Asks the service for a direct link to the hoster's file. Returns 0 with
   out and file (the file's name, may be empty) filled, or -1 with err.
   *conns is how many connections at once the service allows for the link
   (its "chunks"), 0 when it did not say. */
int debrid_resolve(const char *url, char *out, size_t outsz, char *file,
                   size_t filesz, int *conns, char *err, size_t errsz);

/* The settings as JSON members for GET /api/debrid; never the token.
   "tls" is "verified", or "unavailable" with "tls_reason" when blep's TLS
   client cannot be used and so the service cannot be asked. */
void debrid_json(sbuf_t *sb);

/* Checks a token with the service and keeps it; an empty token removes
   it. Returns 0, or -1 with err. */
int debrid_set(const char *service, const char *token, char *err,
               size_t errsz);

#endif
