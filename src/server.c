/* blep: the listening port: plain links, the web page, the API and the
   relay.

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/time.h>

#include "clock.h"
#include "browser.h"
#include "debrid.h"
#include "fast.h"
#include "jobs.h"
#include "journal.h"
#include "http.h"
#include "library.h"
#include "platform.h"
#include "server.h"
#include "tile.h"
#include "title.h"
#include "tls.h"
#include "util.h"
#include "version.h"
#include "ui_html.h"
#include "openapi_json.h"
#include "blep_js.h"
#include "blep_svg.h"
#include "library_html.h"


#define HEADER_MAX      8192
#define BODY_MAX        65536
#define TARGET_MAX      (RELAY_URI_MAX + 64)
#define CONNS_LAN_MAX   24     /* other devices */
#define CONNS_MAX       40     /* in all: the rest is kept for the console */
#define LINKS_MAX       16     /* links in one request */
#define RAW_LINKS_MAX   64     /* links in one plain connection */
#define HEAD_LAN_MS     10000  /* a LAN client has this long for a request */
#define HEAD_LOCAL_MS   65000  /* the console's downloader idles longer */
#define RAW_IDLE_MS     300
#define RAW_TAIL_MS     2000   /* a line without newline: wait this long */
#define RELAY_BUF       (256 * 1024)
#define RELAY_WAIT_MS   30000  /* wait this long for an upstream slot */
#define RELAY_BUSY_MS   12000  /* a server that answers "busy" (429, 503) is
                                  asked again for so long */
#define RELAY_BUSY_PAUSE_MS 400

static pthread_mutex_t g_conns_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_conns;
static int g_conns_lan;


typedef struct request {
  char method[16];
  char target[TARGET_MAX];
  int keep_alive;
  long content_length;
  char range[128];
  char quit_token[16];
  int wants_image;   /* an <img> asked: Accept starts with image/ */
  int wants_page;    /* a browser opened it: Accept starts with text/html */
  int expect_continue;
  char *body;
  size_t body_len;
  int local;      /* the peer is this console */
  int own;        /* blep itself: a link led back here */
  int foreign;    /* a page of another site asked for it (see own_page) */
  int no_cors;    /* the answer is not for pages of other sites */
  int keep;       /* the browser may keep the answer for a day */
} request_t;


/* ---- output ------------------------------------------------------------- */

static int
send_all(int fd, const void *data, size_t len) {
  const char *p = data;

  while(len) {
    ssize_t n = send(fd, p, len, 0);

    if(n < 0 && errno == EINTR) {
      continue;
    }
    if(n <= 0) {
      return -1;
    }
    p += n;
    len -= (size_t)n;
  }
  return 0;
}

static const char *
reason(int status) {
  switch(status) {
  case 200: return "OK";
  case 204: return "No Content";
  case 206: return "Partial Content";
  case 302: return "Found";
  case 303: return "See Other";
  case 400: return "Bad Request";
  case 403: return "Forbidden";
  case 404: return "Not Found";
  case 405: return "Method Not Allowed";
  case 408: return "Request Timeout";
  case 413: return "Payload Too Large";
  case 414: return "URI Too Long";
  case 416: return "Range Not Satisfiable";
  case 431: return "Request Header Fields Too Large";
  case 500: return "Internal Server Error";
  case 502: return "Bad Gateway";
  case 503: return "Service Unavailable";
  }
  return status < 400 ? "OK" : "Error";
}

static int
respond(int fd, const request_t *req, int status, const char *type,
        const char *body, size_t len) {
  char head[512];
  int n;

  n = snprintf(head, sizeof(head),
               "HTTP/1.1 %d %s\r\n"
               "Content-Type: %s\r\n"
               "Content-Length: %zu\r\n"
               "Cache-Control: %s\r\n"
               "%s"
               "Connection: %s\r\n"
               "\r\n",
               status, reason(status), type, len,
               req && req->keep && status == 200 ? "private, max-age=86400" :
               "no-store",
               req && req->no_cors ? "X-Content-Type-Options: nosniff\r\n" :
               "Access-Control-Allow-Origin: *\r\n",
               req && req->keep_alive ? "keep-alive" : "close");
  if(send_all(fd, head, (size_t)n)) {
    return -1;
  }
  if(req && !strcmp(req->method, "HEAD")) {
    return 0;
  }
  return len ? send_all(fd, body, len) : 0;
}

/* The web page: never inside another site's frame (no clickjacking of
   the Install button). */
static int
respond_page(int fd, const request_t *req, const unsigned char *html,
             size_t size) {
  char head[512];
  int n;

  n = snprintf(head, sizeof(head),
               "HTTP/1.1 200 OK\r\n"
               "Content-Type: text/html; charset=utf-8\r\n"
               "Content-Length: %zu\r\n"
               "Cache-Control: no-store\r\n"
               "Content-Security-Policy: frame-ancestors 'none'\r\n"
               "X-Frame-Options: DENY\r\n"
               "Referrer-Policy: no-referrer\r\n"
               "Connection: %s\r\n"
               "\r\n",
               size, req->keep_alive ? "keep-alive" : "close");
  if(send_all(fd, head, (size_t)n)) {
    return -1;
  }
  if(!strcmp(req->method, "HEAD")) {
    return 0;
  }
  return send_all(fd, html, size);
}

/* 303 to a path of this server (the target has no CR or LF: the parser
   stops at them). */
static int
respond_redirect(int fd, const request_t *req, const char *location) {
  char head[TARGET_MAX + 384];
  int n;

  n = snprintf(head, sizeof(head),
               "HTTP/1.1 303 See Other\r\n"
               "Location: %s\r\n"
               "Content-Length: 0\r\n"
               "Cache-Control: no-store\r\n"
               "Access-Control-Allow-Origin: *\r\n"
               "Connection: %s\r\n"
               "\r\n",
               location, req->keep_alive ? "keep-alive" : "close");
  if(n < 0 || (size_t)n >= sizeof(head)) {
    return -1;
  }
  return send_all(fd, head, (size_t)n);
}

static int
respond_json(int fd, const request_t *req, int status, const char *json) {
  return respond(fd, req, status, "application/json", json, strlen(json));
}

/* {"ok":false,"error":msg,"code":code,<extra>}; code and extra may be
   NULL. extra is ready JSON members, e.g. "\"status\":404". */
static int
respond_refusal(int fd, const request_t *req, int status, const char *msg,
                const char *code, const char *extra) {
  char json[768];
  sbuf_t sb;

  sb_init(&sb, json, sizeof(json));
  sb_printf(&sb, "{\"ok\":false,\"error\":\"");
  sb_json(&sb, msg);
  sb_printf(&sb, "\"");
  if(code) {
    sb_printf(&sb, ",\"code\":\"%s\"", code);
  }
  if(extra && extra[0]) {
    sb_printf(&sb, ",%s", extra);
  }
  sb_printf(&sb, "}");
  return respond_json(fd, req, status, json);
}

static int
respond_error(int fd, const request_t *req, int status, const char *msg) {
  return respond_refusal(fd, req, status, msg, NULL, NULL);
}

/* GET /cover/<content id>.png: a package's own picture, for the console's
   Downloads list and for pages. */
static void
respond_cover(int fd, request_t *req, const char *file) {
  char id[TITLE_ID_MAX] = "";
  size_t n = strlen(file), len = 0;
  unsigned char *png = NULL;

  if(n > 4 && n - 4 < sizeof(id) && !strcmp(file + n - 4, ".png")) {
    snprintf(id, sizeof(id), "%.*s", (int)(n - 4), file);
    png = jobs_cover(id, &len);
  }
  if(!png) {
    respond_error(fd, req, 404, "blep has no such picture");
    return;
  }
  if(req->local) {
    platform_log("the console asked for the picture of %s", id);
  }
  respond(fd, req, 200, "image/png", (const char *)png, len);
  free(png);
}


/* ---- reading ------------------------------------------------------------ */

/* Waits for data until deadline (a now_ms() time). Returns bytes read, 0
   at the end of the stream, -1 on error, -2 on timeout. */
static ssize_t
recv_until(int fd, void *buf, size_t n, int64_t deadline) {
  for(;;) {
    struct pollfd pfd = { fd, POLLIN, 0 };
    int64_t left = deadline - now_ms();
    ssize_t r;
    int ready;

    if(left <= 0) {
      return -2;
    }
    ready = poll(&pfd, 1, left > 1000 ? 1000 : (int)left);
    if(ready < 0 && errno != EINTR) {
      return -1;
    }
    if(ready <= 0) {
      continue;
    }
    r = recv(fd, buf, n, 0);
    if(r < 0 && (errno == EINTR || errno == EAGAIN)) {
      continue;
    }
    return r < 0 ? -1 : r;
  }
}


