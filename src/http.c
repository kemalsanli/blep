/* blep - http: see http.h.

   The socket is non-blocking for its whole life: every wait is a poll()
   in short slices, which is what gives each step a deadline and lets
   http_abort end it from another thread.

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/types.h>

#include "http.h"
#include "platform.h"
#include "tls.h"
#include "util.h"
#include "version.h"

#define CONNECT_MS   15000
#define IO_MS        60000
#define POLL_MS      200     /* how soon an abort is noticed at the latest */
#define ADDRS_MAX    4
#define INTERIM_MAX  4       /* 1xx answers before the real one */
#define REQUEST_MAX  (HTTP_URL_MAX + 1536)

#ifdef MSG_NOSIGNAL
#define SEND_FLAGS MSG_NOSIGNAL
#else
#define SEND_FLAGS 0
#endif

enum { BODY_NONE, BODY_LENGTH, BODY_CHUNKED, BODY_CLOSE };

struct http {
  http_opts_t opts;
  pthread_mutex_t lock;       /* fd, between its owner and http_abort */
  int fd;                     /* -1: not connected */
  atomic_int aborted;
  tls_t *tls;
  int origin_tls;             /* what the open connection leads to */
  int origin_port;
  char origin_host[256];
  char tls_info[64];
  int rcvbuf;
  int64_t deadline;           /* for the step in progress */
  int64_t total_deadline;     /* 0: none */
  int64_t head_deadline;      /* while a head is read: for all of it */
  /* the answer being read */
  int body;                   /* BODY_* */
  int64_t left;               /* BODY_LENGTH: bytes still to come, >= 0 */
  int64_t range_left;         /* a 206's bytes still to deliver whatever the
                                 framing; -1: not a 206 */
  http_chunked_t chunked;
  int done;                   /* the body was read to its end */
  int broken;                 /* the connection cannot be used again */
  int keep_alive;
  int fresh;                  /* opened by http_connect, not used yet */
  int fresh_connect_ms;       /* what that connect took */
  char buf[HTTP_HEAD_MAX + 1];
  size_t buf_off, buf_len;    /* bytes received and not yet consumed */
};


/* ---- the socket --------------------------------------------------------- */

static void
set_deadline(http_t *h, int ms) {
  h->deadline = now_ms() + ms;
  if(h->total_deadline && h->deadline > h->total_deadline) {
    h->deadline = h->total_deadline;
  }
  if(h->head_deadline && h->deadline > h->head_deadline) {
    h->deadline = h->head_deadline;
  }
}

/* Waits until fd is ready for events. 0, HTTP_E_TIMEOUT or HTTP_E_IO. */
static int
wait_for(http_t *h, short events) {
  for(;;) {
    struct pollfd pfd = { h->fd, events, 0 };
    int64_t left = h->deadline - now_ms();
    int rc;

    if(atomic_load(&h->aborted)) {
      return HTTP_E_IO;
    }
    if(left <= 0) {
      return HTTP_E_TIMEOUT;
    }
    rc = poll(&pfd, 1, left > POLL_MS ? POLL_MS : (int)left);
    if(rc > 0) {
      return 0;   /* ready, or an error the next call on fd will report */
    }
    if(rc < 0 && errno != EINTR && errno != EAGAIN) {
      return HTTP_E_IO;
    }
  }
}

/* Bytes received (> 0), 0 when the peer closed, or HTTP_E_*. */
static long
sock_recv(http_t *h, void *buf, size_t n) {
  for(;;) {
    ssize_t r;
    int rc;

    if(atomic_load(&h->aborted)) {
      return HTTP_E_IO;
    }
    /* Also when bytes keep coming: records that carry no data, or a
       trickle, must not outlast the deadline. */
    if(now_ms() >= h->deadline) {
      return HTTP_E_TIMEOUT;
    }
    r = recv(h->fd, buf, n, 0);
    if(r >= 0) {
      return (long)r;
    }
    if(errno == EINTR) {
      continue;
    }
    if(errno != EAGAIN && errno != EWOULDBLOCK) {
      return HTTP_E_IO;
    }
    if((rc=wait_for(h, POLLIN))) {
      return rc;
    }
  }
}

