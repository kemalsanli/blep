/* blep - journal: a short record of what happened, for when something went
   wrong.

   The kernel's log is gone after a crash of the console. This is a small
   file next to blep's settings: starts and ends, each download with how it
   ended, and errors. Nothing is written while everything goes its way: a
   download takes two lines. It never holds a whole link, since links can
   carry keys.

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#ifndef BLEP_JOURNAL_H
#define BLEP_JOURNAL_H

#include <stddef.h>

#define JOURNAL_MAX (64 * 1024)      /* the file never gets larger */

/* Says that this blep started, and first, when the one before did not say
   that it ended, that. From here on a crash of blep itself is noted too. */
void journal_start(void);

/* Adds a line. The same line again and again becomes one with a count. It
   waits in memory for journal_flush, so this never waits for the disk. */
void journal(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* Writes what waits. For the thread that hands links to the installer: a line
   about an install is in the file before the install begins. */
void journal_flush(void);

/* The last line: why blep ends. */
void journal_end(const char *why);

/* The whole text, for GET /api/log. Returns 0 with it in *text (free it). */
int journal_read(char **text, size_t *len);

#endif
