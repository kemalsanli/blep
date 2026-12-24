/* blep - browser: the thread and the setting; see browser.h.

   The thread sleeps for good while the switch is off. While it is on it
   looks for new web processes 10 times a second, which takes about 0.1 ms
   each time on firmware 4.03.

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "browser.h"
#include "jobs.h"
#include "platform.h"
#include "stackfix.h"
#include "util.h"

static pthread_mutex_t g_set_lock = PTHREAD_MUTEX_INITIALIZER;  /* one set at a time */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;      /* g_fix */
static pthread_cond_t g_wake = PTHREAD_COND_INITIALIZER;
static stackfix_t g_fix;
static int g_save_off;    /* "off" is still to be saved (under g_lock) */
static int g_needed;
static int g_running;     /* the thread was started (under g_set_lock) */


static void
settings_path(char *out, size_t outsz) {
  snprintf(out, outsz, "%s/browser", platform_state_dir());
}

static int
saved_on(void) {
  char path[512], word[8] = "";
  ssize_t n;
  int fd;

  settings_path(path, sizeof(path));
  if((fd=open(path, O_RDONLY)) < 0) {
    return 0;
  }
  n = read(fd, word, sizeof(word) - 1);
  close(fd);
  return n >= 2 && !strncmp(word, "on", 2);
}

/* On is a file that says so; off is no file. */
static int
save(int on) {
  char path[512], tmp[520];
  int fd, ok;

  settings_path(path, sizeof(path));
  if(!on) {
    return unlink(path) && !access(path, F_OK) ? -1 : 0;
  }
  snprintf(tmp, sizeof(tmp), "%s.new", path);
  unlink(tmp);
  if((fd=open(tmp, O_WRONLY | O_CREAT | O_EXCL, 0644)) < 0) {
    return -1;
  }
  ok = write(fd, "on\n", 3) == 3 && !fsync(fd);
  ok = !close(fd) && ok;
  if(!ok || rename(tmp, path)) {
    unlink(tmp);
    return -1;
  }
  return 0;
}

/* Logs what changed since the last time. Call with g_lock held. */
static void
log_changes(void) {
  static unsigned fixed, refixed, unsupported, failed;
  static int list_errors;

  if(g_fix.fixed != fixed || g_fix.refixed != refixed ||
     g_fix.unsupported != unsupported || g_fix.failed != failed) {
    platform_log("browser: engine %s: %u changed, %u again, %u unsupported, "
                 "%u failed", g_fix.firmware ? g_fix.firmware : "unknown",
                 g_fix.fixed, g_fix.refixed, g_fix.unsupported,
                 g_fix.failed);
  }
  if(g_fix.list_errors && !list_errors) {
    platform_log("browser: the processes cannot be listed");
  }
  fixed = g_fix.fixed;
  refixed = g_fix.refixed;
  unsupported = g_fix.unsupported;
  failed = g_fix.failed;
  list_errors = g_fix.list_errors;
}

static void *
browser_main(void *arg) {
  pthread_mutex_lock(&g_lock);
  for(;;) {
    int wait;

    if(!g_fix.on && !g_fix.count) {
      if(g_save_off) {
        g_save_off = 0;
        platform_log("browser: the open pages are as shipped again%s",
                     save(0) ? ", but that cannot be saved" : "");
      }
      pthread_cond_wait(&g_wake, &g_lock);
      continue;
    }
    wait = stackfix_tick(&g_fix, now_ms());
    log_changes();
    pthread_mutex_unlock(&g_lock);
    usleep(1000 * (useconds_t)wait);
    pthread_mutex_lock(&g_lock);
  }
  return NULL;
}

/* Call with g_set_lock held. */
static int
start_thread(void) {
  pthread_attr_t attr;
  pthread_t tid;
  int rc;

  if(g_running) {
    return 0;
  }
  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, THREAD_STACK);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  rc = pthread_create(&tid, &attr, browser_main, NULL);
  pthread_attr_destroy(&attr);
  g_running = !rc;
  return rc ? -1 : 0;
}