/* Bytes sent (> 0), or HTTP_E_*. */
static long
sock_send(http_t *h, const void *buf, size_t n) {
  for(;;) {
    ssize_t r;
    int rc;

    if(atomic_load(&h->aborted)) {
      return HTTP_E_IO;
    }
    if(now_ms() >= h->deadline) {
      return HTTP_E_TIMEOUT;
    }
    r = send(h->fd, buf, n, SEND_FLAGS);
    if(r > 0) {
      return (long)r;
    }
    if(r < 0 && errno == EINTR) {
      continue;
    }
    if(r < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
      return HTTP_E_IO;
    }
    if((rc=wait_for(h, POLLOUT))) {
      return rc;
    }
  }
}

static long
tls_io_send(void *ctx, const unsigned char *buf, size_t n) {
  long r = sock_send(ctx, buf, n);

  return r > 0 ? r : r == HTTP_E_TIMEOUT ? TLS_IO_TIMEOUT : TLS_IO_ERROR;
}

static long
tls_io_recv(void *ctx, unsigned char *buf, size_t n) {
  long r = sock_recv(ctx, buf, n);

  return r >= 0 ? r : r == HTTP_E_TIMEOUT ? TLS_IO_TIMEOUT : TLS_IO_ERROR;
}

static int
from_tls(long rc) {
  switch(rc) {
  case TLS_E_LOCAL:   return HTTP_E_LOCAL;
  case TLS_E_CERT:    return HTTP_E_CERT;
  case TLS_E_TIMEOUT: return HTTP_E_TIMEOUT;
  case TLS_E_IO:      return HTTP_E_IO;
  default:            return HTTP_E_TLS;
  }
}

/* Through TLS when the connection has it. Bytes (> 0), 0 at the end of
   the connection, or HTTP_E_*. */
static long
conn_read(http_t *h, void *buf, size_t n) {
  long r;

  set_deadline(h, h->opts.io_ms);
  if(!h->tls) {
    return sock_recv(h, buf, n);
  }
  r = tls_read(h->tls, buf, n);
  return r >= 0 ? r : from_tls(r);
}

static int
conn_write(http_t *h, const void *buf, size_t n) {
  const char *p = buf;

  set_deadline(h, h->opts.io_ms);
  if(h->tls) {
    int rc = tls_write(h->tls, buf, n);

    return rc ? from_tls(rc) : 0;
  }
  while(n) {
    long r = sock_send(h, p, n);

    if(r < 0) {
      return (int)r;
    }
    p += r;
    n -= (size_t)r;
  }
  return 0;
}

static void
conn_close(http_t *h) {
  int fd;

  if(h->tls) {
    set_deadline(h, 1000);   /* the closing message must not hold us up */
    tls_close(h->tls);
    h->tls = NULL;
  }
  pthread_mutex_lock(&h->lock);
  fd = h->fd;
  h->fd = -1;
  pthread_mutex_unlock(&h->lock);
  if(fd >= 0) {
    close(fd);
  }
  h->buf_off = h->buf_len = 0;
  h->body = BODY_NONE;
  h->done = h->broken = 0;
  h->fresh = 0;
}

