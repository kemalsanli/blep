/* blep: everything that differs between the console and a desktop build.

   platform_ps5.c talks to the console's installer and HTTP library.
   platform_host.c simulates a console, so the protocol, the relay and the
   web page can be developed and tested on a computer.

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#ifndef BLEP_PLATFORM_H
#define BLEP_PLATFORM_H

#include <stddef.h>
#include <stdint.h>

#include <sys/types.h>
#include <sys/socket.h>

#define CONTENT_ID_MAX 48

void platform_init(void);

/* Kernel log on the console, stderr on a computer. */
void platform_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* An on-screen notification on the console; it is logged as well. */
void platform_notify(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* Hand a package URL to the console's installer, which downloads and
   installs it on its own. icon is an image URL for its Downloads list, or
   "". On success content_id names the package. Returns 0, or the
   installer's error code. */
int platform_install(const char *uri, const char *name, const char *icon,
                     char content_id[CONTENT_ID_MAX]);

typedef struct install_status {
  char system[32];   /* the installer's own status word */
  uint64_t done;     /* bytes downloaded */
  uint64_t total;    /* package size, 0 when not known yet */
  int error;         /* installer error code, 0 when none */
  char error_text[128];
} install_status_t;

/* 0 while the installer reports the package, -1 when it does not
   (finished, cancelled, not seen yet) or when its answer does not look
   valid. */
int platform_install_status(const char *content_id, install_status_t *st);

/* Ends the install of a package and drops what was downloaded of it. 0, or
   the installer's error code. */
int platform_install_cancel(const char *content_id);

/* Where the console keeps its apps, one folder each. */
const char *platform_app_dir(void);

/* Puts the app in the folder title_id there on the home screen. Again for
   one that is on it: nothing changes. 0, or the installer's error code. */
int platform_app_register(const char *title_id);

/* 1 when the title is installed, 0 when not, -1 when the console cannot tell
   now: its installer is busy with a call. Never waits for that. */
int platform_app_exists(const char *title_id);

/* The most free space, in bytes, among the places the console installs
   to; where names it. Returns -1 when none could be read. */
int platform_free_space(uint64_t *free_bytes, uint64_t *total_bytes,
                        char *where, size_t wheresz);

/* Where blep keeps its pid file. */
const char *platform_state_dir(void);

/* The firmware as people write it: "4.03". */
void platform_firmware(char *out, size_t outsz);

/* The start time of a running process, in microseconds, to tell a pid
   from a reused one. Returns -1 when there is no such process. */
int platform_process_start(int pid, int64_t *start_us);

/* Random bytes fit for keys. Returns 0 only when the system's generator
   delivered every one of the len bytes; on -1 the buffer must not be
   used. */
int platform_random(void *buf, size_t len);

/* The console's clock, in microseconds since 1970 (UTC). */
int64_t platform_time_us(void);

/* Sets the console's clock to unix_us (clock_sync.c). Returns 0, or -1
   with errno. The desktop build never changes the computer's clock: it
   keeps the difference, and platform_time_us adds it from then on, so a
   test sees the clock as set. */
int platform_set_time(int64_t unix_us);

/* The browser's processes, for browser.c: 1 when this firmware's browser
   needs the change in third_party/stackfix, and how to reach them. */
struct stackfix_ops;
int platform_browser_needed(void);
const struct stackfix_ops *platform_browser_ops(void);

/* The browser, for captcha.c. */
typedef struct platform_browser {
  int pid;         /* the process that loads for all pages; 0: none */
  int pages;       /* how many processes show a page */
  int64_t ran_us;  /* CPU time pid has used so far: while it does not run,
                      its memory does not change */
} platform_browser_t;

/* Opens the browser on url. Returns 0, or an error code. */
int platform_browser_open(const char *url);

/* Closes the browser's page: the home screen comes up, as with the PS
   button. Returns 0, or an error code. */
int platform_browser_close(void);

int platform_browser_find(platform_browser_t *b);

/* Reads what b->pid keeps in its private memory and calls fn with one piece
   after another until fn returns non-zero. Pieces that follow each other in
   memory overlap by PLATFORM_BROWSER_OVERLAP bytes. Only reads. Returns the
   bytes read, or -1. */
#define PLATFORM_BROWSER_OVERLAP 4096
int64_t platform_browser_memory(const platform_browser_t *b,
                                int (*fn)(const unsigned char *data,
                                          size_t len, void *ctx), void *ctx);

/* Waits for the access to another process that is under way, and lets none
   start after it. Call it right before _exit(): on the console such an
   access changes blep's own credentials for a moment. */
void platform_last_access(void);

typedef struct platform_addr {
  struct sockaddr_storage sa;
  socklen_t len;
} platform_addr_t;

/* Looks up host, a name or an address, for a TCP connection to port.
   Returns how many addresses were written to addrs (1 to max), or -1 when
   the name cannot be found. Blocks for as long as the lookup takes. */
int platform_resolve(const char *host, int port, platform_addr_t *addrs,
                     int max);

/* The console's own HTTP(S) client (libSceHttp): the relay's upstream. It
   does not check who issued a certificate (see platform_ps5.c), so nothing
   secret is ever sent through it. */
typedef struct fetch fetch_t;

typedef struct fetch_head {
  int status;              /* HTTP status (after redirects, unless
                              FETCH_NO_REDIRECT) */
  int64_t length;          /* Content-Length, -1 when not sent */
  char content_range[96];  /* Content-Range value, empty when not sent */
  char last_modified[64];  /* Last-Modified value, empty when not sent */
  int accept_ranges;       /* the server sent Accept-Ranges: bytes */
  int local;               /* on failure: 1 when blep itself could not
                              make the request (no HTTP client), 0 when
                              the server or the network failed */
} fetch_head_t;

#define FETCH_HEAD        1   /* HEAD instead of GET */
#define FETCH_NO_REDIRECT 2   /* report a redirect instead of following it */

/* Opens a request. range is a Range header value or NULL. Returns NULL and
   fills err on failure. Safe to call from several threads. */
fetch_t *platform_fetch_open(const char *url, int flags, const char *range,
                             fetch_head_t *head, char *err, size_t errsz);

/* Bytes read (> 0), 0 at the end of the body, < 0 on error. */
long platform_fetch_read(fetch_t *f, void *buf, size_t n);

void platform_fetch_close(fetch_t *f);

#endif