/* ---- plain links -------------------------------------------------------- */

/* A refusal on the TV, for senders that cannot show one themselves (nc,
   phone shortcuts with "notify": true). Accepted links need no notice: the
   console announces the download itself. */
static void
notify_refusal(const char *url, const char *err) {
  char name[NAME_MAX_LEN];

  url_file_name(url, name, sizeof(name));
  platform_notify("Not installed: %s: %s", name[0] ? name : "link", err);
}

/* Returns 1 when the line held a link. */
static int
raw_line(int fd, char *line, int count) {
  char err[256], reply[320];
  int id;

  line = trim(line);
  if(!line[0]) {
    return 0;
  }
  if(count >= RAW_LINKS_MAX) {
    snprintf(reply, sizeof(reply), "ERR at most %d links per connection\n",
             RAW_LINKS_MAX);
  } else if((id=jobs_add(line, NULL, NULL, err, sizeof(err))) > 0) {
    snprintf(reply, sizeof(reply), "OK %d\n", id);
  } else {
    snprintf(reply, sizeof(reply), "ERR %s\n", err);
    notify_refusal(line, err);
  }
  send_all(fd, reply, strlen(reply));
  return 1;
}

/* One link per line. The connection closes once the client has sent
   complete lines and goes quiet for RAW_IDLE_MS, so `echo URL | nc ps5
   2537` returns at once. A last line without a newline is taken when the
   client closes, or after RAW_TAIL_MS of silence: a link split across
   packets must not be cut short. */
static void
serve_raw(int fd, char *buf, size_t len, size_t cap) {
  int lines = 0;

  for(;;) {
    char *nl;
    ssize_t n;

    while((nl=memchr(buf, '\n', len))) {
      *nl = 0;
      lines += raw_line(fd, buf, lines);
      len -= (size_t)(nl + 1 - buf);
      memmove(buf, nl + 1, len);
    }
    if(len >= cap - 1) {
      send_all(fd, "ERR the link is too long\n", 25);
      return;
    }
    n = recv_until(fd, buf + len, cap - 1 - len,
                   now_ms() + (len ? RAW_TAIL_MS : RAW_IDLE_MS));
    if(n <= 0) {
      break;
    }
    len += (size_t)n;
  }
  if(len) {
    buf[len] = 0;
    raw_line(fd, buf, lines);
  }
}


/* ---- API ---------------------------------------------------------------- */

typedef struct add_ctx {
  add_options_t opt;
  int notify;               /* put refusals on the TV */
  sbuf_t ids;
  sbuf_t results;
  char ids_buf[LINKS_MAX * 12 + 8];
  char results_buf[LINKS_MAX * 300 + 64];
  int added;
  int tried;
  int first_id;
  int rpi;                  /* the body used "packages" */
  char error[160];          /* the first refusal: reason, */
  const char *error_code;   /* code */
  char error_extra[96];     /* and details as JSON members */
} add_ctx_t;

/* The details of a refusal as JSON members, e.g. "status":404. */
static void
refusal_extra(const add_result_t *res, char *out, size_t outsz) {
  out[0] = 0;
  if(res->code && !strcmp(res->code, "http_status")) {
    snprintf(out, outsz, "\"status\":%d", res->http_status);
  } else if(res->code && !strcmp(res->code, "no_space")) {
    snprintf(out, outsz, "\"needed\":%llu,\"free\":%llu",
             (unsigned long long)res->needed,
             (unsigned long long)res->free_bytes);
  }
}

static int
add_one(const char *given, void *arg) {
  add_ctx_t *ctx = arg;
  char err[256];
  int id;

  char link[URL_MAX * 2];
  add_result_t res;
  const char *url;

  memset(&res, 0, sizeof(res));
  snprintf(link, sizeof(link), "%s", given);
  url = trim(link);
  if(!url[0]) {
    return 0;
  }
  if(ctx->tried >= LINKS_MAX) {
    if(!ctx->error[0]) {
      snprintf(ctx->error, sizeof(ctx->error),
               "at most %d links per request", LINKS_MAX);
      ctx->error_code = "too_many";
    }
    if(ctx->notify) {   /* also after an earlier refusal took ctx->error */
      platform_notify("Not installed: at most %d links per request",
                      LINKS_MAX);
    }
    return 1;
  }
  sb_printf(&ctx->results, "%s", ctx->tried ? "," : "");
  ctx->tried++;
  if((id=jobs_add(url, &ctx->opt, &res, err, sizeof(err))) > 0) {
    sb_printf(&ctx->ids, "%s%d", ctx->added ? "," : "", id);
    if(!ctx->added) {
      ctx->first_id = id;
    }
    sb_printf(&ctx->results, "{\"id\":%d", id);
    if(res.duplicate) {
      sb_printf(&ctx->results, ",\"duplicate\":true");
    }
    if(res.size) {
      sb_printf(&ctx->results, ",\"size\":%llu",
                (unsigned long long)res.size);
    }
    sb_printf(&ctx->results, "}");
    ctx->added++;
  } else {
    char extra[96];

    refusal_extra(&res, extra, sizeof(extra));
    sb_printf(&ctx->results, "{\"error\":\"");
    sb_json(&ctx->results, err);
    sb_printf(&ctx->results, "\",\"code\":\"%s\"%s%s}",
              res.code ? res.code : "bad_request", extra[0] ? "," : "", extra);
    if(ctx->notify) {
      notify_refusal(url, err);
    }
    if(!ctx->error[0]) {
      snprintf(ctx->error, sizeof(ctx->error), "%s", err);
      ctx->error_code = res.code ? res.code : "bad_request";
      snprintf(ctx->error_extra, sizeof(ctx->error_extra), "%s", extra);
    }
  }
  return 0;
}

/* A form or query value. A link that starts with http:// or https:// was
   sent as it is (".../?uri=" + link): it is taken without decoding, so
   its own escapes such as %2B stay. Any other link value is decoded,
   without turning + into a space. Either way the bytes a link cannot hold
   as they are go back to %XX. */
static void
form_value(const char *in, size_t len, char *out, size_t outsz, int link) {
  char tmp[URL_MAX * 2];

  if(!link) {
    url_decode(in, len, out, outsz, 1);
    return;
  }
  if((len >= 7 && !strncasecmp(in, "http://", 7)) ||
     (len >= 8 && !strncasecmp(in, "https://", 8))) {
    snprintf(tmp, sizeof(tmp), "%.*s", (int)(len < sizeof(tmp) ? len :
                                              sizeof(tmp) - 1), in);
  } else {
    url_decode(in, len, tmp, sizeof(tmp), 0);
  }
  link_encode(trim(tmp), out, outsz);
}

/* A form body is one line; newlines inside it mean plain links. */
static int
one_line(const char *s) {
  const char *nl = strpbrk(s, "\r\n");

  return !nl || !nl[strspn(nl, " \t\r\n")];
}

/* The first field `key=` of a form body or query, decoded. */
static int
form_field(const char *body, const char *key, char *out, size_t outsz,
           int link) {
  const char *p = body;
  size_t klen = strlen(key);

  out[0] = 0;
  while(*p) {
    size_t n = strcspn(p, "&");

    if(n > klen && !strncmp(p, key, klen) && p[klen] == '=') {
      form_value(p + klen + 1, n - klen - 1, out, outsz, link);
      return 1;
    }
    p += n;
    if(*p == '&') {
      p++;
    }
  }
  return 0;
}

/* Whether a form body or query has a field `key=` (with a value, when
   need_value is set). */
static int
has_field(const char *q, const char *key, int need_value) {
  size_t klen = strlen(key);

  while(*q) {
    size_t n = strcspn(q, "&");

    if(n > klen + (need_value ? 1 : 0) && !strncmp(q, key, klen) &&
       q[klen] == '=') {
      return 1;
    }
    q += n;
    if(*q == '&') {
      q++;
    }
  }
  return 0;
}

/* Form bodies and queries: every url=... field; name= and icon= go with
   the first link. */