/* A connected socket for one address, or HTTP_E_*. */
static int
connect_one(http_t *h, const platform_addr_t *addr) {
  int fd, flags, one = 1, err = 0, rc;
  socklen_t len;

  if(atomic_load(&h->aborted)) {
    return HTTP_E_IO;
  }
  if((fd=socket(addr->sa.ss_family, SOCK_STREAM, 0)) < 0) {
    return HTTP_E_CONNECT;
  }
  /* The receive buffer bounds the window offered to the server, and the
     window is fixed at the handshake: it must be set before connect. */
  if(h->opts.rcvbuf > 0) {
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &h->opts.rcvbuf,
               sizeof(h->opts.rcvbuf));
  }
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#ifdef SO_NOSIGPIPE
  setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
  if((flags=fcntl(fd, F_GETFL, 0)) < 0 ||
     fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
    close(fd);
    return HTTP_E_CONNECT;
  }
  /* From here http_abort can reach the socket. An abort that came just
     before must not be lost: it only set the flag. */
  pthread_mutex_lock(&h->lock);
  if(atomic_load(&h->aborted)) {
    pthread_mutex_unlock(&h->lock);
    close(fd);
    return HTTP_E_IO;
  }
  h->fd = fd;
  pthread_mutex_unlock(&h->lock);

  rc = connect(fd, (const struct sockaddr *)&addr->sa, addr->len);
  if(rc && errno != EINPROGRESS && errno != EINTR) {
    rc = HTTP_E_CONNECT;
  } else if(rc && (rc=wait_for(h, POLLOUT)) == 0) {
    len = sizeof(err);
    if(getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) || err) {
      rc = HTTP_E_CONNECT;
    }
  }
  if(rc) {
    pthread_mutex_lock(&h->lock);
    h->fd = -1;
    pthread_mutex_unlock(&h->lock);
    close(fd);
    return rc;
  }
  len = sizeof(h->rcvbuf);
  if(getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &h->rcvbuf, &len)) {
    h->rcvbuf = 0;
  }
  return 0;
}

/* Connects to u's host, with TLS when u asks for it. 0 or HTTP_E_*. */
static int
conn_open(http_t *h, const http_url_t *u, http_answer_t *a, char *err,
          size_t errsz) {
  platform_addr_t addrs[ADDRS_MAX];
  int64_t start;
  int i, n, rc = HTTP_E_CONNECT;

  /* The lookup cannot be interrupted, but what it took counts, and an
     abort or a deadline that passed meanwhile is what gets reported. */
  set_deadline(h, h->opts.connect_ms);
  n = atomic_load(&h->aborted) ? 0 :
      platform_resolve(u->host, u->port, addrs, ADDRS_MAX);
  if(atomic_load(&h->aborted)) {
    snprintf(err, errsz, "stopped");
    return HTTP_E_IO;
  }
  if(now_ms() >= h->deadline) {
    snprintf(err, errsz, "timed out looking up %s", u->host);
    return HTTP_E_TIMEOUT;
  }
  if(n <= 0) {
    snprintf(err, errsz, "cannot find %s", u->host);
    return HTTP_E_NAME;
  }
  start = now_ms();
  for(i = 0; i < n && rc; i++) {
    rc = connect_one(h, &addrs[i]);
    if(rc == HTTP_E_TIMEOUT || atomic_load(&h->aborted)) {
      break;
    }
  }
  if(rc) {
    snprintf(err, errsz, atomic_load(&h->aborted) ? "stopped" :
             rc == HTTP_E_TIMEOUT ? "timed out connecting to %s" :
             "cannot connect to %s", u->host);
    return atomic_load(&h->aborted) ? HTTP_E_IO : rc;
  }
  a->connect_ms = (int)(now_ms() - start);
  h->tls_info[0] = 0;
  if(u->tls) {
    tls_io_t io = { h, tls_io_send, tls_io_recv };
    int why = 0;

    if(!(h->tls=tls_open(&io, u->host, &why, err, errsz))) {
      conn_close(h);
      if(atomic_load(&h->aborted)) {
        snprintf(err, errsz, "stopped");
        return HTTP_E_IO;
      }
      return from_tls(why);
    }
    tls_describe(h->tls, h->tls_info, sizeof(h->tls_info));
  }
  h->origin_tls = u->tls;
  h->origin_port = u->port;
  snprintf(h->origin_host, sizeof(h->origin_host), "%s", u->host);
  return 0;
}


/* ---- one exchange ------------------------------------------------------- */

