/* blep - browser: keeps the console's browser usable on sites that check it.

   The browser of firmware 5.50 and earlier has a JavaScript engine from
   2020, which writes the lines of Error.stack in a way that WebKit changed
   in February 2021. Pages that read them as every later WebKit writes them
   can refuse the browser. While this is on, blep puts that one change into
   the browser's memory: two bytes in each of its web processes, as they
   start. Nothing on the console's disk changes, and switching it off puts
   the two bytes back. It is off until someone switches it on, and stays as
   it was set when blep starts again.

   The change itself is third_party/stackfix; browser.c runs it in a thread
   and keeps the setting.

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#ifndef BLEP_BROWSER_H
#define BLEP_BROWSER_H

#include <stddef.h>

#include "util.h"

/* Loads the saved setting and starts the thread when it is on. */
void browser_init(void);

/* Switches it on or off, saves that, and adds the same JSON members as
   browser_json() to sb, as they are for this change (another one can follow
   at once). Returns 0, or -1 with the reason in err. */
int browser_set(int on, sbuf_t *sb, char *err, size_t errsz);

/* The setting and what was done, as JSON members, for GET /api/browser. */
void browser_json(sbuf_t *sb);

#endif