static void
add_form(add_ctx_t *ctx, const char *body) {
  const char *p = body;
  char name[NAME_MAX_LEN], icon[URL_MAX + 1];

  form_field(body, "name", name, sizeof(name), 0);
  form_field(body, "icon", icon, sizeof(icon), 1);
  ctx->opt.name = name;
  ctx->opt.icon = icon;

  while(*p) {
    size_t n = strcspn(p, "&");

    /* uri= is elfldr's name for it: GET /?uri=... sends it a payload. */
    if(n > 4 && (!strncmp(p, "url=", 4) || !strncmp(p, "uri=", 4))) {
      char url[URL_MAX * 2];
      int tried = ctx->tried;

      form_value(p + 4, n - 4, url, sizeof(url), 1);
      if(add_one(url, ctx)) {
        break;
      }
      if(ctx->tried > tried) {  /* name and icon belong to the first link */
        ctx->opt.name = NULL;
        ctx->opt.icon = NULL;
      }
    }
    p += n;
    if(*p == '&') {
      p++;
    }
  }
  ctx->opt.name = NULL;
  ctx->opt.icon = NULL;
}

static void
add_text(add_ctx_t *ctx, char *body) {
  char *line = body;

  while(line && *line) {
    char *nl = strchr(line, '\n');

    if(nl) {
      *nl = 0;
    }
    line = trim(line);
    if(line[0] && add_one(line, ctx)) {
      return;
    }
    line = nl ? nl + 1 : NULL;
  }
}

/* The answer to an <img> that installs: a small picture when a link was
   taken, an error without one (the image's onerror) when not. */
static void
respond_image(int fd, const request_t *req, int ok) {
  static const char dot[] =
    "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"1\" height=\"1\"/>";

  if(ok) {
    respond(fd, req, 200, "image/svg+xml", dot, sizeof(dot) - 1);
  } else {
    respond(fd, req, 400, "text/plain; charset=utf-8", "refused\n", 8);
  }
}

/* POST with a body, or GET with the same fields in the query
   (?url=...&name=...&icon=...), for pages that can only load an image. */
static void
api_install(int fd, request_t *req, const char *query) {
  char name[NAME_MAX_LEN] = "", route[16] = "", url[URL_MAX * 2];
  char icon[URL_MAX + 1] = "";
  char json[sizeof(((add_ctx_t *)0)->results_buf) + 512];
  char *body = req->body ? req->body : (char *)"";
  const char *first = body + strspn(body, " \t\r\n");
  add_ctx_t *ctx;
  sbuf_t sb;

  if(req->own) {
    respond_refusal(fd, req, 403, "a link leads back to blep", "bad_url",
                    NULL);
    return;
  }
  if(!(ctx=calloc(1, sizeof(*ctx)))) {
    respond_error(fd, req, 503, "out of memory");
    return;
  }
  sb_init(&ctx->ids, ctx->ids_buf, sizeof(ctx->ids_buf));
  sb_init(&ctx->results, ctx->results_buf, sizeof(ctx->results_buf));
  ctx->opt.check = 1;

  if(query) {
    /* An image cannot show a refusal: the TV does. as=image is for
       browsers whose <img> requests do not say image/ in Accept. */
    char flag[8];

    if(form_field(query, "as", flag, sizeof(flag), 0) &&
       !strcmp(flag, "image")) {
      req->wants_image = 1;
    }
    ctx->notify = req->wants_image ||
                  (form_field(query, "notify", flag, sizeof(flag), 0) &&
                   !strcmp(flag, "1"));
    add_form(ctx, query);
  } else if(*first == '{') {
    json_get_string(body, "name", name, sizeof(name));
    json_get_string(body, "icon", icon, sizeof(icon));
    json_get_string(body, "route", route, sizeof(route));
    ctx->opt.check = !json_is_false(body, "check");
    ctx->notify = json_is_true(body, "notify");
    ctx->opt.name = name;
    ctx->opt.icon = icon;
    ctx->opt.route = route;
    if(json_get_string(body, "url", url, sizeof(url))) {
      add_one(url, ctx);
    }
    /* "urls" is blep's list; "packages" is the list used by flatz's
       Remote Package Installer, so senders written for it work too. */
    ctx->opt.name = NULL;   /* name and icon belong to "url" only */
    ctx->opt.icon = NULL;
    json_each_string(body, "urls", add_one, ctx);
    ctx->rpi = json_each_string(body, "packages", add_one, ctx) != 0;
  } else if(strncasecmp(first, "http", 4) && one_line(first) &&
            (has_field(first, "url", 0) || has_field(first, "uri", 0))) {
    char flag[8];

    ctx->notify = form_field(first, "notify", flag, sizeof(flag), 0) &&
                  !strcmp(flag, "1");
    add_form(ctx, first);   /* fields in any order */
  } else {
    /* Plain links, one per line, whatever the Content-Type says: `curl -d
       URL` labels them as a form. */
    add_text(ctx, body);
  }

  if(!ctx->tried && ctx->notify) {
    platform_notify("Not installed: no link was given");
  }
  if(query && req->wants_image) {
    respond_image(fd, req, ctx->added > 0);
  } else if(!ctx->tried) {
    respond_refusal(fd, req, 400, "no link found in the request",
                    "bad_request", NULL);
  } else if(!ctx->added) {
    respond_refusal(fd, req, 400, ctx->error, ctx->error_code,
                    ctx->error_extra);
  } else {
    sb_init(&sb, json, sizeof(json));
    sb_printf(&sb, "{\"ok\":true,\"ids\":[%s],\"results\":[%s]",
              ctx->ids_buf, ctx->results_buf);
    if(ctx->rpi) {
      /* What senders written for the Remote Package Installer look for. */
      sb_printf(&sb, ",\"status\":\"success\",\"task_id\":%d", ctx->first_id);
    }
    if(ctx->error[0]) {
      sb_printf(&sb, ",\"error\":\"");
      sb_json(&sb, ctx->error);
      sb_printf(&sb, "\",\"code\":\"%s\"", ctx->error_code);
      /* In the Remote Package Installer shape "status" is already the
         success marker; the link's HTTP status stays in its result. */
      if(ctx->error_extra[0] &&
         !(ctx->rpi && !strncmp(ctx->error_extra, "\"status\":", 9))) {
        sb_printf(&sb, ",%s", ctx->error_extra);
      }
    }
    sb_printf(&sb, "}");
    if(sb.full || ctx->results.full) {
      respond_error(fd, req, 500, "the answer did not fit");
    } else {
      respond_json(fd, req, 200, json);
    }
  }
  free(ctx);
}

/* The settings, the log and what a file server lists are their owner's
   business: only blep's own pages, and programs, get them. 0 after answering
   anyone else. */
static int
for_own_page(int fd, request_t *req) {
  req->no_cors = 1;
  if(req->foreign) {
    respond_refusal(fd, req, 403, "only blep's own page can ask for "
                    "this; open it by the console's address",
                    "own_page", NULL);
    return 0;
  }
  return 1;
}

/* GET: the debrid settings, never the token. POST {"service", "token"}:
   checks the token with the service and keeps it; "" removes it. */
static void
api_debrid(int fd, request_t *req, int post) {
  char json[512], err[200], service[32] = "", token[160] = "";
  sbuf_t sb;

  if(!for_own_page(fd, req)) {
    return;
  }
  if(post) {
    const char *body = req->body ? req->body : "";

    json_get_string(body, "service", service, sizeof(service));
    if(!json_get_string(body, "token", token, sizeof(token))) {
      respond_refusal(fd, req, 400, "send {\"token\": \"...\"}",
                      "bad_request", NULL);
      return;
    }
    int failed = debrid_set(service, trim(token), err, sizeof(err));

    if(req->body) {   /* the request held the token too */
      wipe(req->body, strlen(req->body));
    }
    if(failed) {
      wipe(token, sizeof(token));
      respond_refusal(fd, req, 400, err, "debrid", NULL);
      return;
    }
    wipe(token, sizeof(token));
  }
  sb_init(&sb, json, sizeof(json));
  sb_printf(&sb, "{\"ok\":true,");
  debrid_json(&sb);
  sb_printf(&sb, "}");
  respond_json(fd, req, 200, json);
}

/* GET: the browser switch. POST {"on": true|false} sets it. */
static void
api_browser(int fd, request_t *req, int post) {
  char json[512], err[128];
  sbuf_t sb;

  if(!for_own_page(fd, req)) {
    return;
  }
  sb_init(&sb, json, sizeof(json));
  sb_printf(&sb, "{\"ok\":true,");
  if(post) {
    const char *body = req->body ? req->body : "";
    int on = json_is_true(body, "on");

    if(!on && !json_is_false(body, "on")) {
      respond_refusal(fd, req, 400, "send {\"on\": true} or {\"on\": false}",
                      "bad_request", NULL);
      return;
    }
    if(browser_set(on, &sb, err, sizeof(err))) {
      respond_refusal(fd, req, 409, err, "browser", NULL);
      return;
    }
  } else {
    browser_json(&sb);
  }
  sb_printf(&sb, "}");
  respond_json(fd, req, 200, json);
}