static int
has_line_break(const char *s) {
  return s && s[strcspn(s, "\r\n")] != 0;
}

/* Writes the request. 0, HTTP_E_* from the connection, or HTTP_E_URL. */
static int
send_request(http_t *h, const char *method, const http_url_t *u,
             const char *range, const char *header, const char *form) {
  char req[REQUEST_MAX];
  sbuf_t sb;
  int default_port = u->port == (u->tls ? 443 : 80);
  int rc;

  sb_init(&sb, req, sizeof(req));
  sb_printf(&sb, "%s %s%.*s HTTP/1.1\r\n", method,
            u->path_len && u->path[0] == '/' ? "" : "/", (int)u->path_len,
            u->path);
  sb_printf(&sb, "Host: %s%s%s", u->ipv6 ? "[" : "", u->host,
            u->ipv6 ? "]" : "");
  if(!default_port) {
    sb_printf(&sb, ":%d", u->port);
  }
  /* identity: a compressed range would not be the bytes asked for. */
  sb_printf(&sb, "\r\nUser-Agent: blep/" BLEP_VERSION "\r\n%s"
            "Accept-Encoding: identity\r\nConnection: %s\r\n",
            header && !strncasecmp(header, "Accept:", 7) ? "" :
            "Accept: */*\r\n",
            h->opts.keep_alive ? "keep-alive" : "close");
  if(range) {
    sb_printf(&sb, "Range: %s\r\n", range);
  }
  if(header) {
    sb_printf(&sb, "%s\r\n", header);
  }
  if(form) {
    sb_printf(&sb, "Content-Type: application/x-www-form-urlencoded\r\n"
              "Content-Length: %zu\r\n", strlen(form));
  } else if(!strcmp(method, "POST")) {
    sb_printf(&sb, "Content-Length: 0\r\n");
  }
  sb_printf(&sb, "\r\n");
  if(sb.full) {
    wipe(req, sizeof(req));
    return HTTP_E_URL;
  }
  if((rc=conn_write(h, req, sb.len)) == 0 && form && form[0]) {
    rc = conn_write(h, form, strlen(form));
  }
  if(header) {
    wipe(req, sizeof(req));   /* it may have carried a token */
  }
  return rc;
}

/* Reads one head into h->buf and parses it. 0 or HTTP_E_*; *got is set
   once any byte of an answer arrived. */
static int
read_head(http_t *h, http_answer_t *a, int *got) {
  size_t end;

  for(;;) {
    long r;

    /* Bytes left from the answer before stay at the front of the buffer. */
    if(h->buf_off) {
      memmove(h->buf, h->buf + h->buf_off, h->buf_len - h->buf_off);
      h->buf_len -= h->buf_off;
      h->buf_off = 0;
    }
    if((end=http_head_end(h->buf, h->buf_len))) {
      break;
    }
    if(h->buf_len >= HTTP_HEAD_MAX) {
      return HTTP_E_ANSWER;
    }
    r = conn_read(h, h->buf + h->buf_len, HTTP_HEAD_MAX - h->buf_len);
    if(r <= 0) {
      return r < 0 ? (int)r : HTTP_E_IO;
    }
    *got = 1;
    h->buf_len += (size_t)r;
  }
  if(http_parse_head(h->buf, end, a)) {
    return HTTP_E_ANSWER;
  }
  h->buf_off = end;
  return 0;
}

static const char *
failure_text(int rc) {
  switch(rc) {
  case HTTP_E_TIMEOUT: return "timed out waiting for the server";
  case HTTP_E_IO:      return "the connection to the server broke";
  case HTTP_E_ANSWER:  return "the server's answer is not valid HTTP";
  case HTTP_E_URL:     return "the address cannot be asked for";
  default:             return "the request failed";
  }
}

static int
same_origin(const http_t *h, const http_url_t *u) {
  return h->origin_tls == u->tls && h->origin_port == u->port &&
         !strcasecmp(h->origin_host, u->host);
}

