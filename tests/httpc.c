/* A command-line client on src/http.c and src/tls.c, for tests/test_tls.py
   (make test builds it as build/host/httpc).

     httpc [options] URL...

   Each URL is asked for in turn on one client, so --keep shows whether a
   connection is used again. One JSON line is printed per request.

     --range R       Range value, e.g. bytes=0-99
     --header H      one more header line
     --form F        POST this form body
     --head          HEAD instead of GET
     --follow N      follow up to N redirects
     --keep          ask for keep-alive
     --rcvbuf N      SO_RCVBUF to ask for
     --connect-ms N, --io-ms N, --total-ms N
     --abort-ms N    call http_abort from another thread after N ms
     --parallel N    N threads, each asking for every URL

     httpc --resolve BASE REFERENCE    prints where a redirect leads
     httpc --split URL                 prints the host as http.c reads it

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <mbedtls/sha256.h>

#include "http.h"
#include "util.h"

static http_opts_t g_opts;
static const char *g_range, *g_header, *g_form, *g_method = "GET";
static int g_abort_ms, g_urls;
static char **g_url;
static pthread_mutex_t g_print = PTHREAD_MUTEX_INITIALIZER;

static void *
abort_later(void *arg) {
  usleep((useconds_t)g_abort_ms * 1000);
  http_abort(arg);
  return NULL;
}

static void *
run(void *arg) {
  static char buf[4][65536];
  char *data = buf[(size_t)arg % 4], line[8192], err[256];
  http_answer_t *a = malloc(sizeof(*a));
  http_t *h = http_new(&g_opts);
  pthread_t killer;
  long failed = 0;
  int i;

  if(!h || !a) {
    return (void *)1;
  }
  if(g_abort_ms && pthread_create(&killer, NULL, abort_later, h)) {
    return (void *)1;
  }
  for(i = 0; i < g_urls; i++) {
    mbedtls_sha256_context sha;
    unsigned char digest[32];
    int64_t start = now_ms();
    uint64_t body = 0;
    long n = 0;
    sbuf_t sb;
    int rc, k;

    /* A private buffer per thread when there are more than four. */
    if((size_t)arg >= 4) {
      data = malloc(65536);
    }
    err[0] = 0;
    rc = http_request(h, g_method, g_url[i], g_range, g_header, g_form, a,
                      err, sizeof(err));
    mbedtls_sha256_init(&sha);
    mbedtls_sha256_starts(&sha, 0);
    while(!rc && (n=http_read(h, data, 65536)) > 0) {
      mbedtls_sha256_update(&sha, (unsigned char *)data, (size_t)n);
      body += (uint64_t)n;
    }
    mbedtls_sha256_finish(&sha, digest);
    mbedtls_sha256_free(&sha);
    if((size_t)arg >= 4) {
      free(data);
    }
    sb_init(&sb, line, sizeof(line));
    sb_printf(&sb, "{\"rc\":%d,\"err\":\"", rc);
    sb_json(&sb, err);
    sb_printf(&sb, "\",\"ms\":%lld", (long long)(now_ms() - start));
    if(!rc) {
      sb_printf(&sb, ",\"status\":%d,\"length\":%lld,\"chunked\":%d,"
                "\"has_range\":%d,\"first\":%llu,\"last\":%llu,"
                "\"has_total\":%d,\"total\":%llu,\"accept_ranges\":%d,"
                "\"keep_alive\":%d,\"encoded\":%d,\"redirects\":%d,"
                "\"reused\":%d,\"connect_ms\":%d,\"rcvbuf\":%d,\"read\":%ld,"
                "\"body\":%llu,\"reusable\":%d,\"body_length\":%lld,"
                "\"sha256\":\"",
                a->status, (long long)a->length, a->chunked, a->has_range,
                (unsigned long long)a->first, (unsigned long long)a->last,
                a->has_total, (unsigned long long)a->total, a->accept_ranges,
                a->keep_alive, a->encoded, a->redirects, a->reused,
                a->connect_ms, a->rcvbuf, n, (unsigned long long)body,
                http_reusable(h), (long long)a->body_length);
      for(k = 0; k < 32; k++) {
        sb_printf(&sb, "%02x", digest[k]);
      }
      sb_printf(&sb, "\",\"etag\":\"");
      sb_json(&sb, a->etag);
      sb_printf(&sb, "\",\"last_modified\":\"");
      sb_json(&sb, a->last_modified);
      sb_printf(&sb, "\",\"location\":\"");
      sb_json(&sb, a->location);
      sb_printf(&sb, "\",\"url\":\"");
      sb_json(&sb, a->url);
      sb_printf(&sb, "\",\"tls\":\"");
      sb_json(&sb, a->tls);
      sb_printf(&sb, "\"");
    }
    sb_printf(&sb, "}");
    pthread_mutex_lock(&g_print);
    puts(line);
    fflush(stdout);
    pthread_mutex_unlock(&g_print);
    failed += rc || n < 0;
  }
  if(g_abort_ms) {
    pthread_join(killer, NULL);
  }
  http_close(h);
  free(a);
  return (void *)failed;
}

