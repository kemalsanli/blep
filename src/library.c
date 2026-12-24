/* blep - library: see library.h.

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include "http.h"
#include "jobs.h"
#include "library.h"
#include "listing.h"
#include "platform.h"

#define BODY_MAX     (4 * 1024 * 1024)  /* of a server's list that is read */
#define TEXT_MAX     (1024 * 1024)      /* of names and addresses kept of it */
#define ENTRIES_MAX  5000
#define PATH_LEN_MAX 1500
#define ASKING_MAX   3                  /* questions to the server at a time */
#define TITLES_MAX   2                  /* of which are for single packages: a
                                           folder still opens meanwhile */
#define ROOM_MS      6000               /* how long one waits for its turn */
#define TITLE_MS     4000               /* for what a package says of itself */

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_url[HTTP_URL_MAX];        /* ends in / or .json; "": none */
static char g_name[LIBRARY_NAME_MAX];
static int g_asking;

typedef struct item {
  int kind;
  size_t url, name, title, icon;        /* where they start in text */
  uint64_t size;
} item_t;

typedef struct list {
  char *text;
  size_t len, cap;
  item_t *items;
  int count, room;
  int folders, packages;
  int cut;                              /* there is more than fits */
} list_t;


/* ---- the setting --------------------------------------------------------- */

static void
settings_path(char *out, size_t outsz) {
  snprintf(out, outsz, "%s/library", platform_state_dir());
}

/* The address on the first line, the name on the second. */
static int
save(const char *url, const char *name) {
  char path[512], tmp[520], text[HTTP_URL_MAX + LIBRARY_NAME_MAX + 4];
  int fd, ok, n;

  settings_path(path, sizeof(path));
  if(!url[0]) {
    return unlink(path) && !access(path, F_OK) ? -1 : 0;
  }
  n = snprintf(text, sizeof(text), "%s\n%s\n", url, name);
  snprintf(tmp, sizeof(tmp), "%s.new", path);
  unlink(tmp);
  if((fd=open(tmp, O_WRONLY | O_CREAT | O_EXCL, 0600)) < 0) {
    return -1;
  }
  ok = write(fd, text, (size_t)n) == n && !fsync(fd);
  ok = !close(fd) && ok;
  if(!ok || rename(tmp, path)) {
    unlink(tmp);
    return -1;
  }
  return 0;
}

static int
is_json_file(const char *url) {
  size_t n = strlen(url);

  return n > 5 && !strcasecmp(url + n - 5, ".json");
}

/* http://nas/ has a slash after its host, http://nas.json has none. */
static int
has_path(const char *url) {
  const char *host = strstr(url, "://");

  return host && strchr(host + 3, '/');
}

static int
usable(const char *url) {
  size_t n = strlen(url);
  http_url_t u;

  return n && !http_url_split(url, &u) && !strpbrk(url, "?#") &&
         has_path(url) && (url[n - 1] == '/' || is_json_file(url));
}

void
library_init(void) {
  char path[512], text[HTTP_URL_MAX + LIBRARY_NAME_MAX + 4], *name, *end;
  ssize_t n;
  int fd;

  settings_path(path, sizeof(path));
  if((fd=open(path, O_RDONLY)) < 0) {
    return;
  }
  n = read(fd, text, sizeof(text) - 1);
  close(fd);
  if(n <= 0) {
    return;
  }
  text[n] = 0;
  if(!(name=strchr(text, '\n')) || !(end=strchr(name + 1, '\n'))) {
    return;
  }
  *name++ = 0;
  *end = 0;
  if(!usable(text) || !name[0]) {
    platform_log("library: the saved address is not usable");
    return;
  }
  utf8_clean(name);
  pthread_mutex_lock(&g_lock);
  snprintf(g_url, sizeof(g_url), "%s", text);
  snprintf(g_name, sizeof(g_name), "%s", name);
  pthread_mutex_unlock(&g_lock);
}

void
library_json(sbuf_t *sb) {
  pthread_mutex_lock(&g_lock);
  sb_printf(sb, "\"set\":%s", g_url[0] ? "true" : "false");
  if(g_url[0]) {
    sb_printf(sb, ",\"url\":\"");
    sb_json(sb, g_url);
    sb_printf(sb, "\",\"name\":\"");
    sb_json(sb, g_name);
    sb_printf(sb, "\"");
  }
  pthread_mutex_unlock(&g_lock);
}