static int
range_number(const char **p, uint64_t *out) {
  const char *s = *p;
  uint64_t v = 0;

  if(*s < '0' || *s > '9') {
    return -1;
  }
  for(; *s >= '0' && *s <= '9'; s++) {
    unsigned d = (unsigned)(*s - '0');

    if(v > (UINT64_MAX - d) / 10) {
      return -1;
    }
    v = v * 10 + d;
  }
  *p = s;
  *out = v;
  return 0;
}

/* 1 when a 206 answers the Range that was sent: "bytes=F-L", "bytes=F-"
   or "bytes=-N". A range this does not read (several parts) is not
   judged. */
static int
range_answered(const char *range, const http_answer_t *a) {
  const char *p = range;
  uint64_t first, last, count;

  if(strncmp(p, "bytes=", 6)) {
    return 1;
  }
  p += 6;
  if(*p == '-') {   /* the last N bytes: only the total can confirm them */
    p++;
    if(range_number(&p, &count) || *p) {
      return 1;
    }
    return a->has_range && a->has_total && count &&
           a->last == a->total - 1 &&
           a->first == (count >= a->total ? 0 : a->total - count);
  }
  if(range_number(&p, &first) || *p++ != '-') {
    return 1;
  }
  if(!*p) {         /* from first to the end */
    return a->has_range && a->first == first &&
           (!a->has_total || a->last == a->total - 1);
  }
  if(range_number(&p, &last) || *p) {
    return 1;
  }
  return a->has_range && a->first == first &&
         (a->last == last ||
          (a->has_total && a->last == a->total - 1 && a->last < last));
}

/* One request to one address, no redirects. 0 or HTTP_E_*. */
static int
exchange(http_t *h, const char *method, const http_url_t *u,
         const char *range, const char *header, const char *form,
         http_answer_t *a, char *err, size_t errsz) {
  int head_only = !strcmp(method, "HEAD");
  int tries, rc = 0;

  for(tries = 0; tries < 2; tries++) {
    /* A connection http_connect opened for this request is not a kept
       one: its connect time is this request's, and when it breaks nothing
       is connected again here, behind the caller's back. */
    int fresh = h->fd >= 0 && h->fresh;
    int reused = h->fd >= 0 && !fresh, got = 0, interim;

    h->fresh = 0;
    if(!reused && !fresh && (rc=conn_open(h, u, a, err, errsz))) {
      return rc;
    }
    a->reused = reused;
    if(reused) {
      a->connect_ms = 0;
    } else if(fresh) {
      a->connect_ms = h->fresh_connect_ms;
    }
    a->rcvbuf = h->rcvbuf;
    snprintf(a->tls, sizeof(a->tls), "%s", h->tls_info);
    h->body = BODY_NONE;
    h->done = 0;

    rc = send_request(h, method, u, range, header, form);
    /* One deadline for the whole head, interim answers included: with a
       wait per read, a server sending a byte now and then would never be
       given up on. */
    h->head_deadline = now_ms() + h->opts.io_ms;
    for(interim = 0; !rc; interim++) {
      if((rc=read_head(h, a, &got)) || a->status >= 200) {
        break;
      }
      /* 1xx: the real answer follows; a protocol switch was never asked. */
      if(a->status == 101 || interim >= INTERIM_MAX) {
        rc = HTTP_E_ANSWER;
      }
    }
    h->head_deadline = 0;
    if(!rc && a->status == 206 && range && !range_answered(range, a)) {
      conn_close(h);
      snprintf(err, errsz, "the server answered with another range than "
               "the one asked for");
      return HTTP_E_ANSWER;
    }
    if(!rc) {
      break;
    }
    conn_close(h);
    /* A kept connection may have been closed by the server meanwhile:
       when nothing came back, a request that changes nothing is sent once
       more on a new one. */
    if(!(reused && !got && strcmp(method, "POST") && rc == HTTP_E_IO &&
         !atomic_load(&h->aborted))) {
      snprintf(err, errsz, "%s", atomic_load(&h->aborted) ? "stopped" :
               failure_text(rc));
      return atomic_load(&h->aborted) ? HTTP_E_IO : rc;
    }
  }
  if(rc) {
    snprintf(err, errsz, "%s", failure_text(rc));
    return rc;
  }

  h->keep_alive = a->keep_alive && h->opts.keep_alive;
  h->range_left = -1;
  memset(&h->chunked, 0, sizeof(h->chunked));
  if(head_only || a->status == 204 || a->status == 304) {
    h->body = BODY_NONE;
    h->done = 1;
  } else if(a->chunked) {
    h->body = BODY_CHUNKED;
    if(a->length >= 0) {
      h->keep_alive = 0;   /* two framings: not trusted for a second answer */
    }
    if(a->status == 206 && a->has_range) {
      /* (http_parse_head keeps the range's length within int64_t) */
      h->range_left = (int64_t)(a->last - a->first + 1);
    }
  } else if(a->status == 206 && a->has_range) {
    /* The range answered is the body, whatever Content-Length says: a
       Real-Debrid download host was seen to answer bytes=0-0 with the
       whole file's length and to go on sending the file. */
    h->body = BODY_LENGTH;
    h->left = (int64_t)(a->last - a->first + 1);
    if(a->length != h->left) {
      h->keep_alive = 0;   /* what follows on this connection is unknown */
    }
  } else if(a->length >= 0) {
    h->body = BODY_LENGTH;
    h->left = a->length;
    h->done = a->length == 0;
  } else {
    h->body = BODY_CLOSE;
    h->keep_alive = 0;
  }
  if(h->body == BODY_LENGTH && h->left < 0) {   /* cannot be; never trusted */
    conn_close(h);
    snprintf(err, errsz, "%s", failure_text(HTTP_E_ANSWER));
    return HTTP_E_ANSWER;
  }
  a->body_length = h->body == BODY_LENGTH ? h->left :
                   h->body == BODY_NONE ? 0 :
                   h->range_left >= 0 ? h->range_left : -1;
  return 0;
}

