/* blep - captcha: a file hoster that gives its link only to a person who
   passed a check (VikingFile).

   blep does not solve or go around the check. It opens the hoster's page in
   the console's own browser, where the user passes it. The page then gets
   the link to the file from the hoster, and that answer stands in the
   memory of the process that loads for all of the browser's pages: blep
   reads it there, checks that it leads to the package that was sent, closes
   the page and lets the console install it. blep only reads; nothing in the
   browser or on the page is changed.

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#ifndef BLEP_CAPTCHA_H
#define BLEP_CAPTCHA_H

#include <stddef.h>
#include <stdint.h>

#define CAPTCHA_LINK_MAX 2048
#define CAPTCHA_FILE_MAX 256

/* 1 when url is a file's page at a hoster blep knows; page gets its address
   in one form, whichever of the hoster's names was used. */
int captcha_handles(const char *url, char *page, size_t pagesz);

/* Asks the hoster for the file's name and size. Returns 0, or -1 with err,
   and *code and *status as in add_result_t (jobs.h). */
int captcha_look_up(const char *page, char *file, size_t filesz,
                    uint64_t *size, const char **code, int *status,
                    char *err, size_t errsz);

/* There is a new job in the state "captcha". Returns 0, or -1 when the
   thread for it could not be started. */
int captcha_wake(void);

/* The job's link was sent again: its page is opened again. */
void captcha_again(int id);

/* ---- captcha_scan.c ------------------------------------------------------ */

typedef void captcha_found_t(const char *link, void *ctx);

/* Calls fn for every link <origin>/d/<id>/<file> in b, as plain text or in
   JSON. origins ends with NULL; file is the decoded name. A link that is cut
   off at the end of b is not reported. Returns how many there were. */
int captcha_scan(const unsigned char *b, size_t len,
                 const char *const *origins, const char *file,
                 captcha_found_t *fn, void *ctx);

#endif