void
library_name(char out[LIBRARY_NAME_MAX]) {
  pthread_mutex_lock(&g_lock);
  snprintf(out, LIBRARY_NAME_MAX, "%s", g_name);
  pthread_mutex_unlock(&g_lock);
}


/* ---- one list ------------------------------------------------------------ */

/* Keeps a copy of s; where it starts goes to *at. */
static int
keep_text(list_t *l, const char *s, size_t *at) {
  size_t n = strlen(s) + 1;

  if(l->len + n > TEXT_MAX) {
    return -1;
  }
  if(l->len + n > l->cap) {
    size_t cap = l->cap ? l->cap * 2 : 16384;
    char *text;

    while(cap < l->len + n) {
      cap *= 2;
    }
    if(!(text=realloc(l->text, cap))) {
      return -1;
    }
    l->text = text;
    l->cap = cap;
  }
  memcpy(l->text + l->len, s, n);
  *at = l->len;
  l->len += n;
  return 0;
}

static int
keep_entry(const listing_entry_t *e, void *ctx) {
  list_t *l = ctx;
  item_t *it;

  if(l->count >= ENTRIES_MAX) {
    l->cut = 1;
    return 1;
  }
  if(l->count == l->room) {
    int room = l->room ? l->room * 2 : 64;
    item_t *items;

    if(!(items=realloc(l->items, (size_t)room * sizeof(*items)))) {
      l->cut = 1;
      return 1;
    }
    l->items = items;
    l->room = room;
  }
  if(e->kind != LISTING_FOLDER && jobs_link_is_self(e->url)) {
    return 0;                /* blep's own addresses do things when asked */
  }
  it = &l->items[l->count];
  it->kind = e->kind;
  it->size = e->size;
  if(keep_text(l, e->url, &it->url) || keep_text(l, e->name, &it->name) ||
     keep_text(l, e->title, &it->title) ||
     keep_text(l, jobs_link_is_self(e->icon) ? "" : e->icon, &it->icon)) {
    l->cut = 1;
    return 1;
  }
  l->count++;
  l->folders += e->kind == LISTING_FOLDER;
  l->packages += e->kind == LISTING_PACKAGE;
  return 0;
}

static void
list_free(list_t *l) {
  free(l->text);
  free(l->items);
  memset(l, 0, sizeof(*l));
}

/* How long a name is without its extension. */
static size_t
stem(const char *name) {
  const char *dot = strrchr(name, '.');

  return dot ? (size_t)(dot - name) : strlen(name);
}

typedef struct image {
  const char *name;
  size_t url;
} image_t;

/* For sorting images by their names without the extension. */
static int
by_stem(const void *a, const void *b) {
  const char *x = ((const image_t *)a)->name;
  const char *y = ((const image_t *)b)->name;
  size_t n = stem(x), m = stem(y);
  int c = strncasecmp(x, y, n < m ? n : m);

  return c ? c : n < m ? -1 : n > m;
}

/* "Game.png" is the cover of "Game.pkg" in the same folder. */
static void
find_covers(list_t *l) {
  image_t *images;
  int i, n = 0;

  if(!(images=malloc(((size_t)l->count + 1) * sizeof(*images)))) {
    return;
  }
  for(i = 0; i < l->count; i++) {
    if(l->items[i].kind == LISTING_IMAGE) {
      images[n].name = l->text + l->items[i].name;
      images[n++].url = l->items[i].url;
    }
  }
  qsort(images, (size_t)n, sizeof(*images), by_stem);
  for(i = 0; i < l->count && n; i++) {
    item_t *it = &l->items[i];
    image_t key = { l->text + it->name, 0 }, *cover;

    if(it->kind == LISTING_PACKAGE && !l->text[it->icon] &&
       (cover=bsearch(&key, images, (size_t)n, sizeof(*images), by_stem))) {
      it->icon = cover->url;
    }
  }
  free(images);
}

/* The reason for people when a server's answer is no list. */
static void
say_status(int status, char *err, size_t errsz) {
  if(status == 401 || status == 407) {
    snprintf(err, errsz, "the file server asks for a password, which blep "
             "cannot give; let this folder be read without one");
  } else if(status == 403) {
    snprintf(err, errsz, "the file server does not show its folders (HTTP "
             "403); switch its directory listing on");
  } else if(status == 404) {
    snprintf(err, errsz, "the file server has no such folder (HTTP 404)");
  } else {
    snprintf(err, errsz, "the file server answered HTTP %d", status);
  }
}

/* Asks for the list at url. from gets the address that answered. Returns 0,
   or -1 with the reason in err. */
