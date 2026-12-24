/* blep: install PKG files on a jailbroken PS5 from a link.

   Runs in the background like an ELF loader and listens on port 2537
   (BLEP on a phone keypad).
   Each link it receives is handed to the console's own installer, which
   downloads the package, shows it under Downloads and installs it.

   Sending blep again while it runs: the same version reports that it is
   already running; a different version asks the running one to exit and
   takes its place.

   Copyright (C) 2026 Kemal Sanlı

   This program is free software; you can redistribute it and/or modify it
   under the terms of the GNU General Public License as published by the
   Free Software Foundation; either version 3, or (at your option) any
   later version.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; see the file LICENSE. If not, see
   <http://www.gnu.org/licenses/>.  */

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>

#include "browser.h"
#include "clock.h"
#include "debrid.h"
#include "jobs.h"
#include "journal.h"
#include "library.h"
#include "platform.h"
#include "server.h"
#include "tile.h"
#include "tls.h"
#include "util.h"
#include "version.h"


static int
listen_on(int port) {
  struct sockaddr_in sa;
  int fd, one = 1;

  if((fd=socket(AF_INET, SOCK_STREAM, 0)) < 0) {
    return -1;
  }
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  memset(&sa, 0, sizeof(sa));
  sa.sin_family = AF_INET;
  sa.sin_addr.s_addr = htonl(INADDR_ANY);
  sa.sin_port = htons((uint16_t)port);
  if(bind(fd, (struct sockaddr *)&sa, sizeof(sa)) || listen(fd, 16)) {
    int saved = errno;

    close(fd);
    errno = saved;
    return -1;
  }
  return fd;
}

/* Sends one request to the blep already on this port; the response is
   copied into out. Returns 0 on success. */
static int
ask_running(int port, const char *request, char *out, size_t outsz) {
  struct sockaddr_in sa;
  struct timeval tv = { 3, 0 };
  size_t len = 0;
  ssize_t n;
  int fd;

  out[0] = 0;
  if((fd=socket(AF_INET, SOCK_STREAM, 0)) < 0) {
    return -1;
  }
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
  memset(&sa, 0, sizeof(sa));
  sa.sin_family = AF_INET;
  sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  sa.sin_port = htons((uint16_t)port);
  if(connect(fd, (struct sockaddr *)&sa, sizeof(sa)) ||
     send(fd, request, strlen(request), 0) != (ssize_t)strlen(request)) {
    close(fd);
    return -1;
  }
  while(len + 1 < outsz && (n=recv(fd, out + len, outsz - 1 - len, 0)) > 0) {
    len += (size_t)n;
  }
  out[len] = 0;
  close(fd);
  return len ? 0 : -1;
}

static void
pid_file_path(int port, char *out, size_t outsz) {
  snprintf(out, outsz, "%s/blep-%d.pid", platform_state_dir(), port);
}

/* Records this process, so a later blep can stop it if it hangs. The
   start time tells it apart from an unrelated process with a reused pid. */
static void
write_pid_file(int port) {
  char path[256], tmp[300], line[64];
  int64_t start;
  int fd, n, ok;

  if(platform_process_start(getpid(), &start)) {
    return;
  }
  pid_file_path(port, path, sizeof(path));
  snprintf(tmp, sizeof(tmp), "%s.%d", path, (int)getpid());
  n = snprintf(line, sizeof(line), "%d %lld\n", (int)getpid(),
               (long long)start);
  if((fd=open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644)) < 0) {
    return;
  }
  ok = write(fd, line, (size_t)n) == n;
  ok = !close(fd) && ok;
  if(!ok || rename(tmp, path)) {
    unlink(tmp);
  }
}