/* GET: whether blep's tile is in the Media tab. POST adds it. */
static void
api_tile(int fd, request_t *req, int post) {
  char err[160];

  if(!for_own_page(fd, req)) {
    return;
  }
  if(post && tile_add(TILE_BLEP, "blep", err, sizeof(err))) {
    respond_refusal(fd, req, 409, err, "tile", NULL);
  } else {
    respond_json(fd, req, 200, tile_added(TILE_BLEP, "blep") ? "{\"ok\":true,\"added\":true}" :
                 "{\"ok\":true,\"added\":false}");
  }
}

static void
library_answer(int fd, request_t *req, const char *more) {
  char json[HTTP_URL_MAX * 2 + 1024], name[LIBRARY_NAME_MAX];
  sbuf_t sb;

  library_name(name);
  sb_init(&sb, json, sizeof(json));
  sb_printf(&sb, "{\"ok\":true,");
  library_json(&sb);
  if(name[0]) {
    sb_printf(&sb, ",\"tile\":%s",
              tile_added(TILE_LIBRARY, name) ? "true" : "false");
  }
  sb_printf(&sb, "%s}", more);
  respond_json(fd, req, 200, json);
}

/* GET: the file server. POST {"url", "name"} sets it, "" removes it. */
static void
api_library(int fd, request_t *req, int post) {
  char url[HTTP_URL_MAX], name[LIBRARY_NAME_MAX] = "", err[320], more[64] = "";
  int folders, packages, status;

  if(!for_own_page(fd, req)) {
    return;
  }
  if(post) {
    const char *body = req->body ? req->body : "";

    if(!json_get_string(body, "url", url, sizeof(url))) {
      respond_refusal(fd, req, 400, "send {\"url\": \"...\"}", "bad_request",
                      NULL);
      return;
    }
    json_get_string(body, "name", name, sizeof(name));
    if((status=library_set(trim(url), trim(name), &folders, &packages, err,
                           sizeof(err)))) {
      respond_refusal(fd, req, status, err, "library", NULL);
      return;
    }
    if(url[0]) {
      snprintf(more, sizeof(more), ",\"folders\":%d,\"packages\":%d", folders,
               packages);
    }
  }
  library_answer(fd, req, more);
}

/* GET ?path=<folder>: what is in it. */
static void
api_library_list(int fd, request_t *req) {
  const char *q = strchr(req->target, '?');
  char path[HTTP_URL_MAX] = "", err[320], *json = NULL;
  size_t len = 0;
  int status;

  if(!for_own_page(fd, req)) {
    return;
  }
  if(q) {
    form_field(q + 1, "path", path, sizeof(path), 1);
  }
  if((status=library_list(path, &json, &len, err, sizeof(err)))) {
    respond_refusal(fd, req, status, err,
                    status == 404 ? "library_unset" : "library", NULL);
    return;
  }
  respond(fd, req, 200, "application/json", json, len);
  free(json);
}

/* GET ?url=<package>: its own name, and whether it has a picture; or the
   picture. */
static void
api_library_title(int fd, request_t *req, int picture) {
  const char *q = strchr(req->target, '?');
  char url[HTTP_URL_MAX] = "", err[160], json[2048];
  title_t t;
  sbuf_t sb;
  int status;

  if(!for_own_page(fd, req)) {
    return;
  }
  if(q) {
    form_field(q + 1, "url", url, sizeof(url), 1);
  }
  status = library_title(url, picture, &t, err, sizeof(err));
  if(status == LIBRARY_SILENT && !picture) {
    /* An answer like any other, but not one to keep: the file server may
       only have been slow. */
    respond_json(fd, req, 200, "{\"ok\":true,\"name\":\"\",\"content_id\":\"\","
                 "\"icon\":false}");
    return;
  }
  if(status || (picture && !t.icon)) {
    int silent = !status || status == LIBRARY_SILENT;

    respond_refusal(fd, req, silent ? 404 : status,
                    silent ? "the package has no picture" : err,
                    status == 404 ? "library_unset" : "library", NULL);
    return;
  }
  req->keep = 1;
  if(picture) {
    respond(fd, req, 200, "image/png", (const char *)t.icon, t.icon_len);
    free(t.icon);
    return;
  }
  sb_init(&sb, json, sizeof(json));
  sb_printf(&sb, "{\"ok\":true,\"name\":\"");
  sb_json(&sb, t.name);
  sb_printf(&sb, "\",\"content_id\":\"%s\",\"icon\":%s}", t.content_id,
            t.has_icon ? "true" : "false");
  respond_json(fd, req, 200, json);
}

/* POST: adds the file server's tile to the Media tab. */
static void
api_library_tile(int fd, request_t *req) {
  char name[LIBRARY_NAME_MAX], err[160];

  if(!for_own_page(fd, req)) {
    return;
  }
  library_name(name);
  if(!name[0]) {
    respond_refusal(fd, req, 404, "no file server is set", "library_unset",
                    NULL);
  } else if(tile_add(TILE_LIBRARY, name, err, sizeof(err))) {
    respond_refusal(fd, req, 409, err, "tile", NULL);
  } else {
    library_answer(fd, req, "");
  }
}

/* The journal: names of packages and servers are in it, so not for other
   sites. */
static void
api_log(int fd, request_t *req) {
  char *text;
  size_t len;

  if(!for_own_page(fd, req)) {
    return;
  }
  if(journal_read(&text, &len)) {
    respond_error(fd, req, 500, "out of memory");
    return;
  }
  respond(fd, req, 200, "text/plain; charset=utf-8", text, len);
  free(text);
}

static void
api_info(int fd, request_t *req) {
  char json[768], address[64];
  sbuf_t sb;

  sb_init(&sb, json, sizeof(json));
  sb_printf(&sb, "{\"name\":\"blep\",\"version\":\"" BLEP_VERSION "\","
            "\"api\":1,\"address\":");
  if(lan_address(address, sizeof(address))) {
    sb_printf(&sb, "null");
  } else {
    sb_printf(&sb, "\"http://%s:%d\"", address, jobs_port());
  }
  sb_printf(&sb, ",\"features\":[\"install-page\",\"job\",\"error-codes\","
            "\"icon\",\"openapi\",\"blep-js\",\"notify\",\"get-install\","
            "\"favicon\",\"debrid\",");
  /* Only while blep's TLS client can be used. */
  if(!tls_ready(NULL, 0)) {
    sb_printf(&sb, "\"verified-tls\",\"fast-relay\",");
  }
  sb_printf(&sb, "\"clock-sync\",\"browser-fix\",\"captcha\",\"cancel\","
            "\"media-tile\",\"installed\",\"titles\",\"library\",\"log\"]}");
  respond_json(fd, req, 200, json);
}

/* POST {"id": <job>}. */
static void
api_cancel(int fd, request_t *req) {
  char err[160];
  long id = 0;
  int gone;

  if(!json_get_int(req->body ? req->body : "", "id", &id) || id <= 0 ||
     id > INT_MAX) {
    respond_refusal(fd, req, 400, "send {\"id\": <job>}", "bad_request", NULL);
  } else if(jobs_cancel((int)id, &gone, err, sizeof(err))) {
    respond_refusal(fd, req, gone ? 404 : 409, err,
                    gone ? "not_found" : "installer", NULL);
  } else {
    respond_json(fd, req, 200, "{\"ok\":true}");
  }
}

static void
api_space(int fd, request_t *req) {
  uint64_t free_bytes, total_bytes;
  char where[64], json[256];
  sbuf_t sb;

  if(platform_free_space(&free_bytes, &total_bytes, where, sizeof(where))) {
    respond_error(fd, req, 503, "the free space could not be read");
    return;
  }
  sb_init(&sb, json, sizeof(json));
  sb_printf(&sb, "{\"free\":%llu,\"total\":%llu,\"path\":\"",
            (unsigned long long)free_bytes, (unsigned long long)total_bytes);
  sb_json(&sb, where);
  sb_printf(&sb, "\"}");
  respond_json(fd, req, 200, json);
}