int
main(int argc, char **argv) {
  pthread_t threads[64];
  long parallel = 1, failed = 0;
  int i;

  if(argc == 4 && !strcmp(argv[1], "--resolve")) {
    char out[HTTP_URL_MAX];

    if(http_url_resolve(argv[2], argv[3], out, sizeof(out))) {
      puts("(refused)");
    } else {
      puts(out);
    }
    return 0;
  }
  if(argc == 3 && !strcmp(argv[1], "--split")) {
    http_url_t u;

    if(http_url_split(argv[2], &u)) {
      puts("(refused)");
    } else {
      printf("%s %d\n", u.host, u.port);
    }
    return 0;
  }
  for(i = 1; i < argc && !strncmp(argv[i], "--", 2); i++) {
    const char *o = argv[i];
    const char *v = i + 1 < argc ? argv[i + 1] : "";

    if(!strcmp(o, "--head")) {
      g_method = "HEAD";
    } else if(!strcmp(o, "--keep")) {
      g_opts.keep_alive = 1;
    } else if(!strcmp(o, "--range")) {
      g_range = v; i++;
    } else if(!strcmp(o, "--header")) {
      g_header = v; i++;
    } else if(!strcmp(o, "--form")) {
      g_form = v; g_method = "POST"; i++;
    } else if(!strcmp(o, "--follow")) {
      g_opts.max_redirects = atoi(v); i++;
    } else if(!strcmp(o, "--rcvbuf")) {
      g_opts.rcvbuf = atoi(v); i++;
    } else if(!strcmp(o, "--connect-ms")) {
      g_opts.connect_ms = atoi(v); i++;
    } else if(!strcmp(o, "--io-ms")) {
      g_opts.io_ms = atoi(v); i++;
    } else if(!strcmp(o, "--total-ms")) {
      g_opts.total_ms = atoi(v); i++;
    } else if(!strcmp(o, "--abort-ms")) {
      g_abort_ms = atoi(v); i++;
    } else if(!strcmp(o, "--parallel")) {
      parallel = atoi(v); i++;
    } else {
      fprintf(stderr, "unknown option %s\n", o);
      return 2;
    }
  }
  g_url = argv + i;
  g_urls = argc - i;
  if(g_urls < 1 || parallel < 1 || parallel > 64) {
    fprintf(stderr, "usage: httpc [options] URL...\n");
    return 2;
  }
  for(i = 0; i < parallel; i++) {
    if(pthread_create(&threads[i], NULL, run, (void *)(size_t)i)) {
      return 2;
    }
  }
  for(i = 0; i < parallel; i++) {
    void *res;

    pthread_join(threads[i], &res);
    failed += (long)res;
  }
  return failed ? 1 : 0;
}