static int
ask(const char *url, list_t *l, char from[HTTP_URL_MAX], char *err,
    size_t errsz) {
  http_opts_t opts = { .connect_ms = 6000, .io_ms = 10000, .total_ms = 25000,
                       .max_redirects = 3, .same_host = 1 };
  http_answer_t a;
  char why[256], *body = NULL;
  size_t len = 0, cap = 0;
  http_t *h;
  long n = 0;
  int rc = -1;

  memset(l, 0, sizeof(*l));
  if(!(h=http_new(&opts))) {
    snprintf(err, errsz, "out of memory");
    return -1;
  }
  /* Servers that can answer with JSON do so for this. */
  if(http_request(h, "GET", url, NULL,
                  "Accept: application/json, */*;q=0.5", NULL, &a, why,
                  sizeof(why))) {
    snprintf(err, errsz, "the file server cannot be reached: %s", why);
  } else if(a.status != 200) {
    say_status(a.status, err, errsz);
  } else if(a.encoded) {
    snprintf(err, errsz, "the file server sent its list compressed");
  } else {
    rc = 0;
  }
  while(!rc && len < BODY_MAX) {
    if(len == cap) {
      char *more = realloc(body, cap = cap ? cap * 2 : 65536);

      if(!more) {
        snprintf(err, errsz, "out of memory");
        rc = -1;
        break;
      }
      body = more;
    }
    if((n=http_read(h, body + len, cap - len)) <= 0) {
      break;
    }
    len += (size_t)n;
  }
  http_close(h);
  if(!rc && n < 0) {
    snprintf(err, errsz, "the file server's list was cut off");
    rc = -1;
  }
  if(!rc) {
    snprintf(from, HTTP_URL_MAX, "%s", a.url);
    from[strcspn(from, "?#")] = 0;
    l->cut = len >= BODY_MAX;
    listing_parse(from, body ? body : "", len, keep_entry, l);
    find_covers(l);
  }
  free(body);
  return rc;
}

/* Only so many at a time: each can hold some megabytes. Waits for a turn. */
static int
begin_asking(int most, char *err, size_t errsz) {
  int64_t end = now_ms() + ROOM_MS;
  int ok;

  for(;;) {
    pthread_mutex_lock(&g_lock);
    if((ok=g_asking < most)) {
      g_asking++;
    }
    pthread_mutex_unlock(&g_lock);
    if(ok || now_ms() >= end) {
      break;
    }
    usleep(50 * 1000);
  }
  if(!ok) {
    snprintf(err, errsz, "blep is still waiting for the file server; try "
             "again in a moment");
  }
  return ok ? 0 : -1;
}

static void
end_asking(void) {
  pthread_mutex_lock(&g_lock);
  g_asking--;
  pthread_mutex_unlock(&g_lock);
}


/* ---- for the API --------------------------------------------------------- */

/* What the owner typed, as an address: "nas.local/games" is
   http://nas.local/games/. 0, or -1 with the reason in err. */
static int
clean_address(const char *typed, char out[HTTP_URL_MAX], char *err,
              size_t errsz) {
  char link[HTTP_URL_MAX * 3 + 16], text[HTTP_URL_MAX];
  size_t n;
  http_url_t u;

  snprintf(text, sizeof(text), "%s", typed);
  if(!strncasecmp(text, "smb:", 4) || !strncmp(text, "\\\\", 2) ||
     !strncasecmp(text, "nfs:", 4) || !strncasecmp(text, "ftp:", 4) ||
     !strncasecmp(text, "file:", 5)) {
    snprintf(err, errsz, "blep reads http:// and https:// file servers only; "
             "switch the web server of your NAS on");
    return -1;
  }
  snprintf(link, sizeof(link), "%s", strstr(text, "://") ? "" : "http://");
  link_encode(text, link + strlen(link), sizeof(link) - strlen(link));
  link[strcspn(link, "?#")] = 0;
  n = strlen(link);
  if(n && (!has_path(link) || (link[n - 1] != '/' && !is_json_file(link)))) {
    link[n++] = '/';
    link[n] = 0;
  }
  if(memchr(link, '@', strcspn(link, "/") + 2 +
            strcspn(link + strcspn(link, "/") + 2, "/"))) {
    snprintf(err, errsz, "an address with a password in it is not possible "
             "yet; let this folder be read without one");
    return -1;
  }
  if(n >= HTTP_URL_MAX || http_url_split(link, &u)) {
    snprintf(err, errsz, "that is not the address of a file server, such as "
             "http://192.168.1.10/games/");
    return -1;
  }
  snprintf(out, HTTP_URL_MAX, "%s", link);
  return 0;
}

