/* blep - http: a small HTTP/1.1 client over a plain socket or tls.c.

   For calls to a web API and for fetching ranges of a file. It connects
   with a deadline, bounds everything a server sends before the body
   (HTTP_HEAD_MAX), reads bodies with a length, chunked, or ending with the
   connection, and follows redirects only when asked. https:// always goes
   through tls.c, so the certificate is checked; there is no switch to turn
   that off.

   One http_t is used by one thread at a time; http_abort alone may be
   called from another thread.

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#ifndef BLEP_HTTP_H
#define BLEP_HTTP_H

#include <stddef.h>
#include <stdint.h>

#define HTTP_URL_MAX  2048
#define HTTP_HEAD_MAX 16384   /* status line and headers of one answer */

enum {
  HTTP_E_LOCAL = -1,     /* blep's side: no TLS library, no memory */
  HTTP_E_NAME = -2,      /* the host name was not found */
  HTTP_E_CONNECT = -3,
  HTTP_E_TLS = -4,       /* the TLS handshake failed */
  HTTP_E_CERT = -5,      /* the certificate was refused; err holds only the
                            reason, e.g. "expired; the console's date is ..." */
  HTTP_E_TIMEOUT = -6,
  HTTP_E_IO = -7,        /* the connection broke, or http_abort was called */
  HTTP_E_ANSWER = -8,    /* the server's answer is not usable HTTP */
  HTTP_E_URL = -9,       /* not an http:// or https:// address this client
                            can ask for */
};

typedef struct http_answer {
  /* From the answer's head (http_parse_head): */
  int status;
  int64_t length;            /* Content-Length, -1 when not sent */
  int chunked;               /* Transfer-Encoding: chunked */
  int has_range;             /* Content-Range: bytes first-last/... */
  uint64_t first, last;
  int has_total;             /* ... /total (also in "bytes * /total") */
  uint64_t total;
  char etag[128];            /* empty when not sent or too long to keep */
  char last_modified[64];
  char location[HTTP_URL_MAX];   /* as sent; empty when not sent */
  int accept_ranges;         /* Accept-Ranges: bytes */
  int keep_alive;            /* the server will keep the connection open */
  int encoded;               /* a Content-Encoding other than identity */
  /* About the exchange (http_request): */
  int64_t body_length;       /* bytes http_read will deliver, -1 when only
                                the body's end will tell. For a 206 this
                                is the range's size (last - first + 1),
                                also when Content-Length says otherwise */
  char url[HTTP_URL_MAX];    /* the address that answered, after redirects */
  int redirects;             /* how many were followed */
  int reused;                /* sent on a connection that was already open */
  int connect_ms;            /* time of the TCP connect, 0 when reused */
  int rcvbuf;                /* the socket's receive buffer as the system
                                reports it, in bytes */
  char tls[64];              /* version and cipher suite; empty for http:// */
} http_answer_t;

typedef struct http_opts {
  int rcvbuf;         /* SO_RCVBUF to ask for before connecting; 0: default */
  int connect_ms;     /* for the connect and the TLS handshake; 0: 15 s */
  int io_ms;          /* longest wait for the next bytes of a body, and
                         for the whole head of an answer; 0: 60 s */
  int total_ms;       /* for a whole http_request and its body; 0: no limit.
                         http_time_left changes it */
  int max_redirects;  /* GET and HEAD: follow up to this many; 0: none */
  int same_host;      /* follow only those that stay on the first host, at
                         whatever port; others fail with HTTP_E_ANSWER */
  int keep_alive;     /* ask the server to keep the connection open */
} http_opts_t;

typedef struct http http_t;

/* A client; opts may be NULL. No network yet. NULL when out of memory. */
http_t *http_new(const http_opts_t *opts);