static void
api_job(int fd, request_t *req, const char *id_text) {
  char json[URL_MAX * 6 + 2048];
  char *end;
  long id = strtol(id_text, &end, 10);
  sbuf_t sb;

  sb_init(&sb, json, sizeof(json));
  if(*end || end == id_text || id <= 0 || id > 1000000000 ||
     jobs_json_one((int)id, &sb)) {
    respond_refusal(fd, req, 404, "no such job", "not_found", NULL);
  } else if(sb.full) {
    respond_error(fd, req, 500, "the job did not fit");
  } else {
    respond(fd, req, 200, "application/json", json, sb.len);
  }
}

static void
api_jobs(int fd, request_t *req) {
  size_t cap = JOBS_MAX * (URL_MAX * 6 + 2048) + 64;
  char *json = malloc(cap);
  sbuf_t sb;

  if(!json) {
    respond_error(fd, req, 503, "out of memory");
    return;
  }
  sb_init(&sb, json, cap);
  sb_printf(&sb, "{\"jobs\":");
  jobs_json(&sb);
  sb_printf(&sb, "}");
  if(sb.full) {
    respond_error(fd, req, 503, "the job list did not fit");
  } else {
    respond(fd, req, 200, "application/json", json, sb.len);
  }
  free(json);
}


/* The last check of the console's clock (clock_sync.c). */
static void
api_clock(int fd, request_t *req) {
  char json[1024];
  sbuf_t sb;

  sb_init(&sb, json, sizeof(json));
  sb_printf(&sb, "{");
  clock_json(&sb);
  sb_printf(&sb, "}");
  if(sb.full) {
    respond_error(fd, req, 500, "the answer did not fit");
  } else {
    respond_json(fd, req, 200, json);
  }
}


/* What the fast relay is doing: its links, windows and memory. */
static void
api_fast(int fd, request_t *req) {
  char *buf = malloc(8192);
  sbuf_t sb;

  if(!buf) {
    respond_error(fd, req, 500, "out of memory");
    return;
  }
  sb_init(&sb, buf, 8192);
  sb_printf(&sb, "{\"fast\":");
  fast_stats_json(&sb);
  sb_printf(&sb, "}");
  if(sb.full) {
    respond_error(fd, req, 500, "the list is too long");
  } else {
    respond_json(fd, req, 200, buf);
  }
  free(buf);
}


/* ---- relay -------------------------------------------------------------- */

#define FIXED_LAST_MODIFIED "Wed, 01 Jan 2025 00:00:00 GMT"

/* The current time as an HTTP date. */
static void
http_date(char *out, size_t outsz) {
  time_t now = time(NULL);
  struct tm tm;

  gmtime_r(&now, &tm);
  strftime(out, outsz, "%a, %d %b %Y %H:%M:%S GMT", &tm);
}

/* The head of a relay response. length < 0: none is announced, and the
   connection closes at the end. Returns -1 when the client is gone.

   The console's downloader moves on to the next range only for responses
   that look cacheable: Date and a Last-Modified that never changes, as
   found by itsPLK's ps5-pkg-manager. */
static int
relay_head(int fd, request_t *req, int status, const char *last_modified,
           int accept_ranges, int64_t length, const char *content_range) {
  char head[512], date[64];
  int n;

  http_date(date, sizeof(date));
  n = snprintf(head, sizeof(head),
               "HTTP/1.1 %d %s\r\n"
               "Content-Type: application/octet-stream\r\n"
               "Date: %s\r\n"
               "Last-Modified: %s\r\n"
               "%s",
               status, reason(status), date,
               last_modified[0] ? last_modified : FIXED_LAST_MODIFIED,
               accept_ranges ? "Accept-Ranges: bytes\r\n" : "");
  if(status >= 300) {
    /* An upstream error is passed on without its body. */
    n += snprintf(head + n, sizeof(head) - (size_t)n,
                  "Content-Length: 0\r\n");
  } else if(length >= 0) {
    n += snprintf(head + n, sizeof(head) - (size_t)n,
                  "Content-Length: %lld\r\n", (long long)length);
  } else {
    req->keep_alive = 0;   /* no length: the end is when the socket closes */
  }
  if(content_range[0]) {
    n += snprintf(head + n, sizeof(head) - (size_t)n,
                  "Content-Range: %s\r\n", content_range);
  }
  n += snprintf(head + n, sizeof(head) - (size_t)n, "Connection: %s\r\n\r\n",
                req->keep_alive ? "keep-alive" : "close");
  return send_all(fd, head, (size_t)n);
}

/* The legacy relay: each requested range is fetched from the link through
   the console's HTTP library and passed on. */
static void
relay_legacy(int fd, request_t *req, const char *url) {
  int64_t busy_until = now_ms() + RELAY_BUSY_MS;
  char err[256];
  uint64_t total = 0, sent = 0, reported = 0;
  fetch_head_t fh;
  fetch_t *f;
  char *buf;
  long r;

  if(jobs_fetch_slot_take(RELAY_WAIT_MS)) {
    req->keep_alive = 0;
    respond_error(fd, req, 503, "the relay is busy");
    return;
  }
  /* The installer gives up on a 503, so a busy server is asked again. */
  while((f=platform_fetch_open(url, !strcmp(req->method, "HEAD") ?
                               FETCH_HEAD : 0, req->range[0] ? req->range :
                               NULL, &fh, err, sizeof(err))) &&
        (fh.status == 429 || fh.status == 503) && now_ms() < busy_until) {
    platform_fetch_close(f);
    usleep(RELAY_BUSY_PAUSE_MS * 1000);
  }
  if(!f) {
    jobs_fetch_slot_give();
    req->keep_alive = 0;
    respond_error(fd, req, 502, err);
    return;
  }
  platform_log("relay %s %s -> %d", req->method,
               req->range[0] ? req->range : "(whole)", fh.status);

  if(fh.status == 206 && fh.content_range[0]) {
    const char *slash = strchr(fh.content_range, '/');

    total = slash ? strtoull(slash + 1, NULL, 10) : 0;
  } else if(fh.status == 200 && fh.length > 0) {
    total = (uint64_t)fh.length;
  }

  if(relay_head(fd, req, fh.status, fh.last_modified,
                fh.status == 206 || (fh.status == 200 && fh.accept_ranges),
                fh.length, fh.content_range)) {
    req->keep_alive = 0;
    fh.status = 599;   /* the client is gone: send nothing more */
  }
  if(fh.status >= 300 || !strcmp(req->method, "HEAD")) {
    platform_fetch_close(f);
    jobs_fetch_slot_give();
    if(fh.status < 300) {
      jobs_relay_progress(url, 0, total);
    }
    return;
  }

  if(!(buf=malloc(RELAY_BUF))) {
    platform_fetch_close(f);
    jobs_fetch_slot_give();
    req->keep_alive = 0;
    return;
  }
  for(;;) {
    if(fh.length >= 0 && sent == (uint64_t)fh.length) {
      r = 0;
      break;
    }
    if((r=platform_fetch_read(f, buf, RELAY_BUF)) <= 0) {
      break;
    }
    if(fh.length >= 0 && sent + (uint64_t)r > (uint64_t)fh.length) {
      r = (long)((uint64_t)fh.length - sent);   /* never more than announced */
    }
    if(send_all(fd, buf, (size_t)r)) {
      r = -1;
      break;
    }
    sent += (uint64_t)r;
    if(sent - reported >= 4 * 1024 * 1024) {
      jobs_relay_progress(url, sent - reported, total);
      reported = sent;
    }
  }
  jobs_relay_progress(url, sent - reported, total);
  if(r < 0 || (fh.length >= 0 && sent != (uint64_t)fh.length)) {
    platform_log("relay: transfer stopped after %llu bytes",
                 (unsigned long long)sent);
    req->keep_alive = 0;   /* a short response: the client must see it end */
  }
  free(buf);
  platform_fetch_close(f);
  jobs_fetch_slot_give();
}

typedef struct relay_progress {
  const char *url;
  uint64_t total, reported;
} relay_progress_t;

static void
relay_progress(void *arg, uint64_t sent) {
  relay_progress_t *p = arg;

  if(sent - p->reported >= 4 * 1024 * 1024) {
    jobs_relay_progress(p->url, sent - p->reported, p->total);
    p->reported = sent;
  }
}

/* The console's downloader reads a relay job from
   /relay/<base64url of the link>/package.pkg. The link is in the address,
   so a download resumed after blep restarted still gets the same file.

   Each request is answered by the fast relay when it can serve the link
   (fast.h: from a window of blocks fetched ahead, on a connection of its
   own, or with a redirect back to the link), else by the legacy relay. */
