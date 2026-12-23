/* blep - tile: see tile.h.

   The way to install an app from a payload comes from ftpsrv's
   install-ps5.c by John Törnblom; the Media category and comparing the
   files before they are written from Payload Manager's app_installer.c by
   itsPLK.

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <sys/stat.h>

#include "journal.h"
#include "platform.h"
#include "tile.h"
#include "util.h"
#include "tile_png.h"
#include "tile_library_png.h"

static const struct {
  const char *id, *path;
  const unsigned char *icon;
  const size_t *icon_size;
} TILES[] = {
  { "BLEP00001", "/", tile_png, &tile_png_size },
  { "BLEP00002", "/library", tile_library_png, &tile_library_png_size }
};

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_port;


void
tile_init(int port) {
  g_port = port;
}

/* The tile's param.json. 65536: the Media tab. The console opens the link
   in its browser. Returns its length. */
static size_t
param(int which, const char *name, char out[1024]) {
  sbuf_t sb;

  sb_init(&sb, out, 1024);
  sb_printf(&sb,
    "{\n"
    "    \"titleId\": \"%s\",\n"
    "    \"applicationCategoryType\": 65536,\n"
    "    \"deeplinkUri\": \"http://127.0.0.1:%d%s\",\n"
    "    \"localizedParameters\": {\n"
    "        \"defaultLanguage\": \"en-US\",\n"
    "        \"en-US\": {\n"
    "            \"titleName\": \"", TILES[which].id, g_port,
    TILES[which].path);
  sb_json(&sb, name);
  sb_printf(&sb, "\"\n"
    "        }\n"
    "    }\n"
    "}\n");
  return sb.len;
}

/* The tile's folder, or what is in it. */
static const char *
in_folder(char out[512], int which, const char *name) {
  snprintf(out, 512, "%s/%s%s", platform_app_dir(), TILES[which].id, name);
  return out;
}

/* 1 when the file at path is there and holds just these bytes. */
static int
holds(const char *path, const unsigned char *data, size_t size) {
  unsigned char buf[4096];
  size_t done = 0;
  ssize_t n;
  int fd;

  if((fd=open(path, O_RDONLY)) < 0) {
    return 0;
  }
  while((n=read(fd, buf, sizeof(buf))) > 0) {
    if((size_t)n > size - done || memcmp(buf, data + done, (size_t)n)) {
      n = -1;
      break;
    }
    done += (size_t)n;
  }
  close(fd);
  return !n && done == size;
}

/* 0644 whatever the umask: the home screen reads it as another user. */
static int
put(const char *path, const unsigned char *data, size_t size) {
  size_t done = 0;
  ssize_t n;
  int fd;

  if((fd=open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644)) < 0) {
    return -1;
  }
  while(done < size) {
    if((n=write(fd, data + done, size - done)) <= 0) {
      close(fd);
      return -1;
    }
    done += (size_t)n;
  }
  fchmod(fd, 0644);
  return close(fd);
}

static int
folder(const char *path) {
  if(mkdir(path, 0755)) {
    return errno == EEXIST ? 0 : -1;
  }
  chmod(path, 0755);
  return 0;
}

int
tile_added(int which, const char *name) {
  char path[512], text[1024];
  size_t n = param(which, name, text);

  return holds(in_folder(path, which, "/sce_sys/param.json"),
               (const unsigned char *)text, n) &&
         holds(in_folder(path, which, "/sce_sys/icon0.png"),
               TILES[which].icon, *TILES[which].icon_size);
}

static int
write_files(int which, const char *name) {
  char path[512], text[1024];
  size_t n = param(which, name, text);

  return folder(in_folder(path, which, "")) ||
         folder(in_folder(path, which, "/sce_sys")) ||
         put(in_folder(path, which, "/sce_sys/icon0.png"),
             TILES[which].icon, *TILES[which].icon_size) ||
         put(in_folder(path, which, "/sce_sys/param.json"),
             (const unsigned char *)text, n) ? -1 : 0;
}

/* Only what this file writes; a folder with anything else in it stays. */
static void
remove_files(int which) {
  char path[512];

  unlink(in_folder(path, which, "/sce_sys/param.json"));
  unlink(in_folder(path, which, "/sce_sys/icon0.png"));
  rmdir(in_folder(path, which, "/sce_sys"));
  rmdir(in_folder(path, which, ""));
}

int
tile_add(int which, const char *name, char *err, size_t errsz) {
  char path[512];
  int rc = -1, was_there, code;

  pthread_mutex_lock(&g_lock);
  was_there = !access(in_folder(path, which, ""), F_OK);
  if(!tile_added(which, name) && write_files(which, name)) {
    snprintf(err, errsz, "the tile's files could not be written: %s",
             strerror(errno));
  } else if((code=platform_app_register(TILES[which].id))) {
    /* Also when the files were there: a tile can be gone without them. */
    snprintf(err, errsz, "the console did not add the tile (0x%08X)",
             (unsigned)code);
  } else {
    rc = 0;
  }
  if(rc && !was_there) {
    remove_files(which);
  }
  pthread_mutex_unlock(&g_lock);
  platform_log("tile %s: %s", TILES[which].id, rc ? err : "in the Media tab");
  if(rc) {
    journal("tile %s: %s", TILES[which].id, err);
  }
  return rc;
}