int
library_set(const char *url, const char *name, int *folders, int *packages,
            char *err, size_t errsz) {
  char address[HTTP_URL_MAX], from[HTTP_URL_MAX], label[LIBRARY_NAME_MAX], *c;
  http_url_t u;
  list_t l;
  int rc;

  *folders = *packages = 0;
  if(!url[0]) {
    pthread_mutex_lock(&g_lock);
    if(!(rc=save("", ""))) {
      g_url[0] = g_name[0] = 0;
    }
    pthread_mutex_unlock(&g_lock);
    if(rc) {
      snprintf(err, errsz, "cannot save the setting on the console");
    }
    return rc ? 500 : 0;
  }
  if(clean_address(url, address, err, errsz)) {
    return 400;
  }
  if(begin_asking(ASKING_MAX, err, errsz)) {
    return 503;
  }
  rc = ask(address, &l, from, err, errsz);
  end_asking();
  if(rc) {
    return 502;
  }
  *folders = l.folders;
  *packages = l.packages;
  list_free(&l);
  if(!usable(from)) {        /* it led to a page, not to a folder */
    snprintf(err, errsz, "that address is a page, not a folder");
    return 400;
  }
  if(http_url_split(from, &u)) {
    return 400;
  }
  snprintf(label, sizeof(label), "%s", name);
  utf8_clean(label);
  for(c = label; *c; c++) {  /* it is one line of a file */
    if((unsigned char)*c < 0x20 || *c == 0x7f) {
      *c = ' ';
    }
  }
  if(!label[0]) {
    /* files.example is "files"; an address of numbers stays whole. */
    snprintf(label, sizeof(label), "%s", u.host);
    if(strspn(label, "0123456789.") != strlen(label) && !u.ipv6) {
      label[strcspn(label, ".")] = 0;
    }
  }
  pthread_mutex_lock(&g_lock);
  if(!(rc=save(from, label))) {
    snprintf(g_url, sizeof(g_url), "%s", from);
    snprintf(g_name, sizeof(g_name), "%s", label);
  }
  pthread_mutex_unlock(&g_lock);
  if(rc) {
    snprintf(err, errsz, "cannot save the setting on the console");
  } else {
    platform_log("library: %s", from);
  }
  return rc ? 500 : 0;
}

/* 1 for a path that a list can have given: parts that are no dots, no empty
   ones, and a folder or a .json file at its end. */
static int
path_ok(const char *path) {
  const char *p = path;
  size_t n = strlen(path);

  if(!n) {
    return 1;
  }
  if(n > PATH_LEN_MAX || (path[n - 1] != '/' && !is_json_file(path))) {
    return 0;
  }
  for(size_t i = 0; i < n; i++) {
    unsigned char c = (unsigned char)path[i];

    if(c <= 0x20 || c >= 0x7F || strchr("?#\\", c)) {
      return 0;
    }
  }
  while(*p) {
    char part[8];

    n = strcspn(p, "/");
    url_decode(p, n < 16 ? n : 16, part, sizeof(part), 0);
    if(!n || !strcmp(part, ".") || !strcmp(part, "..")) {
      return 0;
    }
    p += n + (p[n] == '/');
  }
  return 1;
}