static void
serve_relay(int fd, request_t *req, const char *path) {
  char url[URL_MAX + 1], content_range[96] = "";
  const char *code = path + 7;
  size_t code_len = strcspn(code, "/");
  int head_only = !strcmp(req->method, "HEAD");
  uint64_t first = 0, last = 0, sent;
  int status = 0, mode = 0, complete = 0, rc;
  relay_progress_t progress;
  fast_req_t *fq = NULL;
  fast_hint_t hint;
  fast_info_t info;
  int64_t length;
  long decoded;

  if(!req->local) {
    respond_error(fd, req, 403, "the relay serves the console only");
    return;
  }
  /* The downloader also asks for files next to the package, such as
     <content id>.crc; there are none, and it expects 404. */
  if(strcmp(code + code_len, "/package.pkg")) {
    respond_error(fd, req, 404, "not found");
    return;
  }
  decoded = b64url_decode(code, code_len, url, sizeof(url));
  if(decoded <= 0 || strlen(url) != (size_t)decoded || url_check(url)) {
    respond_error(fd, req, 404, "not a relay address");
    return;
  }
  if(jobs_link_is_self(url)) {
    respond_error(fd, req, 403, "the link points at blep itself");
    return;
  }

  jobs_link_hint(url, &hint);
  rc = fast_begin(url, req->range, head_only, &hint, &fq, &status, &first,
                  &last, &info, &mode);
  if(mode != FAST_MODE_SAME) {
    jobs_relay_fast(url, mode);
  }
  if(hint.job) {
    /* The job can be cancelled while the link is looked at: then nobody
       else would drop what was just kept for it. */
    jobs_link_hint(url, &hint);
    if(!hint.job) {
      fast_forget(url);
    }
  }
  if(rc == FAST_NO) {
    relay_legacy(fd, req, url);
    return;
  }
  if(rc == FAST_FAIL) {
    /* The server has another file than the one this download began with.
       No way of fetching may go on with it: the installer must fail. */
    platform_log("relay %s %s -> 502 (%s)", req->method,
                 req->range[0] ? req->range : "(whole)", info.why);
    req->keep_alive = 0;
    respond_error(fd, req, 502, info.why);
    return;
  }
  if(rc == FAST_REDIRECT) {
    /* Hand-back: the installer fetches this range, and the later ones on
       this connection of its own, from the link itself. */
    char head[URL_MAX + 160];
    int n = snprintf(head, sizeof(head),
                     "HTTP/1.1 302 Found\r\nLocation: %s\r\n"
                     "Content-Length: 0\r\nConnection: %s\r\n\r\n", url,
                     req->keep_alive ? "keep-alive" : "close");

    platform_log("relay %s %s -> 302 (handed back to the link)",
                 req->method, req->range[0] ? req->range : "(whole)");
    if(send_all(fd, head, (size_t)n)) {
      req->keep_alive = 0;
    }
    return;
  }

  if(status == 416) {
    snprintf(content_range, sizeof(content_range), "bytes */%llu",
             (unsigned long long)info.total);
    length = 0;
  } else if(status == 206) {
    snprintf(content_range, sizeof(content_range), "bytes %llu-%llu/%llu",
             (unsigned long long)first, (unsigned long long)last,
             (unsigned long long)info.total);
    length = (int64_t)(last - first + 1);
  } else {
    length = (int64_t)info.total;
  }
  if(length < 0) {   /* cannot be: fast.c takes no file that large */
    fast_end(fq);
    req->keep_alive = 0;
    respond_error(fd, req, 502, "the file is too large");
    return;
  }
  platform_log("relay %s %s -> %d (%s)", req->method,
               req->range[0] ? req->range : "(whole)", status,
               fq ? fast_req_kind(fq) : "known");
  if(relay_head(fd, req, status, info.last_modified, status < 300, length,
                content_range)) {
    req->keep_alive = 0;
    fast_end(fq);
    return;
  }
  if(!fq) {
    if(status < 300) {
      jobs_relay_progress(url, 0, info.total);
    }
    return;
  }
  progress.url = url;
  progress.total = info.total;
  progress.reported = 0;
  sent = fast_send(fq, fd, relay_progress, &progress, &complete);
  fast_end(fq);
  jobs_relay_progress(url, sent - progress.reported, info.total);
  if(!complete) {
    /* A short response: the client must see it end. The installer then
       asks for the rest from the first byte it did not get. */
    platform_log("relay: transfer stopped after %llu bytes",
                 (unsigned long long)sent);
    req->keep_alive = 0;
  }
}


/* ---- HTTP --------------------------------------------------------------- */

static void
header_value(const char *headers, const char *name, char *out, size_t outsz) {
  size_t name_len = strlen(name);
  const char *p = headers;

  out[0] = 0;
  while((p=strchr(p, '\n'))) {
    p++;
    if(!strncasecmp(p, name, name_len) && p[name_len] == ':') {
      const char *v = p + name_len + 1;
      size_t n;

      while(*v == ' ' || *v == '\t') {
        v++;
      }
      n = strcspn(v, "\r\n");
      while(n && (v[n - 1] == ' ' || v[n - 1] == '\t')) {
        n--;
      }
      if(n >= outsz) {
        n = outsz - 1;
      }
      memcpy(out, v, n);
      out[n] = 0;
      return;
    }
  }
}

/* Copies the next space-separated token of the request line. Returns the
   position after it, or NULL when it is empty or does not fit. */
static const char *
token(const char *p, char *out, size_t outsz) {
  size_t n = strcspn(p, " \r\n");

  if(!n || n >= outsz) {
    return NULL;
  }
  memcpy(out, p, n);
  out[n] = 0;
  p += n;
  return *p == ' ' ? p + 1 : p;
}

/* Whether a page of another site makes this request. A browser says where a
   page is from (Origin, Sec-Fetch-Site); programs say nothing. Host must be
   an address or a name of a home network: a site could point a name of its
   own at the console, and its page would pass for blep's. */
static int
is_foreign(const char *head) {
  static const char *const HOME[] = {
    ".local", ".lan", ".home", ".home.arpa", ".internal", ".localhost",
    ".localdomain", ".fritz.box", NULL
  };
  char host[300], value[300];
  size_t n, i;

  header_value(head, "Sec-Fetch-Site", value, sizeof(value));
  if(value[0] && strcasecmp(value, "same-origin") &&
     strcasecmp(value, "none")) {
    return 1;
  }
  header_value(head, "Host", host, sizeof(host));
  header_value(head, "Origin", value, sizeof(value));
  if(value[0] && (strncasecmp(value, "http://", 7) ||
                  strcasecmp(value + 7, host))) {
    return 1;
  }
  /* An older browser, the console's too, says only this for a picture. */
  header_value(head, "Referer", value, sizeof(value));
  n = strlen(host);
  if(value[0] && (strncasecmp(value, "http://", 7) ||
                  strncasecmp(value + 7, host, n) ||
                  (value[7 + n] && value[7 + n] != '/'))) {
    return 1;
  }
  if(host[0] == '[') {
    return 0;
  }
  host[strcspn(host, ":")] = 0;
  n = strlen(host);
  if(strspn(host, "0123456789.") == n || !strchr(host, '.')) {
    return 0;
  }
  /* ps5.arpa, but not 1.2.0.192.in-addr.arpa: whoever has the address
     names those. */
  if(n > 5 && !strcasecmp(host + n - 5, ".arpa") &&
     strchr(host, '.') == host + n - 5) {
    return 0;
  }
  for(i = 0; HOME[i]; i++) {
    size_t m = strlen(HOME[i]);

    if(n >= m && !strcasecmp(host + n - m, HOME[i])) {
      return 0;
    }
  }
  return 1;
}

/* Parses the request head in buf (terminated). Returns 0 or an HTTP
   status. */