/* Sends one request and reads the answer's head into *a. method is "GET",
   "HEAD" or "POST". range is a Range value ("bytes=0-99") or NULL. header
   is one more header line ("Authorization: Bearer ...") or NULL; it is
   sent only to url's own scheme, host and port, and once a redirect has
   led anywhere else it is not sent again, even back to url's host. An
   "Accept: ..." there takes the place of the one that is always sent, which
   allows anything. form is
   a POST body (application/x-www-form-urlencoded) or NULL. An empty range
   or header is the same as NULL.

   A 206 is checked here, so callers need not: with range "bytes=F-L",
   "bytes=F-" or "bytes=-N" the answer's Content-Range must name the bytes
   asked for (a last byte before L only when it is the file's last byte,
   which needs the total), or the request fails with HTTP_E_ANSWER. A 206
   without Content-Range fails too. A 200 to a range request is the
   caller's to judge. The body of a 206 is exactly the range's length,
   whether it comes with a length, chunked, or to the end of the
   connection: more or fewer bytes are an error from http_read.

   An open connection to the same host is used again when the last answer
   was read to its end and the server kept it open (see http_reusable).
   Returns 0, or HTTP_E_* with err set. After 0, read the body with
   http_read. */
int http_request(http_t *h, const char *method, const char *url,
                 const char *range, const char *header, const char *form,
                 http_answer_t *a, char *err, size_t errsz);

/* Opens the connection to url's host now (with TLS for https), so that
   the next http_request to that host only has to send. For callers that
   limit how many connections are being set up at once. 0 or HTTP_E_*. */
int http_connect(http_t *h, const char *url, char *err, size_t errsz);

/* Body bytes (> 0), 0 at its end, or HTTP_E_*; a body that stops before
   its announced end is HTTP_E_IO. Of a 206 exactly the range named in
   Content-Range is delivered; when Content-Length disagrees with it, the
   connection is not used again. */
long http_read(http_t *h, void *buf, size_t n);

/* 1 when the answer was read to its end and the next request to the same
   host will go over the same connection. */
int http_reusable(const http_t *h);

/* Stops whatever h is doing or will do: the other thread's call returns
   HTTP_E_IO within a moment. Safe from any thread until http_close. */
void http_abort(http_t *h);

/* The next request and its body may take ms milliseconds at most. */
void http_time_left(http_t *h, int ms);

void http_close(http_t *h);

/* For tests and the fuzzer: makes fd, a connected stream socket, the open
   connection to url's host (http:// only), as if an earlier request there
   had been answered and the connection kept. h must be new. 0 or -1; on
   0 the socket is h's to close. */
int http_adopt(http_t *h, int fd, const char *url);


/* ---- parsing (http_parse.c; no sockets, fuzzed) ------------------------- */

typedef struct http_url {
  int tls;            /* https */
  char host[256];     /* without brackets, in lower case */
  int ipv6;           /* host was written in brackets */
  int port;
  const char *path;   /* inside the url: path and query, may be empty */
  size_t path_len;    /* without the fragment */
} http_url_t;

/* 0, or -1 when url is not an http(s) address without user info, or holds
   a byte that cannot go into a request line. */
int http_url_split(const char *url, http_url_t *u);

/* A Location value seen from base, as an absolute address. 0 or -1. */
int http_url_resolve(const char *base, const char *location, char *out,
                     size_t outsz);

/* The length of the head at the start of buf, blank line included, or 0
   when the blank line is not there yet. */
size_t http_head_end(const char *buf, size_t len);

/* Reads a whole head (len from http_head_end) into the first part of *a.
   0, or -1 when it is not an HTTP/1.x answer this client understands. */
int http_parse_head(const char *head, size_t len, http_answer_t *a);

typedef struct http_chunked {
  int state;
  uint64_t left;      /* data bytes left in the current chunk */
  unsigned digits;    /* hex digits read of the current size */
  unsigned line;      /* bytes of the current extension or trailer line */
  unsigned trailer;   /* bytes of trailers so far */
} http_chunked_t;

/* Undoes chunked transfer coding. Takes up to *in_len bytes from in and
   writes up to *out_len body bytes to out; on return both hold what was
   used. Returns 0 to be called again with more input or room, 1 when the
   body is complete (bytes after it are left in in), -1 when the input is
   not chunked coding. Start from a zeroed http_chunked_t. */
int http_chunked_step(http_chunked_t *c, const unsigned char *in,
                      size_t *in_len, unsigned char *out, size_t *out_len);

#endif