/* Folders first: they are few, and the way to the rest. */
static void
list_json(sbuf_t *sb, const list_t *l, const char *name, const char *path,
          const char *from) {
  const char *slash = strrchr(path, '/');
  char folder[HTTP_URL_MAX];
  int kind, i, n;

  snprintf(folder, sizeof(folder), "%.*s",
           slash ? (int)(slash + 1 - path) : 0, path);
  sb_printf(sb, "{\"ok\":true,\"name\":\"");
  sb_json(sb, name);
  sb_printf(sb, "\",\"path\":\"");
  sb_json(sb, path);
  sb_printf(sb, "\"");
  for(kind = LISTING_FOLDER; kind <= LISTING_PACKAGE; kind++) {
    sb_printf(sb, ",\"%s\":[", kind == LISTING_FOLDER ? "folders" :
              "packages");
    for(i = n = 0; i < l->count; i++) {
      const item_t *it = &l->items[i];
      const char *below;

      if(it->kind != kind) {
        continue;
      }
      sb_printf(sb, "%s{\"name\":\"", n++ ? "," : "");
      sb_json(sb, l->text + it->name);
      if(kind == LISTING_FOLDER) {
        below = listing_below(from, l->text + it->url);
        sb_printf(sb, "\",\"path\":\"");
        sb_json(sb, folder);
        sb_json(sb, below ? below : "");
      } else {
        sb_printf(sb, "\",\"url\":\"");
        sb_json(sb, l->text + it->url);
        if(it->size) {
          sb_printf(sb, "\",\"size\":%llu", (unsigned long long)it->size);
        }
        if(l->text[it->icon]) {
          sb_printf(sb, "%s,\"icon\":\"", it->size ? "" : "\"");
          sb_json(sb, l->text + it->icon);
        }
      }
      if(kind == LISTING_FOLDER || !it->size || l->text[it->icon]) {
        sb_printf(sb, "\"");
      }
      if(l->text[it->title]) {
        sb_printf(sb, ",\"title\":\"");
        sb_json(sb, l->text + it->title);
        sb_printf(sb, "\"");
      }
      sb_printf(sb, "}");
    }
    sb_printf(sb, "]");
  }
  sb_printf(sb, ",\"truncated\":%s}", l->cut ? "true" : "false");
}

int
library_list(const char *path, char **json, size_t *len, char *err,
             size_t errsz) {
  char url[HTTP_URL_MAX * 2], from[HTTP_URL_MAX], name[LIBRARY_NAME_MAX];
  const char *below;
  size_t cap;
  sbuf_t sb;
  list_t l;
  int rc;

  pthread_mutex_lock(&g_lock);
  snprintf(url, sizeof(url), "%s", g_url);
  snprintf(name, sizeof(name), "%s", g_name);
  pthread_mutex_unlock(&g_lock);
  if(!url[0]) {
    snprintf(err, errsz, "no file server is set");
    return 404;
  }
  if(!path_ok(path)) {
    snprintf(err, errsz, "that is not a folder of the file server");
    return 400;
  }
  if(path[0]) {              /* after the last slash: the address can be a
                                .json file */
    char *slash = strrchr(url, '/');

    if(strlen(url) + strlen(path) >= HTTP_URL_MAX) {
      snprintf(err, errsz, "that folder's address is too long");
      return 400;
    }
    snprintf(slash + 1, sizeof(url) - (size_t)(slash + 1 - url), "%s", path);
  }
  if(begin_asking(ASKING_MAX, err, errsz)) {
    return 503;
  }
  rc = ask(url, &l, from, err, errsz);
  below = rc ? NULL : listing_below(url, from);
  if(!rc && (!below || strchr(below, '/'))) {
    /* Not where this folder is: it would show another place under its
       name. */
    snprintf(err, errsz, "the file server led to another address");
    list_free(&l);
    rc = -1;
  }
  if(!rc) {
    /* In JSON a byte takes six at most; the rest of an entry is short. The
       folder's own path comes before each of its folders. */
    cap = l.len * 6 + (size_t)l.count * 80 +
          (size_t)l.folders * strlen(path) * 6 + strlen(path) * 6 + 1024;
    if((*json=malloc(cap))) {
      sb_init(&sb, *json, cap);
      list_json(&sb, &l, name, path, from);
      *len = sb.len;
    }
    if(!*json || sb.full) {
      free(*json);
      *json = NULL;
      snprintf(err, errsz, "out of memory");
      rc = -1;
    }
    list_free(&l);
  }
  end_asking();
  return rc ? 502 : 0;
}

int
library_title(const char *url, int want_icon, title_t *t, char *err,
              size_t errsz) {
  char base[HTTP_URL_MAX];
  http_url_t server, u;
  int rc;

  pthread_mutex_lock(&g_lock);
  snprintf(base, sizeof(base), "%s", g_url);
  pthread_mutex_unlock(&g_lock);
  if(!base[0]) {
    snprintf(err, errsz, "no file server is set");
    return 404;
  }
  if(http_url_split(url, &u) || http_url_split(base, &server) ||
     strcasecmp(u.host, server.host) || jobs_link_is_self(url)) {
    snprintf(err, errsz, "that is not a package of the file server");
    return 400;
  }
  if(begin_asking(TITLES_MAX, err, errsz)) {
    return 503;
  }
  rc = title_read(url, want_icon, TITLE_MS, 1, NULL, t);
  end_asking();
  if(rc) {
    snprintf(err, errsz, "the package does not say what it is");
  }
  return rc ? LIBRARY_SILENT : 0;
}