static int
parse_head(char *buf, request_t *req) {
  char version[16], value[64], agent[16];
  const char *p = buf;
  const char *target;
  char *end;

  if(!(p=token(p, req->method, sizeof(req->method)))) {
    return 400;
  }
  target = p;
  if(!(p=token(p, req->target, sizeof(req->target)))) {
    return strcspn(target, " \r\n") >= sizeof(req->target) ? 414 : 400;
  }
  if(!token(p, version, sizeof(version)) ||
     (strcmp(version, "HTTP/1.1") && strcmp(version, "HTTP/1.0"))) {
    return 400;
  }
  req->keep_alive = !strcmp(version, "HTTP/1.1");
  header_value(buf, "Connection", value, sizeof(value));
  if(strcasestr(value, "close")) {
    req->keep_alive = 0;
  } else if(strcasestr(value, "keep-alive")) {
    req->keep_alive = 1;
  }
  header_value(buf, "Transfer-Encoding", value, sizeof(value));
  if(value[0]) {
    return 411;              /* chunked bodies are not supported */
  }
  header_value(buf, "Content-Length", value, sizeof(value));
  if(value[0]) {
    errno = 0;
    req->content_length = strtol(value, &end, 10);
    if(errno || *end || end == value || req->content_length < 0) {
      return 400;
    }
  }
  header_value(buf, "Expect", value, sizeof(value));
  req->expect_continue = strcasestr(value, "100-continue") != NULL;
  header_value(buf, "Range", req->range, sizeof(req->range));
  header_value(buf, "X-Blep-Quit", req->quit_token,
               sizeof(req->quit_token));
  header_value(buf, "Accept", value, sizeof(value));
  req->wants_image = !strncasecmp(value, "image/", 6);
  req->wants_page = !strncasecmp(value, "text/html", 9);
  req->foreign = is_foreign(buf);
  header_value(buf, "User-Agent", agent, sizeof(agent));
  req->own = !strncmp(agent, "blep/", 5);
  return 0;
}

static void
dispatch(int fd, request_t *req) {
  const char *m = req->method;
  char path[TARGET_MAX];
  int get = !strcmp(m, "GET") || !strcmp(m, "HEAD");
  int post = !strcmp(m, "POST");

  /* Routes ignore the query string; the page reads its ?url= itself. */
  snprintf(path, sizeof(path), "%.*s", (int)strcspn(req->target, "?"),
           req->target);

  if(!strcmp(m, "OPTIONS")) {
    char cors[384];

    snprintf(cors, sizeof(cors),
             "HTTP/1.1 204 No Content\r\n"
             "Access-Control-Allow-Origin: *\r\n"
             "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
             "Access-Control-Allow-Headers: Content-Type\r\n"
             "Access-Control-Max-Age: 86400\r\n"
             "Content-Length: 0\r\n"
             "Connection: %s\r\n\r\n",
             req->keep_alive ? "keep-alive" : "close");
    send_all(fd, cors, strlen(cors));
  } else if(!strcmp(m, "GET") && !strcmp(path, "/") &&
            strchr(req->target, '?') &&
            has_field(strchr(req->target, '?') + 1, "uri", 1)) {
    /* elfldr's way, GET /?uri=<link>, for a package: a page that sends
       payloads this way installs by changing the port. A browser that
       opens it as a page gets the install page for that link. */
    const char *q = strchr(req->target, '?');

    if(req->wants_page) {
      char loc[TARGET_MAX + 16];

      snprintf(loc, sizeof(loc), "/install?%s", q ? q + 1 : "");
      respond_redirect(fd, req, loc);
    } else {
      api_install(fd, req, q ? q + 1 : "");
    }
  } else if(get && (!strcmp(path, "/") || !strcmp(path, "/index.html") ||
                    !strcmp(path, "/install"))) {
    /* /install is the same page; its script shows the install view. */
    respond_page(fd, req, ui_html, ui_html_size);
  } else if(get && !strcmp(path, "/library")) {
    respond_page(fd, req, library_html, library_html_size);
  } else if((get || post) && !strcmp(path, "/api/library")) {
    api_library(fd, req, post);
  } else if(get && !strcmp(path, "/api/library/list")) {
    api_library_list(fd, req);
  } else if(get && !strcmp(path, "/api/library/title")) {
    api_library_title(fd, req, 0);
  } else if(get && !strcmp(path, "/api/library/cover")) {
    api_library_title(fd, req, 1);
  } else if(post && !strcmp(path, "/api/library/tile")) {
    api_library_tile(fd, req);
  } else if(get && !strcmp(path, "/api")) {
    api_info(fd, req);
  } else if(get && !strcmp(path, "/blep.js")) {
    respond(fd, req, 200, "text/javascript; charset=utf-8", (const char *)blep_js,
            blep_js_size);
  } else if(get && !strcmp(path, "/api/openapi.json")) {
    respond(fd, req, 200, "application/json", (const char *)openapi_json,
            openapi_json_size);
  } else if(get && !strcmp(path, "/api/jobs")) {
    api_jobs(fd, req);
  } else if(get && !strncmp(path, "/api/jobs/", 10)) {
    api_job(fd, req, path + 10);
  } else if(get && !strcmp(path, "/api/space")) {
    api_space(fd, req);
  } else if(get && !strcmp(path, "/api/log")) {
    api_log(fd, req);
  } else if(get && !strcmp(path, "/api/fast")) {
    api_fast(fd, req);
  } else if(get && !strcmp(path, "/api/clock")) {
    api_clock(fd, req);
  } else if((get || post) && !strcmp(path, "/api/debrid")) {
    api_debrid(fd, req, post);
  } else if((get || post) && !strcmp(path, "/api/browser")) {
    api_browser(fd, req, post);
  } else if((get || post) && !strcmp(path, "/api/tile")) {
    api_tile(fd, req, post);
  } else if(post && !strcmp(path, "/api/install")) {
    api_install(fd, req, NULL);
  } else if(!strcmp(m, "GET") && !strcmp(path, "/api/install")) {
    const char *q = strchr(req->target, '?');

    api_install(fd, req, q ? q + 1 : "");
  } else if(post && !strcmp(path, "/api/clear")) {
    jobs_clear_finished();
    respond_json(fd, req, 200, "{\"ok\":true}");
  } else if(post && !strcmp(path, "/api/cancel")) {
    api_cancel(fd, req);
  } else if(post && !strcmp(path, "/api/quit")) {
    /* Only a blep on the console stops another. The header keeps web
       pages out: a browser must ask before sending it, and the OPTIONS
       answer above does not allow it. */
    req->keep_alive = 0;
    if(!req->local || strcmp(req->quit_token, "1")) {
      respond_error(fd, req, 403, "only a blep on the console can stop it");
      return;
    }
    respond_json(fd, req, 200, "{\"ok\":true}");
    shutdown(fd, SHUT_RDWR);
    platform_log("exiting for a newer version");
    journal_end("a newer version takes over");
    fast_stop_all();
    /* _exit: other threads may be inside system libraries, which exit()'s
       cleanup must not tear down under them. */
    platform_last_access();
    _exit(0);
  } else if(get && !strncmp(path, "/relay/", 7)) {
    serve_relay(fd, req, path);
  } else if(get && !strncmp(path, "/cover/", 7)) {
    respond_cover(fd, req, path + 7);
  } else if(get && !strcmp(path, "/favicon.svg")) {
    /* Also the way a page sees that blep runs: an <img> of it loads. */
    respond(fd, req, 200, "image/svg+xml", (const char *)blep_svg,
            blep_svg_size);
  } else if(get && !strcmp(path, "/favicon.ico")) {
    respond(fd, req, 204, "image/x-icon", "", 0);
  } else if(!strcmp(path, "/") || !strcmp(path, "/index.html") ||
            !strcmp(path, "/install") || !strcmp(path, "/api/openapi.json") ||
            !strncmp(path, "/cover/", 7) ||
            !strcmp(path, "/blep.js") || !strcmp(path, "/favicon.svg") ||
            !strcmp(path, "/favicon.ico") ||
            !strcmp(path, "/api") || !strcmp(path, "/api/jobs") ||
            !strncmp(path, "/api/jobs/", 10) || !strcmp(path, "/api/space") ||
            !strcmp(path, "/api/debrid") || !strcmp(path, "/api/fast") ||
            !strcmp(path, "/api/log") ||
            !strcmp(path, "/api/clock") || !strcmp(path, "/api/browser") ||
            !strcmp(path, "/api/install") || !strcmp(path, "/api/clear") ||
            !strcmp(path, "/api/cancel") || !strcmp(path, "/api/tile") ||
            !strcmp(path, "/library") || !strcmp(path, "/api/library") ||
            !strcmp(path, "/api/library/list") ||
            !strcmp(path, "/api/library/title") ||
            !strcmp(path, "/api/library/cover") ||
            !strcmp(path, "/api/library/tile") ||
            !strcmp(path, "/api/quit") || !strncmp(path, "/relay/", 7)) {
    respond_refusal(fd, req, 405, "method not allowed", "bad_request", NULL);
  } else {
    respond_error(fd, req, 404, "not found");
  }
}

/* 1 when the first line is METHOD SP TARGET SP HTTP/1.x. */
static int
looks_like_request(const char *buf) {
  const char *p = buf;
  size_t n = 0;

  while(isupper((unsigned char)*p)) {
    p++;
    n++;
  }
  if(!n || n > 15 || *p != ' ') {
    return 0;
  }
  p += strcspn(p + 1, " \r\n") + 1;
  return *p == ' ' && !strncmp(p + 1, "HTTP/1.", 7);
}