http_t *
http_new(const http_opts_t *opts) {
  http_t *h = calloc(1, sizeof(*h));

  if(!h) {
    return NULL;
  }
  if(opts) {
    h->opts = *opts;
  }
  if(h->opts.connect_ms <= 0) {
    h->opts.connect_ms = CONNECT_MS;
  }
  if(h->opts.io_ms <= 0) {
    h->opts.io_ms = IO_MS;
  }
  h->fd = -1;
  atomic_init(&h->aborted, 0);
  pthread_mutex_init(&h->lock, NULL);
  return h;
}

int
http_request(http_t *h, const char *method, const char *url,
             const char *range, const char *header, const char *form,
             http_answer_t *a, char *err, size_t errsz) {
  char current[HTTP_URL_MAX], next[HTTP_URL_MAX];
  int can_follow = !strcmp(method, "GET") || !strcmp(method, "HEAD");
  const char *send_header;
  http_url_t first, u;
  int hops, rc;

  memset(a, 0, sizeof(*a));
  a->length = -1;
  a->body_length = -1;
  if(range && !range[0]) {     /* an empty line would end the head early */
    range = NULL;
  }
  if(header && !header[0]) {
    header = NULL;
  }
  send_header = header;
  if((strcmp(method, "GET") && strcmp(method, "HEAD") &&
      strcmp(method, "POST")) || (form && strcmp(method, "POST")) ||
     has_line_break(range) || has_line_break(header) ||
     strlen(url) >= sizeof(current) || http_url_split(url, &first)) {
    snprintf(err, errsz, "%s", failure_text(HTTP_E_URL));
    return HTTP_E_URL;
  }
  snprintf(current, sizeof(current), "%s", url);
  h->total_deadline = h->opts.total_ms > 0 ? now_ms() + h->opts.total_ms : 0;

  for(hops = 0;; hops++) {
    if(http_url_split(current, &u)) {
      snprintf(err, errsz, "the server redirected to an address that "
               "cannot be asked for");
      return HTTP_E_ANSWER;
    }
    if(u.tls != first.tls || u.port != first.port ||
       strcasecmp(u.host, first.host)) {
      /* Never to another host than the caller named, and not again once
         the chain has left it. */
      send_header = NULL;
    }
    if(u.tls && tls_ready(err, errsz)) {
      return HTTP_E_LOCAL;
    }
    if(h->fd >= 0 && !(http_reusable(h) && same_origin(h, &u))) {
      conn_close(h);
    }
    if((rc=exchange(h, method, &u, range, send_header, form, a, err,
                    errsz))) {
      return rc;
    }
    a->redirects = hops;
    snprintf(a->url, sizeof(a->url), "%s", current);
    if(!(can_follow && h->opts.max_redirects > 0 &&
         (a->status == 301 || a->status == 302 || a->status == 303 ||
          a->status == 307 || a->status == 308))) {
      return 0;
    }
    if(hops >= h->opts.max_redirects) {
      conn_close(h);
      snprintf(err, errsz, "too many redirects");
      return HTTP_E_ANSWER;
    }
    if(!a->location[0] ||
       http_url_resolve(current, a->location, next, sizeof(next))) {
      conn_close(h);
      snprintf(err, errsz, "the server redirected to an address that "
               "cannot be asked for");
      return HTTP_E_ANSWER;
    }
    /* The redirect's own body is not read: the connection is given up. */
    conn_close(h);
    if(h->opts.same_host && !http_url_split(next, &u) &&
       strcasecmp(u.host, first.host)) {
      snprintf(err, errsz, "it leads to another server, %.200s", u.host);
      return HTTP_E_ANSWER;
    }
    snprintf(current, sizeof(current), "%s", next);
  }
}

