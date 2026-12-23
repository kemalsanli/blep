/* blep: the list of packages sent to the console.

   A job is created for every link received. The worker hands it to the
   installer, then follows the installer's progress until the console
   stops reporting it.

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#ifndef BLEP_JOBS_H
#define BLEP_JOBS_H

#include <stddef.h>
#include <stdint.h>

#include "captcha.h"
#include "fast.h"
#include "platform.h"
#include "util.h"

#define URL_MAX      2048
#define NAME_MAX_LEN 128
#define JOBS_MAX     32

/* A relay address: http://127.0.0.1:<port>/relay/<base64url link>/... */
#define RELAY_URI_MAX (URL_MAX / 3 * 4 + 128)

/* Stack for every thread blep starts: the console's default is 64 KiB,
   too little for TLS inside libSceHttp. */
#define THREAD_STACK (512 * 1024)

/* Starts the worker thread. port is where the relay is reachable. */
int jobs_start(int port);

/* The port blep listens on. */
int jobs_port(void);

typedef struct add_result {
  int duplicate;      /* the link was already in progress */
  uint64_t size;      /* package size from the check, 0 when unknown */
  int unchecked;      /* the check could not be made, the link was let through */
  /* When the link is refused: */
  const char *code;   /* bad_url, bad_request, unreachable, http_status,
                         not_package, no_space, too_many */
  int http_status;    /* with http_status */
  uint64_t needed;    /* with no_space: bytes needed and bytes free */
  uint64_t free_bytes;
} add_result_t;

typedef struct add_options {
  const char *name;    /* shown on the console; NULL = the file name */
  const char *icon;    /* image URL for the console's Downloads list */
  const char *route;   /* "direct", "relay", or NULL for the default */
  int check;           /* check the link first (see preflight) */
} add_options_t;

/* Adds a job. Returns its id (> 0), or -1 with a reason in err. opt and
   res may be NULL (defaults: no name or icon, default route, checked).
   The check asks the server for the first bytes: it must answer, the file
   must start like a PKG, and it must fit on the console. When the same
   link is still in progress, its job's id is returned. */
int jobs_add(const char *url, const add_options_t *opt, add_result_t *res,
             char *err, size_t errsz);

/* Formats a byte count for people, e.g. "45.2 GB". */
void jobs_format_size(uint64_t bytes, char *out, size_t outsz);

/* 1 when url points back at this blep, which would loop. */
int jobs_link_is_self(const char *url);

/* The relay served bytes [start, start + bytes) of link; total is the
   file size when known. */
void jobs_relay_progress(const char *url, uint64_t start, uint64_t bytes,
                         uint64_t total);

/* What the list of jobs knows of link, for the fast relay: the
   connections the debrid service allows, whether the link may be handed
   back to the installer, and whether a job that is not over has it. All 0
   when no job has the link. */
void jobs_link_hint(const char *url, fast_hint_t *hint);

/* What served the relay's last request for link: FAST_MODE_WINDOW,
   FAST_MODE_PLAIN, or FAST_MODE_NONE (the legacy relay, or the link was
   handed back). */
void jobs_relay_fast(const char *url, int mode);

/* A slot for one request to another server (relay or check), waiting up
   to wait_ms. Returns 0 when taken; give it back afterwards. */
int jobs_fetch_slot_take(int wait_ms);
void jobs_fetch_slot_give(void);

/* ---- for captcha.c: jobs whose link is behind a check -------------------- */

typedef struct jobs_captcha {
  int id;
  char page[URL_MAX];              /* the hoster's page, where the check is */
  char file[CAPTCHA_FILE_MAX];     /* the package there, */
  uint64_t size;                   /* and its size */
  char name[256];                  /* for the user */
} jobs_captcha_t;

/* The oldest job that needs the user, other than the job not_id.
   Returns 0 when there is none. c may be NULL. */
int jobs_captcha_next(int not_id, jobs_captcha_t *c);

/* Which stage the job is in, and what the list shows for it: with has_link
   the user has nothing to do any more (state "waiting", not "captcha").
   Returns 0 when the job was cancelled. message NULL only asks for that. */
int jobs_captcha_say(int id, int has_link, const char *message);

/* Whether link leads to the job's package; err gets the reason if not. */
enum {
  JOBS_LINK_WORKS,
  JOBS_LINK_BUSY,      /* the server that keeps the file is too busy to say
                          (429, 503), also after busy_ms of asking */
  JOBS_LINK_UNSURE,    /* no answer, or an error that says nothing about the
                          link */
  JOBS_LINK_LOST,      /* it is of no use */
  JOBS_LINK_REFUSED    /* it is the job's, but cannot be installed */
};
int jobs_captcha_check(const jobs_captcha_t *c, const char *link, int busy_ms,
                       char *err, size_t errsz);

/* The job goes on with link, or is over. */
void jobs_captcha_go(const jobs_captcha_t *c, const char *link);
void jobs_captcha_fail(int id, const char *message);

/* Ends a job, whatever it is doing. It stays in the list as failed, with
   "cancelled". Returns 0, or -1 with a reason: the console's installer did
   not let go of it, or (*gone set) there is no such job that is not over. */
int jobs_cancel(int id, int *gone, char *err, size_t errsz);

/* Removes finished and failed jobs from the list. */
void jobs_clear_finished(void);

/* Appends the job list as a JSON array. */
void jobs_json(sbuf_t *sb);

/* A copy of the picture of the package with that content id, a PNG; free
   it. NULL when blep has none. */
unsigned char *jobs_cover(const char *id, size_t *len);

/* Appends one job as a JSON object; returns -1 when there is no such job. */
int jobs_json_one(int id, sbuf_t *sb);

#endif