/* The end of a request head: an empty line, with CRLF or bare LF line
   ends (RFC 9112 section 2.2). Returns where the head's last line ends
   and sets head_len to the length including the empty line. */
static char *
head_end(char *buf, size_t *head_len) {
  char *p = buf;

  while((p=strchr(p, '\n'))) {
    char *q = p + 1;

    if(*q == '\r') {
      q++;
    }
    if(*q == '\n') {
      *head_len = (size_t)(q + 1 - buf);
      return p + 1;
    }
    p++;
  }
  return NULL;
}

static void
serve_http(int fd, char *buf, size_t len, int local) {
  int64_t head_ms = local ? HEAD_LOCAL_MS : HEAD_LAN_MS;

  for(;;) {
    int64_t deadline = now_ms() + head_ms;
    request_t req;
    char *end;
    size_t head_len;
    int status;

    /* Empty lines before a request are ignored (RFC 9112 section 2.2). */
    while(len && (buf[0] == '\r' || buf[0] == '\n')) {
      memmove(buf, buf + 1, --len);
    }
    buf[len] = 0;
    if(strlen(buf) != len) {
      respond_error(fd, NULL, 400, "malformed request");
      return;
    }
    while(!(end=head_end(buf, &head_len))) {
      ssize_t n;

      if(memchr(buf, '\n', len) && !looks_like_request(buf)) {
        respond_error(fd, NULL, 400, "not an HTTP request");
        return;
      }

      if(len >= HEADER_MAX - 1) {
        respond_error(fd, NULL, 431, "request header too large");
        return;
      }
      if((n=recv_until(fd, buf + len, HEADER_MAX - 1 - len, deadline)) <= 0) {
        if(n == -2 && len) {
          respond_error(fd, NULL, 408, "request timeout");
        }
        return;
      }
      len += (size_t)n;
      buf[len] = 0;
      if(strlen(buf) != len) {
        respond_error(fd, NULL, 400, "malformed request");
        return;
      }
    }
    *end = 0;

    memset(&req, 0, sizeof(req));
    req.local = local;
    if((status=parse_head(buf, &req))) {
      req.keep_alive = 0;
      respond_refusal(fd, &req, status, status == 411 ?
                      "send the request with a Content-Length, not in chunks" :
                      "malformed request", "bad_request", NULL);
      return;
    }
    if(req.content_length > BODY_MAX) {
      req.keep_alive = 0;
      respond_refusal(fd, &req, 413, "request body too large", "bad_request",
                      NULL);
      return;
    }

    /* body: part of it may already be in buf */
    len -= head_len;
    memmove(buf, buf + head_len, len);
    if(req.content_length) {
      size_t want = (size_t)req.content_length;
      size_t have = len < want ? len : want;

      if(!(req.body=malloc(want + 1))) {
        return;
      }
      if(req.expect_continue && have < want &&
         send_all(fd, "HTTP/1.1 100 Continue\r\n\r\n", 25)) {
        free(req.body);
        return;
      }
      memcpy(req.body, buf, have);
      deadline = now_ms() + head_ms;   /* for the whole body */
      while(have < want) {
        ssize_t n = recv_until(fd, req.body + have, want - have, deadline);

        if(n <= 0) {
          free(req.body);
          return;
        }
        have += (size_t)n;
      }
      req.body[want] = 0;
      req.body_len = want;
      if(strlen(req.body) != want) {
        free(req.body);
        respond_error(fd, NULL, 400, "the body contains a zero byte");
        return;
      }
      if(len > want) {
        len -= want;
        memmove(buf, buf + want, len);
      } else {
        len = 0;
      }
    }

    dispatch(fd, &req);
    free(req.body);
    if(!req.keep_alive) {
      return;
    }
  }
}


/* ---- connections -------------------------------------------------------- */

/* 1 when the peer is this console: a loopback address, or the console's
   own address. */
static int
is_local(int fd) {
  struct sockaddr_in peer, self;
  socklen_t pl = sizeof(peer), sl = sizeof(self);

  if(getpeername(fd, (struct sockaddr *)&peer, &pl) ||
     getsockname(fd, (struct sockaddr *)&self, &sl) ||
     peer.sin_family != AF_INET) {
    return 0;
  }
  return (ntohl(peer.sin_addr.s_addr) >> 24) == 127 ||
    peer.sin_addr.s_addr == self.sin_addr.s_addr;
}

typedef struct conn {
  int fd;
  int local;
} conn_t;

static void *
conn_main(void *arg) {
  conn_t c = *(conn_t *)arg;
  struct timeval snd = { 60, 0 };
  char *buf = malloc(HEADER_MAX);
  size_t len = 0;
  int one = 1;

  free(arg);
#ifdef BLEP_HOST
  if(getenv("BLEP_TEST_SEND_TIMEOUT")) {   /* tests: seconds */
    snd.tv_sec = atoi(getenv("BLEP_TEST_SEND_TIMEOUT"));
  }
#endif
  setsockopt(c.fd, SOL_SOCKET, SO_SNDTIMEO, &snd, sizeof(snd));
  setsockopt(c.fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

  if(buf) {
    int64_t deadline = now_ms() + (c.local ? HEAD_LOCAL_MS : HEAD_LAN_MS);

    /* The first bytes that are not whitespace pick the protocol: a link
       starts with "http:" or "https:" in any case; an HTTP request starts
       with a method such as GET or HEAD. */
    for(;;) {
      ssize_t n = recv_until(c.fd, buf + len, HEADER_MAX - 1 - len, deadline);
      size_t skip = 0;

      if(n <= 0) {
        break;
      }
      len += (size_t)n;
      while(skip < len && isspace((unsigned char)buf[skip])) {
        skip++;
      }
      len -= skip;
      memmove(buf, buf + skip, len);
      if(!len) {
        continue;
      }
      buf[len] = 0;
      /* No HTTP method starts with a lower-case letter or with "HT". A
         lone "H" could still become HEAD: wait for one more byte, but
         not for long. */
      if(len == 1 && buf[0] == 'H') {
        ssize_t more = recv_until(c.fd, buf + 1, HEADER_MAX - 2,
                                  now_ms() + RAW_TAIL_MS);

        if(more > 0) {
          len += (size_t)more;
          buf[len] = 0;
        }
      }
      if(buf[0] == 'h' ||
         (buf[0] == 'H' && (len == 1 || buf[1] == 'T' || buf[1] == 't'))) {
        serve_raw(c.fd, buf, len, HEADER_MAX);
      } else {
        serve_http(c.fd, buf, len, c.local);
      }
      break;
    }
  }

  /* Close gently: unread input would turn the close into a reset that can
     destroy the last reply before the client reads it. */
  shutdown(c.fd, SHUT_WR);
  if(buf) {
    int64_t until = now_ms() + 2000;

    while(recv_until(c.fd, buf, HEADER_MAX, now_ms() + 300 < until ?
                     now_ms() + 300 : until) > 0) {
    }
  }
  free(buf);
  close(c.fd);
  pthread_mutex_lock(&g_conns_lock);
  g_conns--;
  if(!c.local) {
    g_conns_lan--;
  }
  pthread_mutex_unlock(&g_conns_lock);
  return NULL;
}

void
server_handle(int fd) {
  pthread_attr_t attr;
  pthread_t tid;
  conn_t *c = NULL;
  int local = is_local(fd);
  int busy, failed;

  pthread_mutex_lock(&g_conns_lock);
  busy = g_conns >= CONNS_MAX || (!local && g_conns_lan >= CONNS_LAN_MAX);
  if(!busy) {
    g_conns++;
    if(!local) {
      g_conns_lan++;
    }
  }
  pthread_mutex_unlock(&g_conns_lock);

  if(busy) {
    /* Never block the accept loop on a slow client. */
    static const char full[] =
      "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\n"
      "Connection: close\r\n\r\n";

    send(fd, full, sizeof(full) - 1, MSG_DONTWAIT);
    close(fd);
    return;
  }
  if((c=malloc(sizeof(*c)))) {
    c->fd = fd;
    c->local = local;
  }
  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, THREAD_STACK);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  failed = !c || pthread_create(&tid, &attr, conn_main, c);
  pthread_attr_destroy(&attr);
  if(failed) {
    free(c);
    pthread_mutex_lock(&g_conns_lock);
    g_conns--;
    if(!local) {
      g_conns_lan--;
    }
    pthread_mutex_unlock(&g_conns_lock);
    close(fd);
  }
}