static void
enable(int on, int save_off) {
  pthread_mutex_lock(&g_lock);
  stackfix_enable(&g_fix, on);
  g_save_off = save_off;
  pthread_cond_signal(&g_wake);
  pthread_mutex_unlock(&g_lock);
}

void
browser_init(void) {
  g_needed = platform_browser_needed();
  stackfix_init(&g_fix, platform_browser_ops());
  if(!g_needed || !saved_on()) {
    return;
  }
  pthread_mutex_lock(&g_set_lock);
  if(start_thread()) {
    platform_log("browser: its thread could not be started");
  } else {
    enable(1, 0);
    platform_log("browser: on");
  }
  pthread_mutex_unlock(&g_set_lock);
}

/* Waits until every page has its shipped code again, or for a second. The
   lock is not held in between. If some are left, the thread saves "off"
   when there are none. Returns whether that is so. */
static int
wait_put_back(void) {
  int64_t end = now_ms() + 1000;
  int left;

  do {
    pthread_mutex_lock(&g_lock);
    left = g_fix.count > 0;
    if(left && now_ms() >= end) {
      g_save_off = 1;
      end = 0;
    }
    pthread_mutex_unlock(&g_lock);
    if(left && end) {
      usleep(5 * 1000);
    }
  } while(left && end);
  return left;
}

/* On is saved first, and off when no page has the change any more: a blep
   that ends in between comes back with the switch on and looks after the
   pages. */
int
browser_set(int on, sbuf_t *sb, char *err, size_t errsz) {
  int rc = -1;

  pthread_mutex_lock(&g_set_lock);
  if(on && !g_needed) {
    snprintf(err, errsz, "this firmware's browser does not need it");
  } else if(on && start_thread()) {
    snprintf(err, errsz, "blep could not start a thread for it");
  } else {
    int was, save_off, later = 0;

    pthread_mutex_lock(&g_lock);
    was = g_fix.on;
    save_off = g_save_off;
    g_save_off = 0;
    pthread_mutex_unlock(&g_lock);
    if(!on) {
      enable(0, 0);
      later = wait_put_back();
    }
    if(!later && save(on)) {
      enable(was, save_off);
      snprintf(err, errsz, "cannot save the setting on the console");
    } else {
      if(on) {
        enable(1, 0);
      }
      platform_log("browser: %s", on ? "on" : "off");
      browser_json(sb);
      rc = 0;
    }
  }
  pthread_mutex_unlock(&g_set_lock);
  return rc;
}

/* What GET /api/browser calls "state". Call with g_lock held. */
static const char *
state_name(void) {
  int i, fixed = 0, unsupported = 0, failed = 0;

  if(!g_needed) {
    return "not-needed";
  }
  if(!g_fix.on) {
    return g_fix.count ? "restoring" : "off";
  }
  for(i = 0; i < g_fix.count; i++) {
    fixed += g_fix.procs[i].state == STACKFIX_FIXED;
    unsupported += g_fix.procs[i].state == STACKFIX_UNSUPPORTED;
    failed += g_fix.procs[i].state == STACKFIX_FAILED;
  }
  return failed || g_fix.list_errors ? "failed" :
    unsupported ? "unsupported" : fixed ? "active" : "waiting";
}

void
browser_json(sbuf_t *sb) {
  pthread_mutex_lock(&g_lock);
  sb_printf(sb, "\"needed\":%s,\"on\":%s,\"state\":\"%s\",\"engine\":",
            g_needed ? "true" : "false", g_fix.on ? "true" : "false",
            state_name());
  if(g_fix.firmware) {
    sb_printf(sb, "\"");
    sb_json(sb, g_fix.firmware);
    sb_printf(sb, "\"");
  } else {
    sb_printf(sb, "null");
  }
  sb_printf(sb, ",\"changed\":%u,\"unsupported\":%u,\"failed\":%u",
            g_fix.fixed, g_fix.unsupported, g_fix.failed);
  pthread_mutex_unlock(&g_lock);
}