long
http_read(http_t *h, void *buf, size_t n) {
  size_t have = h->buf_len - h->buf_off;
  long r;

  if(h->fd < 0 || h->broken) {
    return HTTP_E_IO;
  }
  if(h->done || h->body == BODY_NONE || !n) {
    return 0;
  }
  /* Also before bytes that are already here are handed out. */
  if(atomic_load(&h->aborted)) {
    h->broken = 1;
    return HTTP_E_IO;
  }
  if(h->total_deadline && now_ms() >= h->total_deadline) {
    h->broken = 1;
    return HTTP_E_TIMEOUT;
  }
  if(n > 0x40000000) {
    n = 0x40000000;
  }
  switch(h->body) {
  case BODY_LENGTH:
    if(h->left <= 0) {   /* 0 is done above; below it nothing may be read */
      h->broken = 1;
      return HTTP_E_ANSWER;
    }
    if((uint64_t)n > (uint64_t)h->left) {
      n = (size_t)h->left;
    }
    /* fall through */
  case BODY_CLOSE:
    if(have) {
      r = (long)(n < have ? n : have);
      memcpy(buf, h->buf + h->buf_off, (size_t)r);
      h->buf_off += (size_t)r;
    } else if((r=conn_read(h, buf, n)) < 0) {
      h->broken = 1;
      return r;
    } else if(r == 0) {
      if(h->body == BODY_LENGTH) {
        h->broken = 1;
        return HTTP_E_IO;   /* cut off before the announced length */
      }
      h->done = 1;
      return 0;
    }
    if(h->body == BODY_LENGTH && !(h->left -= r)) {
      h->done = 1;
    }
    return r;
  case BODY_CHUNKED:
    for(;;) {
      size_t in = h->buf_len - h->buf_off, out = n;
      unsigned char *to = buf, beyond;
      int rc;

      /* A 206 is as long as its range: no more than that is handed out,
         and once it is, the coding must end without another body byte. */
      if(h->range_left == 0) {
        to = &beyond;
        out = 1;
      } else if(h->range_left > 0 && (uint64_t)out > (uint64_t)h->range_left) {
        out = (size_t)h->range_left;
      }
      if(!in) {
        h->buf_off = h->buf_len = 0;
        if((r=conn_read(h, h->buf, HTTP_HEAD_MAX)) <= 0) {
          h->broken = 1;
          return r < 0 ? r : HTTP_E_IO;
        }
        h->buf_len = in = (size_t)r;
      }
      rc = http_chunked_step(&h->chunked, (unsigned char *)h->buf + h->buf_off,
                             &in, to, &out);
      h->buf_off += in;
      if(rc < 0 || (to == &beyond && out)) {
        h->broken = 1;
        return HTTP_E_ANSWER;   /* not chunked coding, or past the range */
      }
      if(h->range_left > 0) {
        h->range_left -= (int64_t)out;
      }
      if(rc > 0) {
        if(h->range_left > 0) {
          h->broken = 1;
          return HTTP_E_ANSWER;   /* ended before the range was complete */
        }
        h->done = 1;
      }
      if(to == &beyond) {
        if(rc > 0) {
          return 0;
        }
      } else if(out || rc > 0) {
        return (long)out;
      }
    }
  default:
    return 0;
  }
}