/* Stops the blep recorded in the pid file. Returns 0 when it did. */
static int
kill_recorded(int port) {
  char path[256], line[64];
  long long start;
  int64_t now_start;
  ssize_t n;
  int fd, pid;

  pid_file_path(port, path, sizeof(path));
  if((fd=open(path, O_RDONLY)) < 0) {
    return -1;
  }
  n = read(fd, line, sizeof(line) - 1);
  close(fd);
  if(n <= 0) {
    return -1;
  }
  line[n] = 0;
  if(sscanf(line, "%d %lld", &pid, &start) != 2 || pid <= 1 ||
     pid == getpid() || platform_process_start(pid, &now_start) ||
     now_start != start) {
    return -1;
  }
  platform_log("stopping the unresponsive blep (pid %d)", pid);
  return kill(pid, SIGKILL);
}

/* The port is taken. Returns the listening socket once this instance may
   run, or -1 when it should exit. */
static int
take_over(int port) {
  char reply[1024];
  int i, fd;

  if(!ask_running(port, "GET /api HTTP/1.0\r\n\r\n", reply, sizeof(reply)) &&
     strstr(reply, "\"name\":\"blep\"")) {
    if(strstr(reply, "\"version\":\"" BLEP_VERSION "\"")) {
      platform_notify("blep " BLEP_VERSION " is already running");
      return -1;
    }
    ask_running(port, "POST /api/quit HTTP/1.0\r\nX-Blep-Quit: 1\r\n"
                "Content-Length: 0\r\n\r\n", reply, sizeof(reply));
  } else if(kill_recorded(port)) {
    /* No blep answered, and none is recorded: another program. */
    platform_notify("blep: port %d is used by another program", port);
    return -1;
  }

  for(i = 0; i < 50; i++) {
    usleep(100 * 1000);
    if((fd=listen_on(port)) >= 0) {
      platform_log("took over port %d", port);
      return fd;
    }
  }
  platform_notify("blep: the running version did not exit");
  return -1;
}

int
main(int argc, char **argv) {
  int port = BLEP_PORT;
  char address[64];
  int fd, failures = 0;

#ifdef BLEP_HOST
  if(argc > 1) {
    port = atoi(argv[1]);
  }
#else
  (void)argc;
  (void)argv;
#endif

  signal(SIGPIPE, SIG_IGN);
  platform_init();

  if((fd=listen_on(port)) < 0) {
    if(errno != EADDRINUSE) {
      platform_notify("blep: cannot listen on port %d (errno %d)", port,
                      errno);
      return 1;
    }
    if((fd=take_over(port)) < 0) {
      return 1;   /* take_over said why */
    }
  }
  write_pid_file(port);
  journal_start();
  debrid_init();
  /* Before anything is accepted: whether blep's TLS client can be used is
     settled by the console alone, never by a server (it logs the result). */
  tls_ready(NULL, 0);
  if(jobs_start(port)) {
    platform_notify("blep: cannot start");
    journal_end("its threads could not be started");
    return 1;
  }
  /* The clock's first check comes a moment after the ready notice below.
     blep works without it, so a failure is only logged. */
  if(clock_start()) {
    platform_log("clock: its thread could not be started");
  }
  browser_init();
  tile_init(port);
  library_init();

  if(lan_address(address, sizeof(address))) {
    snprintf(address, sizeof(address), "this console");
  }
  platform_notify("blep " BLEP_VERSION " ready: http://%s:%d", address,
                  port);

  /* After rest mode the socket can stop accepting; it is reopened. A newer
     version stops this one through POST /api/quit (see server.c). */
  for(;;) {
    int client = accept(fd, NULL, NULL);

    if(client >= 0) {
      failures = 0;
      server_handle(client);
      continue;
    }
    if(errno == EINTR || errno == ECONNABORTED) {
      continue;
    }
    platform_log("accept failed (errno %d)", errno);
    journal("accept failed (errno %d)", errno);
    if(++failures < 5) {
      usleep(200 * 1000);
      continue;
    }
    close(fd);
    for(int tries = 0; (fd=listen_on(port)) < 0; tries++) {
      if(tries == 5) {
        platform_notify("blep: cannot listen on port %d again (errno %d)",
                        port, errno);
      }
      sleep(2);
    }
    platform_log("listening again on port %d", port);
    journal("listening again on port %d", port);
    failures = 0;
  }
}
