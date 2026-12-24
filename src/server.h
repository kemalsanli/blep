/* blep: the listening port.

   One TCP port serves both protocols. A connection whose first byte is 'h'
   carries plain links, one per line (echo URL | nc ps5 2537); anything
   else is HTTP: the web page, the JSON API and the relay.
   docs/API.md describes both.

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#ifndef BLEP_SERVER_H
#define BLEP_SERVER_H

/* Serves one accepted connection on a new thread; closes fd when done. */
void server_handle(int fd);

#endif