int
http_reusable(const http_t *h) {
  return h->fd >= 0 && h->done && h->keep_alive && !h->broken &&
         h->buf_off == h->buf_len && !atomic_load(&h->aborted);
}

void
http_abort(http_t *h) {
  atomic_store(&h->aborted, 1);
  pthread_mutex_lock(&h->lock);
  if(h->fd >= 0) {
    shutdown(h->fd, SHUT_RDWR);   /* wakes a poll at once */
  }
  pthread_mutex_unlock(&h->lock);
}

int
http_adopt(http_t *h, int fd, const char *url) {
  http_url_t u;
  int flags;

  if(h->fd >= 0 || http_url_split(url, &u) || u.tls ||
     (flags=fcntl(fd, F_GETFL, 0)) < 0 ||
     fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
    return -1;
  }
  pthread_mutex_lock(&h->lock);
  h->fd = fd;
  pthread_mutex_unlock(&h->lock);
  h->origin_tls = 0;
  h->origin_port = u.port;
  snprintf(h->origin_host, sizeof(h->origin_host), "%s", u.host);
  h->tls_info[0] = 0;
  h->body = BODY_NONE;
  h->done = h->keep_alive = 1;
  h->broken = 0;
  h->buf_off = h->buf_len = 0;
  return 0;
}

void
http_time_left(http_t *h, int ms) {
  h->opts.total_ms = ms > 0 ? ms : 1;
}

void
http_close(http_t *h) {
  if(!h) {
    return;
  }
  conn_close(h);
  pthread_mutex_destroy(&h->lock);
  free(h);
}


/* ---- connecting ahead of a request (fast.c) ----------------------------- */

int
http_connect(http_t *h, const char *url, char *err, size_t errsz) {
  http_answer_t *a;
  http_url_t u;
  int rc;

  if(strlen(url) >= HTTP_URL_MAX || http_url_split(url, &u)) {
    snprintf(err, errsz, "%s", failure_text(HTTP_E_URL));
    return HTTP_E_URL;
  }
  if(u.tls && tls_ready(err, errsz)) {
    return HTTP_E_LOCAL;
  }
  if(!(a=calloc(1, sizeof(*a)))) {
    snprintf(err, errsz, "out of memory");
    return HTTP_E_LOCAL;
  }
  if(h->fd >= 0) {
    conn_close(h);
  }
  h->total_deadline = 0;
  rc = conn_open(h, &u, a, err, errsz);
  h->fresh = !rc;
  h->fresh_connect_ms = a->connect_ms;
  free(a);
  if(!rc) {
    /* As after an answer read to its end on a kept connection: the next
       request to this host goes over it. */
    h->body = BODY_NONE;
    h->done = 1;
    h->keep_alive = 1;
  }
  return rc;
}
