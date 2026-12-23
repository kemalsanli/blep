/* blep: the console side of platform.h.

   The installer is the console's own AppInstUtil service. Given a package
   URL it downloads the file with the system downloader, shows it under
   Downloads and installs it. websrv's PKGInstall homebrew by John Törnblom
   (https://github.com/ps5-payload-dev/websrv) shows the call in its
   smallest form. The metadata block is zeroed to 0x70 bytes because newer
   firmware reads past the six pointers, as found by kursadrrr's ps5dl
   (https://github.com/kursadrrr/ps5dl), whose status layout is used here.

   Several layouts here come from other projects and are not confirmed for
   every firmware, so each call gets buffers larger than the struct, and
   the installer's answers are checked before blep believes them.

   The relay's upstream client is the console's libSceHttp, loaded on first
   use: if it is missing, only the relay stops working, not blep. A
   payload does not get the console's list of trusted root certificates, so
   every HTTPS request would fail as "unknown CA" (0x8095F00C). As in Gary
   Riches' PS5_ArtSwap (https://github.com/griches/PS5_ArtSwap), a
   certificate callback accepts that one result and nothing else.
   Measured on firmware 4.03 (2026-12-20, badssl.com): a wrong host name is
   still refused (verify 0x24), but an expired or self-signed certificate
   only reports 0x20 and is accepted. So relayed HTTPS keeps the transfer
   private and checks the host name, but cannot stop an active attacker on
   the path. sceHttpsDisableOption crashes the process, so it is not used.

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#include <ctype.h>
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/user.h>

#include <ps5/kernel.h>
#include <ps5/klog.h>

#include "platform.h"
#include "stackfix_ps5.h"
#include "util.h"
#include "version.h"


/* ---- the SDK's kernel access --------------------------------------------- */

/* ps5-payload-sdk reads and writes kernel memory in several steps that share
   one pipe, so two threads must never do it at once. Its dlopen() and
   dlsym() do it, and so do the functions that reach the browser's processes
   (below): all of them take this lock. */
static pthread_mutex_t g_sdk_lock = PTHREAD_MUTEX_INITIALIZER;

static void *
sdk_dlopen(const char *name, int flags) {
  void *lib;

  pthread_mutex_lock(&g_sdk_lock);
  lib = dlopen(name, flags);
  pthread_mutex_unlock(&g_sdk_lock);
  return lib;
}

static void *
sdk_dlsym(void *lib, const char *name) {
  void *p;

  pthread_mutex_lock(&g_sdk_lock);
  p = dlsym(lib, name);
  pthread_mutex_unlock(&g_sdk_lock);
  return p;
}


/* ---- notifications and log ---------------------------------------------- */

typedef struct notify_request {
  char reserved[45];
  char message[3075];
} notify_request_t;

int sceKernelSendNotificationRequest(int device, notify_request_t *req,
                                     size_t size, int blocking);

void
platform_init(void) {
  mkdir(platform_state_dir(), 0755);
}

void
platform_log(const char *fmt, ...) {
  char buf[1024];
  va_list ap;

  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  klog_printf("[blep] %s\n", buf);
}

void
platform_notify(const char *fmt, ...) {
  notify_request_t req;
  va_list ap;

  memset(&req, 0, sizeof(req));
  va_start(ap, fmt);
  vsnprintf(req.message, sizeof(req.message), fmt, ap);
  va_end(ap);
  klog_printf("[blep] notify: %s\n", req.message);
  sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
}

/* 0x04030001 is 4.03. */
void
platform_firmware(char *out, size_t outsz) {
  uint32_t v = kernel_get_fw_version();

  snprintf(out, outsz, "%x.%02x", (unsigned)(v >> 24),
           (unsigned)(v >> 16 & 0xff));
}

const char *
platform_state_dir(void) {
  return "/data/blep";
}

/* Console storage, and extended storage when it is attached. */
static const char *const SPACE_PATHS[] = {
  "/user", "/mnt/ext0", "/mnt/ext1", NULL
};

int
platform_free_space(uint64_t *free_bytes, uint64_t *total_bytes,
                    char *where, size_t wheresz) {
  int i, found = -1;

  *free_bytes = 0;
  *total_bytes = 0;
  for(i = 0; SPACE_PATHS[i]; i++) {
    struct statvfs sv;
    uint64_t avail;

    struct stat st, parent;
    char up[64];
    uint64_t unit;

    /* An empty mount point reports its parent's disk: skip it. */
    snprintf(up, sizeof(up), "%s/..", SPACE_PATHS[i]);
    if(stat(SPACE_PATHS[i], &st) || (i && !stat(up, &parent) &&
                                      st.st_dev == parent.st_dev)) {
      continue;
    }
    if(statvfs(SPACE_PATHS[i], &sv) || !sv.f_blocks) {
      continue;
    }
    unit = sv.f_frsize ? sv.f_frsize : sv.f_bsize;
    avail = (uint64_t)sv.f_bavail * unit;
    if(found < 0 || avail > *free_bytes) {
      *free_bytes = avail;
      *total_bytes = (uint64_t)sv.f_blocks * unit;
      snprintf(where, wheresz, "%s", SPACE_PATHS[i]);
      found = 0;
    }
  }
  return found;
}

int
platform_process_start(int pid, int64_t *start_us) {
  int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PID, pid };
  /* The console's kinfo_proc is 8 bytes larger than the SDK's (an extra
     field after ki_tid), so the buffer has room; the fields read here come
     before it. */
  union {
    struct kinfo_proc kp;
    uint8_t room[2048];
  } buf;
  int boot_mib[2] = { CTL_KERN, KERN_BOOTTIME };
  struct timeval boot;
  size_t len = sizeof(buf), boot_len = sizeof(boot);

  memset(&buf, 0, sizeof(buf));
  if(sysctl(mib, 4, &buf, &len, NULL, 0) || len < sizeof(buf.kp) ||
     buf.kp.ki_pid != pid || !buf.kp.ki_start.tv_sec ||
     sysctl(boot_mib, 2, &boot, &boot_len, NULL, 0)) {
    return -1;
  }
  /* Counted from the boot: both times move when the clock is set (which
     blep does), their difference does not. Measured on firmware 4.03. */
  *start_us = (int64_t)(buf.kp.ki_start.tv_sec - boot.tv_sec) * 1000000 +
    buf.kp.ki_start.tv_usec - boot.tv_usec;
  return 0;
}


/* ---- installer ---------------------------------------------------------- */

typedef struct pkg_metadata {
  const char *uri;
  const char *ex_uri;
  const char *playgo_scenario_id;
  const char *content_id;
  const char *content_name;
  const char *icon_url;
  uint8_t zero[0x70 - 6 * sizeof(void *)];
} pkg_metadata_t;

_Static_assert(sizeof(pkg_metadata_t) == 0x70, "metadata must be 0x70 bytes");

/* The installer writes the package's content id at the start. */
typedef union pkg_info_buf {
  char content_id[CONTENT_ID_MAX];
  uint8_t room[1024];
} pkg_info_buf_t;

/* The largest layout seen in other projects is 9984 bytes. */
#define PLAYGO_INFO_SIZE 0x4000

typedef struct install_status_raw {
  char status[16];
  char src_type[8];
  uint32_t remain_time;
  uint64_t downloaded_size;
  uint64_t initial_chunk_size;
  uint64_t total_size;
  uint32_t promote_progress;
  int32_t error_code;
  int32_t error_version;
  char error_description[512];
  char error_type[9];
  int32_t local_copy_percent;
  bool is_copy_only;
} install_status_raw_t;

typedef union install_status_buf {
  install_status_raw_t s;
  uint8_t room[4096];
} install_status_buf_t;

int sceAppInstUtilInitialize(void);
int sceAppInstUtilTerminate(void);
int sceAppInstUtilInstallByPackage(pkg_metadata_t *meta, void *info,
                                   void *playgo);
int sceAppInstUtilGetInstallStatus(const char *content_id, void *status);

#define INSTALLER_NOT_INITIALIZED 0x80A31000u

static pthread_mutex_t g_inst_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_inst_ready;

/* Call with g_inst_lock held. */
static int
installer_ready(void) {
  int err;

  if(g_inst_ready) {
    return 0;
  }
  if((err=sceAppInstUtilInitialize())) {
    platform_log("sceAppInstUtilInitialize: 0x%08X", (unsigned)err);
    return err;
  }
  g_inst_ready = 1;
  return 0;
}

/* Call with g_inst_lock held. After rest mode the service connection can
   be gone; a fresh one is tried once. */
static void
installer_reset(void) {
  if(g_inst_ready) {
    sceAppInstUtilTerminate();
    g_inst_ready = 0;
  }
}

int
platform_install(const char *uri, const char *name, const char *icon,
                 char content_id[CONTENT_ID_MAX]) {
  pkg_metadata_t meta;
  pkg_info_buf_t *info;
  void *playgo;
  int err, attempt;

  content_id[0] = 0;
  info = calloc(1, sizeof(*info));
  playgo = calloc(1, PLAYGO_INFO_SIZE);
  if(!info || !playgo) {
    free(info);
    free(playgo);
    return -1;
  }

  pthread_mutex_lock(&g_inst_lock);
  for(attempt = 0; attempt < 2; attempt++) {
    memset(&meta, 0, sizeof(meta));
    memset(info, 0, sizeof(*info));
    memset(playgo, 0, PLAYGO_INFO_SIZE);
    meta.uri = uri;
    meta.ex_uri = "";
    meta.playgo_scenario_id = "";
    meta.content_id = "";
    meta.content_name = name;
    meta.icon_url = icon ? icon : "";

    if(!(err=installer_ready())) {
      err = sceAppInstUtilInstallByPackage(&meta, info, playgo);
    }
    platform_log("install %s -> 0x%08X (attempt %d)", uri, (unsigned)err,
                 attempt + 1);
    /* Only a lost service connection is worth a fresh one; an error about
       the package (0x8099…, 0x80A3…, 0x80B2…) would just repeat. */
    if(!err || (unsigned)err != INSTALLER_NOT_INITIALIZED) {
      break;
    }
    installer_reset();
  }
  pthread_mutex_unlock(&g_inst_lock);

  if(!err) {
    size_t i;

    for(i = 0; i < CONTENT_ID_MAX - 1 && isprint((unsigned char)info->content_id[i]); i++) {
      content_id[i] = info->content_id[i];
    }
    content_id[i] = 0;
    platform_log("content_id %s", content_id);
  }
  free(info);
  free(playgo);
  return err;
}

/* An answer that does not fit the known layout goes to the kernel log as
   hex, once per package, so the layout can be checked on a new firmware. */
static void
dump_once(const char *content_id, const install_status_buf_t *buf) {
  static char seen[8][CONTENT_ID_MAX];
  static int next;
  char line[16 * 3 + 1];
  int i, k;

  for(i = 0; i < 8; i++) {
    if(!strcmp(seen[i], content_id)) {
      return;
    }
  }
  snprintf(seen[next], CONTENT_ID_MAX, "%s", content_id);
  next = (next + 1) % 8;

  platform_log("install status of %s (first 0x260 bytes):", content_id);
  for(i = 0; i < 0x260; i += 16) {
    for(k = 0; k < 16; k++) {
      snprintf(line + k * 3, 4, "%02x ", buf->room[i + k]);
    }
    platform_log("  %03x: %s", i, line);
  }
}

static int
printable(const char *s, size_t max) {
  size_t i;

  for(i = 0; i < max && s[i]; i++) {
    if(!isprint((unsigned char)s[i])) {
      return 0;
    }
  }
  return i < max;
}

int
platform_install_status(const char *content_id, install_status_t *st) {
  static install_status_buf_t buf;   /* used under g_inst_lock */
  const install_status_raw_t *s = &buf.s;
  int err;

  memset(st, 0, sizeof(*st));
  if(!content_id[0]) {
    return -1;
  }

  pthread_mutex_lock(&g_inst_lock);
  memset(&buf, 0, sizeof(buf));
  if(!(err=installer_ready())) {
    err = sceAppInstUtilGetInstallStatus(content_id, &buf);
  }
  if(err) {
    pthread_mutex_unlock(&g_inst_lock);
    return -1;
  }
  /* An answer that does not look like a status is treated as no answer,
     so a wrong layout cannot fake progress or a failure. */
  if(!printable(s->status, sizeof(s->status)) ||
     s->total_size > (1ULL << 41) ||
     (s->total_size && s->downloaded_size > s->total_size) ||
     (s->error_code && !(s->error_code & 0x80000000))) {
    dump_once(content_id, &buf);
    pthread_mutex_unlock(&g_inst_lock);
    return -1;
  }
  if(!s->status[0] && !s->total_size && !s->downloaded_size &&
     !s->error_code) {          /* nothing reported yet */
    pthread_mutex_unlock(&g_inst_lock);
    return -1;
  }

  snprintf(st->system, sizeof(st->system), "%s", s->status);
  st->done = s->downloaded_size;
  st->total = s->total_size;
  st->error = s->error_code;
  if(printable(s->error_description, sizeof(s->error_description))) {
    snprintf(st->error_text, sizeof(st->error_text), "%s",
             s->error_description);
  }
  pthread_mutex_unlock(&g_inst_lock);
  return 0;
}

/* Looked up when needed, so that a firmware without it still starts blep. */
int
platform_install_cancel(const char *content_id) {
  static int (*cancel)(const char *content_id);
  void *lib;
  int err, attempt;

  pthread_mutex_lock(&g_inst_lock);
  if(!cancel && (lib=sdk_dlopen("libSceAppInstUtil.sprx", RTLD_LAZY))) {
    cancel = sdk_dlsym(lib, "sceAppInstUtilCancelInstall");
  }
  err = cancel ? 0 : -1;
  for(attempt = 0; attempt < 2 && cancel; attempt++) {
    if(!(err=installer_ready())) {
      err = cancel(content_id);
    }
    if((unsigned)err != INSTALLER_NOT_INITIALIZED) {
      break;
    }
    installer_reset();
  }
  pthread_mutex_unlock(&g_inst_lock);
  platform_log("cancel %s -> 0x%08X", content_id, (unsigned)err);
  return err;
}

int
platform_app_exists(const char *title_id) {
  /* It writes one byte on 4.03; there is room for an int. */
  static int (*exists)(const char *title_id, int *there);
  int there = 0;
  void *lib;
  int err;

  if(pthread_mutex_trylock(&g_inst_lock)) {
    return -1;
  }
  if(!exists && (lib=sdk_dlopen("libSceAppInstUtil.sprx", RTLD_LAZY))) {
    exists = sdk_dlsym(lib, "sceAppInstUtilAppExists");
  }
  err = exists ? installer_ready() : -1;
  if(!err && (err=exists(title_id, &there)) &&
     (unsigned)err == INSTALLER_NOT_INITIALIZED) {
    installer_reset();       /* the next question gets a new connection */
  }
  pthread_mutex_unlock(&g_inst_lock);
  return err ? -1 : there != 0;
}

const char *
platform_app_dir(void) {
  return "/user/app";
}

/* AppInstallTitleDir is not exported on every firmware, and the SDK knows
   it only by its NID. Without it AppInstallAll does the same for every
   folder in /user/app, as ftpsrv and Payload Manager use it. */
int
platform_app_register(const char *title_id) {
  static int (*one)(const char *title_id, const char *dir, void *arg);
  static int (*all)(void *arg);
  uint32_t handle;
  void *lib;
  int err = -1, attempt;

  pthread_mutex_lock(&g_inst_lock);
  if(!one && !all &&
     (lib=sdk_dlopen("libSceAppInstUtil.sprx", RTLD_LAZY))) {
    pthread_mutex_lock(&g_sdk_lock);
    if(!kernel_dynlib_handle(-1, "libSceAppInstUtil.sprx", &handle)) {
      one = (void *)kernel_dynlib_resolve(-1, handle, "Wudg3Xe3heE");
    }
    pthread_mutex_unlock(&g_sdk_lock);
    if(!one) {
      all = sdk_dlsym(lib, "sceAppInstUtilAppInstallAll");
    }
  }
  for(attempt = 0; attempt < 2 && (one || all); attempt++) {
    if(!(err=installer_ready())) {
      err = one ? one(title_id, "/user/app/", NULL) : all(NULL);
    }
    if((unsigned)err != INSTALLER_NOT_INITIALIZED) {
      break;
    }
    installer_reset();
  }
  pthread_mutex_unlock(&g_inst_lock);
  platform_log("app %s -> 0x%08X (%s)", title_id, (unsigned)err,
               one ? "this one" : all ? "all" : "no function for it");
  return err;
}


/* ---- upstream HTTP(S) client, loaded on first use ----------------------- */

#define HTTP_VERSION_1_1      2
#define HTTP_METHOD_GET       0
#define HTTP_METHOD_POST      1
#define HTTP_METHOD_HEAD      2
#define HTTP_HEADER_REPLACE   0
#define HTTP_CONTENTLEN_EXIST 0
#define HTTP_RETRY_MS         10000

static struct {
  int (*NetInit)(void);
  int (*NetPoolCreate)(const char *, int, int);
  int (*NetPoolDestroy)(int);
  int (*SslInit)(size_t);
  int (*SslTerm)(int);
  int (*HttpInit)(int, int, size_t);
  int (*HttpTerm)(int);
  int (*CreateTemplate)(int, const char *, int, int);
  int (*SetAutoRedirect)(int, int);
  int (*SetConnectTimeOut)(int, uint32_t);
  int (*SetRecvTimeOut)(int, uint32_t);
  int (*CreateConnectionWithURL)(int, const char *, bool);
  int (*CreateRequestWithURL)(int, int, const char *, uint64_t);
  int (*AddRequestHeader)(int, const char *, const char *, int);
  int (*SendRequest)(int, const void *, size_t);
  int (*GetStatusCode)(int, int *);
  int (*GetResponseContentLength)(int, int *, uint64_t *);
  int (*GetAllResponseHeaders)(int, char **, size_t *);
  int (*ReadData)(int, void *, uint32_t);
  int (*DeleteRequest)(int);
  int (*DeleteConnection)(int);
  int (*SetSslCallback)(int, int (*)(int, unsigned int, void *const *, int,
                                     void *), void *);
  int (*SetResponseHeaderMaxSize)(int, size_t);   /* optional */
} H;

/* The callback's verify result for "the root is not in this process's
   list" (see the top of this file). */
#define VERIFY_UNKNOWN_CA 0x20u

static int
check_certificate(int ssl_ctx, unsigned int verify, void *const *certs,
                  int count, void *user) {
  static int told;

  (void)ssl_ctx;
  (void)certs;
  (void)user;
  if(verify & ~VERIFY_UNKNOWN_CA) {
    platform_log("TLS refused: verify error 0x%08X (%d certificates)",
                 verify, count);
    return -1;
  }
  if(verify && !told) {
    told = 1;
    platform_log("TLS: the root is not in this process's list; host name "
                 "checked, accepted");
  }
  return 0;
}

static pthread_mutex_t g_http_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_http_tmpl = -1;
static int64_t g_http_retry_at;
static char g_http_error[96];

static void *
load_sym(void *lib, const char *name, int *missing) {
  void *p = lib ? sdk_dlsym(lib, name) : NULL;

  if(!p) {
    platform_log("missing %s", name);
    (*missing)++;
  }
  return p;
}

/* Call with g_http_lock held. */
static int
http_load(void) {
  static void *net, *ssl, *http;
  int missing = 0;

  if(H.ReadData) {
    return 0;
  }
  if(!net) {
    net = sdk_dlopen("libSceNet.sprx", RTLD_LAZY);
  }
  if(!ssl) {
    ssl = sdk_dlopen("libSceSsl.sprx", RTLD_LAZY);
  }
  if(!http) {
    http = sdk_dlopen("libSceHttp.sprx", RTLD_LAZY);
  }
  if(!net || !ssl || !http) {
    snprintf(g_http_error, sizeof(g_http_error),
             "the console's HTTP library could not be loaded");
    return -1;
  }

  H.NetInit = load_sym(net, "sceNetInit", &missing);
  H.NetPoolCreate = load_sym(net, "sceNetPoolCreate", &missing);
  H.NetPoolDestroy = load_sym(net, "sceNetPoolDestroy", &missing);
  H.SslInit = load_sym(ssl, "sceSslInit", &missing);
  H.SslTerm = load_sym(ssl, "sceSslTerm", &missing);
  H.HttpInit = load_sym(http, "sceHttpInit", &missing);
  H.HttpTerm = load_sym(http, "sceHttpTerm", &missing);
  H.CreateTemplate = load_sym(http, "sceHttpCreateTemplate", &missing);
  H.SetAutoRedirect = load_sym(http, "sceHttpSetAutoRedirect", &missing);
  H.SetConnectTimeOut = load_sym(http, "sceHttpSetConnectTimeOut", &missing);
  H.SetRecvTimeOut = load_sym(http, "sceHttpSetRecvTimeOut", &missing);
  H.CreateConnectionWithURL = load_sym(http, "sceHttpCreateConnectionWithURL",
                                       &missing);
  H.CreateRequestWithURL = load_sym(http, "sceHttpCreateRequestWithURL",
                                    &missing);
  H.AddRequestHeader = load_sym(http, "sceHttpAddRequestHeader", &missing);
  H.SendRequest = load_sym(http, "sceHttpSendRequest", &missing);
  H.GetStatusCode = load_sym(http, "sceHttpGetStatusCode", &missing);
  H.GetResponseContentLength = load_sym(http,
                                        "sceHttpGetResponseContentLength",
                                        &missing);
  H.GetAllResponseHeaders = load_sym(http, "sceHttpGetAllResponseHeaders",
                                     &missing);
  H.DeleteRequest = load_sym(http, "sceHttpDeleteRequest", &missing);
  H.DeleteConnection = load_sym(http, "sceHttpDeleteConnection", &missing);
  H.SetSslCallback = load_sym(http, "sceHttpsSetSslCallback", &missing);
  H.SetResponseHeaderMaxSize = sdk_dlsym(http, "sceHttpSetResponseHeaderMaxSize");
  H.ReadData = load_sym(http, "sceHttpReadData", &missing);
  if(missing) {
    H.ReadData = NULL;
    snprintf(g_http_error, sizeof(g_http_error),
             "the console's HTTP library lacks %d functions", missing);
    return -1;
  }
  return 0;
}

/* Starts the HTTP client, or returns -1 with g_http_error set. A failure
   is retried after HTTP_RETRY_MS, since the network may come up later. */
static int
http_ready(void) {
  int mem = -1, ssl = -1, ctx = -1, tmpl, cb;
  int rc = 0;

  pthread_mutex_lock(&g_http_lock);
  if(g_http_tmpl >= 0) {
    pthread_mutex_unlock(&g_http_lock);
    return 0;
  }
  if(now_ms() < g_http_retry_at) {
    pthread_mutex_unlock(&g_http_lock);
    return -1;
  }
  if(http_load()) {
    rc = -1;
  } else {
    H.NetInit();
    if((mem=H.NetPoolCreate("blep", 256 * 1024, 0)) < 0) {
      snprintf(g_http_error, sizeof(g_http_error),
               "network pool failed (0x%08X)", (unsigned)mem);
    } else if((ssl=H.SslInit(1024 * 1024)) < 0) {
      snprintf(g_http_error, sizeof(g_http_error),
               "TLS init failed (0x%08X)", (unsigned)ssl);
    } else if((ctx=H.HttpInit(mem, ssl, 1024 * 1024)) < 0) {
      snprintf(g_http_error, sizeof(g_http_error),
               "HTTP init failed (0x%08X)", (unsigned)ctx);
    } else if((tmpl=H.CreateTemplate(ctx, "blep/" BLEP_VERSION,
                                     HTTP_VERSION_1_1, 1)) < 0) {
      snprintf(g_http_error, sizeof(g_http_error),
               "HTTP template failed (0x%08X)", (unsigned)tmpl);
    } else if((cb=H.SetSslCallback(tmpl, check_certificate, NULL)) < 0) {
      snprintf(g_http_error, sizeof(g_http_error),
               "TLS callback failed (0x%08X)", (unsigned)cb);
    } else {
      H.SetAutoRedirect(tmpl, 1);
      H.SetConnectTimeOut(tmpl, 15 * 1000 * 1000);
      H.SetRecvTimeOut(tmpl, 60 * 1000 * 1000);
      if(H.SetResponseHeaderMaxSize) {
        H.SetResponseHeaderMaxSize(tmpl, 16 * 1024);
      }
      g_http_tmpl = tmpl;
    }
    if(g_http_tmpl < 0) {
      if(ctx >= 0) {
        H.HttpTerm(ctx);
      }
      if(ssl >= 0) {
        H.SslTerm(ssl);
      }
      if(mem >= 0) {
        H.NetPoolDestroy(mem);
      }
      rc = -1;
    }
  }
  if(rc) {
    g_http_retry_at = now_ms() + HTTP_RETRY_MS;
    platform_log("HTTP client: %s", g_http_error);
  }
  pthread_mutex_unlock(&g_http_lock);
  return rc;
}

struct fetch {
  int conn;
  int req;
};

/* Finds a header's value in a raw "Name: value\r\n" block. */
static void
find_header(const char *headers, size_t size, const char *name,
            char *out, size_t outsz) {
  size_t name_len = strlen(name);
  const char *p = headers;
  const char *end = headers + size;

  out[0] = 0;
  while(p < end) {
    const char *eol = memchr(p, '\n', (size_t)(end - p));
    size_t line_len = (size_t)((eol ? eol : end) - p);

    if(line_len > name_len && p[name_len] == ':' &&
       !strncasecmp(p, name, name_len)) {
      const char *v = p + name_len + 1;
      size_t n;

      while(v < p + line_len && (*v == ' ' || *v == '\t')) {
        v++;
      }
      n = (size_t)(p + line_len - v);
      while(n && (v[n - 1] == '\r' || v[n - 1] == ' ')) {
        n--;
      }
      if(n >= outsz) {
        n = outsz - 1;
      }
      memcpy(out, v, n);
      out[n] = 0;
      return;
    }
    if(!eol) {
      break;
    }
    p = eol + 1;
  }
}

static fetch_t *
fetch_open(const char *url, int flags, const char *range, fetch_head_t *head,
           char *err, size_t errsz) {
  int head_only = flags & FETCH_HEAD;
  fetch_t *f;
  uint64_t length = 0;
  int result = -1;
  char *headers = NULL;
  size_t headers_size = 0;
  int rc;

  memset(head, 0, sizeof(*head));
  head->length = -1;
  if(http_ready()) {
    pthread_mutex_lock(&g_http_lock);
    snprintf(err, errsz, "%s", g_http_error);
    pthread_mutex_unlock(&g_http_lock);
    head->local = 1;
    return NULL;
  }
  if(!(f=calloc(1, sizeof(*f)))) {
    snprintf(err, errsz, "out of memory");
    head->local = 1;
    return NULL;
  }
  f->conn = -1;
  f->req = -1;

  if((f->conn=H.CreateConnectionWithURL(g_http_tmpl, url, true)) < 0) {
    snprintf(err, errsz, "cannot connect (0x%08X)", (unsigned)f->conn);
    goto fail;
  }
  if((f->req=H.CreateRequestWithURL(f->conn,
                                    head_only ? HTTP_METHOD_HEAD :
                                    HTTP_METHOD_GET, url, 0)) < 0) {
    snprintf(err, errsz, "request failed (0x%08X)", (unsigned)f->req);
    goto fail;
  }
  if(flags & FETCH_NO_REDIRECT) {
    H.SetAutoRedirect(f->req, 0);
  }
  /* A compressed range would not be the bytes the console asked for. */
  if((rc=H.AddRequestHeader(f->req, "Accept-Encoding", "identity",
                            HTTP_HEADER_REPLACE)) ||
     (range && range[0] &&
      (rc=H.AddRequestHeader(f->req, "Range", range, HTTP_HEADER_REPLACE)))) {
    snprintf(err, errsz, "request header failed (0x%08X)", (unsigned)rc);
    head->local = 1;
    goto fail;
  }
  if((rc=H.SendRequest(f->req, NULL, 0))) {
    snprintf(err, errsz, "no answer from the server (0x%08X)", (unsigned)rc);
    goto fail;
  }
  if((rc=H.GetStatusCode(f->req, &head->status))) {
    snprintf(err, errsz, "no status (0x%08X)", (unsigned)rc);
    goto fail;
  }
  if(!H.GetResponseContentLength(f->req, &result, &length) &&
     result == HTTP_CONTENTLEN_EXIST && length < (1ULL << 62)) {
    head->length = (int64_t)length;
  }
  if(!H.GetAllResponseHeaders(f->req, &headers, &headers_size) && headers &&
     headers_size < 65536) {
    char value[32];

    find_header(headers, headers_size, "Content-Range",
                head->content_range, sizeof(head->content_range));
    find_header(headers, headers_size, "Last-Modified",
                head->last_modified, sizeof(head->last_modified));
    find_header(headers, headers_size, "Accept-Ranges", value, sizeof(value));
    head->accept_ranges = !strcasecmp(value, "bytes");
  }
  return f;

 fail:
  platform_log("fetch %s: %s", url, err);
  platform_fetch_close(f);
  return NULL;
}

fetch_t *
platform_fetch_open(const char *url, int flags, const char *range,
                    fetch_head_t *head, char *err, size_t errsz) {
  return fetch_open(url, flags, range, head, err, errsz);
}

long
platform_fetch_read(fetch_t *f, void *buf, size_t n) {
  if(n > 0x100000) {
    n = 0x100000;
  }
  return H.ReadData(f->req, buf, (uint32_t)n);
}

void
platform_fetch_close(fetch_t *f) {
  if(!f) {
    return;
  }
  if(f->req >= 0) {
    H.DeleteRequest(f->req);
  }
  if(f->conn >= 0) {
    H.DeleteConnection(f->conn);
  }
  free(f);
}


/* ---- randomness and name lookup for blep's own TLS client --------------- */

/* The kernel's generator, with the length it returned checked: the C
   library's wrappers (and mbedTLS's own poll) do not check it, and a short
   answer would leave the rest of a key predictable. Measured on firmware
   4.03 (2026-12-20): rc 0 with all 32 bytes asked for. */
static int
random_kernel(unsigned char *out, size_t len) {
  while(len) {
    int mib[2] = { CTL_KERN, KERN_ARND };
    size_t want = len > 32 ? 32 : len, got = want;

    if(sysctl(mib, 2, out, &got, NULL, 0) || got != want) {
      return -1;
    }
    out += want;
    len -= want;
  }
  return 0;
}

/* libSceRandom, loaded on first use. Measured on firmware 4.03: 64 bytes a
   call work, 128 are refused (0x817C0016). */
static int
random_sce(unsigned char *out, size_t len) {
  static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
  static int (*get)(void *, size_t);
  static int tried;
  int (*fn)(void *, size_t);

  pthread_mutex_lock(&lock);
  if(!tried) {
    void *lib = sdk_dlopen("libSceRandom.sprx", RTLD_LAZY);

    tried = 1;
    get = lib ? sdk_dlsym(lib, "sceRandomGetRandomNumber") : NULL;
  }
  fn = get;
  pthread_mutex_unlock(&lock);
  if(!fn) {
    return -1;
  }
  while(len) {
    size_t want = len > 64 ? 64 : len;

    if(fn(out, want)) {
      return -1;
    }
    out += want;
    len -= want;
  }
  return 0;
}

/* The kernel's generator is the source: every byte must come from it.
   libSceRandom is mixed in on top (XOR) when it answers; its buffer is
   cleared first, so a call that fails or fills less adds nothing and
   takes nothing away. */
int
platform_random(void *buf, size_t len) {
  unsigned char *out = buf, a[64], b[64];
  int rc = 0;

  while(len && !rc) {
    size_t i, n = len > sizeof(a) ? sizeof(a) : len;

    if(random_kernel(a, n)) {
      rc = -1;
      break;
    }
    memset(b, 0, sizeof(b));
    if(random_sce(b, n)) {
      memset(b, 0, sizeof(b));
    }
    for(i = 0; i < n; i++) {
      out[i] = (unsigned char)(a[i] ^ b[i]);
    }
    out += n;
    len -= n;
  }
  wipe(a, sizeof(a));
  wipe(b, sizeof(b));
  return rc;
}


/* ---- the clock ---------------------------------------------------------- */

int64_t
platform_time_us(void) {
  struct timeval tv;

  gettimeofday(&tv, NULL);
  return (int64_t)tv.tv_sec * 1000000 + tv.tv_usec;
}

/* sceSystemServiceSetCurrentDateTime is missing on firmware 4.03, but
   settimeofday() works for a payload running as root: measured
   2026-12-20, the clock went from +13.26 s to -0.003 s. */
int
platform_set_time(int64_t unix_us) {
  struct timeval tv;

  if(unix_us < 0) {
    errno = EINVAL;
    return -1;
  }
  tv.tv_sec = (time_t)(unix_us / 1000000);
  tv.tv_usec = (suseconds_t)(unix_us % 1000000);
  return settimeofday(&tv, NULL) ? -1 : 0;
}

/* The console's resolver from libSceNet, for a firmware where getaddrinfo
   does not work from a payload. Not exercised on firmware 4.03, where
   getaddrinfo answers. */
static int
resolve_sce(const char *host, struct in_addr *out) {
  static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
  static int (*init)(void);
  static int (*pool_create)(const char *, int, int);
  static int (*create)(const char *, int, int);
  static int (*ntoa)(int, const char *, struct in_addr *, int, int, int);
  static int (*destroy)(int);
  static int loaded, pool = -1;
  static int64_t retry_at;
  int rid, rc, ready;

  pthread_mutex_lock(&lock);
  if(!loaded) {
    void *net = sdk_dlopen("libSceNet.sprx", RTLD_LAZY);

    loaded = 1;
    if(net) {
      init = sdk_dlsym(net, "sceNetInit");
      pool_create = sdk_dlsym(net, "sceNetPoolCreate");
      create = sdk_dlsym(net, "sceNetResolverCreate");
      ntoa = sdk_dlsym(net, "sceNetResolverStartNtoa");
      destroy = sdk_dlsym(net, "sceNetResolverDestroy");
    }
  }
  /* A pool that could not be made is asked for again later, as the
     HTTP client is (the network may come up after blep). */
  if(pool < 0 && init && pool_create && create && ntoa && destroy &&
     now_ms() >= retry_at) {
    init();
    if((pool=pool_create("blep-dns", 64 * 1024, 0)) < 0) {
      retry_at = now_ms() + HTTP_RETRY_MS;
    }
  }
  ready = pool >= 0;
  pthread_mutex_unlock(&lock);
  if(!ready || (rid=create("blep-dns", pool, 0)) < 0) {
    return -1;
  }
  rc = ntoa(rid, host, out, 0, 0, 0);
  destroy(rid);
  return rc < 0 ? -1 : 0;
}

int
platform_resolve(const char *host, int port, platform_addr_t *addrs,
                 int max) {
  struct addrinfo hints, *res = NULL, *ai;
  struct sockaddr_in *sin;
  char service[16];
  int n = 0;

  snprintf(service, sizeof(service), "%d", port);
  memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_INET;          /* the console's network is IPv4 */
  hints.ai_socktype = SOCK_STREAM;
  if(!getaddrinfo(host, service, &hints, &res)) {
    for(ai = res; ai && n < max; ai = ai->ai_next) {
      if(ai->ai_family != AF_INET || ai->ai_addrlen > sizeof(addrs[n].sa)) {
        continue;
      }
      memset(&addrs[n], 0, sizeof(addrs[n]));
      memcpy(&addrs[n].sa, ai->ai_addr, ai->ai_addrlen);
      addrs[n].len = ai->ai_addrlen;
      n++;
    }
    freeaddrinfo(res);
  }
  if(!n && max > 0) {
    memset(&addrs[0], 0, sizeof(addrs[0]));
    sin = (struct sockaddr_in *)&addrs[0].sa;
    if(!resolve_sce(host, &sin->sin_addr)) {
      sin->sin_family = AF_INET;
      sin->sin_len = sizeof(*sin);
      sin->sin_port = htons((uint16_t)port);
      addrs[0].len = sizeof(*sin);
      n = 1;
    }
  }
  return n ? n : -1;
}


/* ---- the browser's processes -------------------------------------------- */

static stackfix_ps5_t g_browser;

static int
browser_list(void *ctx, int64_t now, stackfix_proc_t *out, int max) {
  int n;

  pthread_mutex_lock(&g_sdk_lock);
  n = g_browser.ops.list(g_browser.ops.ctx, now, out, max);
  pthread_mutex_unlock(&g_sdk_lock);
  return n;
}

static int
browser_engine(void *ctx, int pid, uint64_t *base) {
  int rc;

  pthread_mutex_lock(&g_sdk_lock);
  rc = g_browser.ops.engine(g_browser.ops.ctx, pid, base);
  pthread_mutex_unlock(&g_sdk_lock);
  return rc;
}

static int
browser_read(void *ctx, int pid, uint64_t addr, void *buf, size_t len) {
  int rc;

  pthread_mutex_lock(&g_sdk_lock);
  rc = g_browser.ops.read(g_browser.ops.ctx, pid, addr, buf, len);
  pthread_mutex_unlock(&g_sdk_lock);
  return rc;
}

static int
browser_write(void *ctx, int pid, uint64_t addr, const void *buf,
              size_t len) {
  int rc;

  pthread_mutex_lock(&g_sdk_lock);
  rc = g_browser.ops.write(g_browser.ops.ctx, pid, addr, buf, len);
  pthread_mutex_unlock(&g_sdk_lock);
  return rc;
}

int
platform_browser_needed(void) {
  int needed;

  pthread_mutex_lock(&g_sdk_lock);
  needed = stackfix_ps5_needed();
  pthread_mutex_unlock(&g_sdk_lock);
  return needed;
}

const stackfix_ops_t *
platform_browser_ops(void) {
  static const stackfix_ops_t ops = {
    browser_list, browser_engine, browser_read, browser_write, NULL
  };

  stackfix_ps5_init(&g_browser);
  return &ops;
}

/* A listing of the kernel, to be freed, or NULL. */
static char *
kernel_list(int kind, int pid, size_t *size) {
  int mib[4] = { CTL_KERN, KERN_PROC, kind, pid };
  u_int parts = kind == KERN_PROC_PROC ? 3 : 4;
  char *buf;

  *size = 0;
  if(sysctl(mib, parts, NULL, size, NULL, 0) || !*size) {
    return NULL;
  }
  *size += 64 * 1024;          /* what is added in between */
  if(!(buf=malloc(*size))) {
    return NULL;
  }
  if(sysctl(mib, parts, buf, size, NULL, 0)) {
    free(buf);
    return NULL;
  }
  return buf;
}

/* The network process loads for every page and stays when the last page is
   closed. */
int
platform_browser_find(platform_browser_t *b) {
  size_t size, off;
  char *buf;

  memset(b, 0, sizeof(*b));
  if(!(buf=kernel_list(KERN_PROC_PROC, 0, &size))) {
    return -1;
  }
  for(off = 0; off + sizeof(int) <= size;) {
    struct kinfo_proc kp;
    int len;

    memcpy(&len, buf + off, sizeof(len));      /* ki_structsize */
    if(len < (int)sizeof(kp) || (size_t)len > size - off) {
      break;
    }
    memcpy(&kp, buf + off, sizeof(kp));
    off += (size_t)len;
    if(!strncmp(kp.ki_comm, "SceNKNetworkProc", 16)) {
      b->pid = kp.ki_pid;
      b->ran_us = (int64_t)kp.ki_runtime;
    } else if(!strncmp(kp.ki_comm, "SceNKWebProcess", 15)) {
      b->pages++;
    }
  }
  free(buf);
  return 0;
}

/* Of the memory only what WebKit allocated: private, readable and writable,
   and backed by no file. That is about 30 MB on firmware 4.03. */
#define BROWSER_PIECE     (64 * 1024)
#define BROWSER_READ_MAX  (256LL * 1024 * 1024)

int64_t
platform_browser_memory(const platform_browser_t *b,
                        int (*fn)(const unsigned char *data, size_t len,
                                  void *ctx), void *ctx) {
  unsigned char *piece = malloc(BROWSER_PIECE);
  size_t size, off;
  int64_t total = 0;
  int stop = 0;
  char *buf;

  if(!piece || !(buf=kernel_list(KERN_PROC_VMMAP, b->pid, &size))) {
    free(piece);
    return -1;
  }
  for(off = 0; off + sizeof(int) <= size && !stop;) {
    struct kinfo_vmentry e;
    uint64_t at;
    int len;

    memcpy(&len, buf + off, sizeof(len));      /* kve_structsize */
    if(len <= (int)offsetof(struct kinfo_vmentry, kve_path) ||
       (size_t)len > size - off) {
      break;
    }
    memset(&e, 0, sizeof(e));
    memcpy(&e, buf + off, (size_t)len < sizeof(e) ? (size_t)len : sizeof(e));
    off += (size_t)len;
    if((e.kve_type != KVME_TYPE_DEFAULT && e.kve_type != KVME_TYPE_SWAP) ||
       (e.kve_protection & (KVME_PROT_READ | KVME_PROT_WRITE |
                            KVME_PROT_EXEC)) !=
       (KVME_PROT_READ | KVME_PROT_WRITE) || e.kve_path[0]) {
      continue;
    }
    for(at = e.kve_start; at < e.kve_end && !stop;
        at += BROWSER_PIECE - PLATFORM_BROWSER_OVERLAP) {
      size_t n = e.kve_end - at < BROWSER_PIECE ? (size_t)(e.kve_end - at) :
        BROWSER_PIECE;

      if(!browser_read(NULL, b->pid, at, piece, n)) {
        total += (int64_t)n;
        stop = fn(piece, n, ctx) || total >= BROWSER_READ_MAX;
      }
      if(n < BROWSER_PIECE) {
        break;
      }
    }
  }
  free(buf);
  free(piece);
  return total;
}

static struct {
  int (*open)(const char *url, void *param);
  int (*go)(const char *uri, void *param);
  int (*user)(int *user);
} g_shell;

/* The console's own calls for its browser and its home screen, loaded on
   first use. Only the thread of captcha.c comes here. */
static int
shell_load(void) {
  int (*user_init)(void *), (*shell_init)(void);
  void *system, *user, *shell;
  int missing = 0;

  if(g_shell.open) {
    return 0;
  }
  system = sdk_dlopen("libSceSystemService.sprx", RTLD_LAZY);
  user = sdk_dlopen("libSceUserService.sprx", RTLD_LAZY);
  shell = sdk_dlopen("/system_ex/common_ex/lib/libSceShellUIUtil.sprx",
                     RTLD_LAZY);
  user_init = load_sym(user, "sceUserServiceInitialize", &missing);
  g_shell.user = load_sym(user, "sceUserServiceGetForegroundUser", &missing);
  if(missing) {
    return -1;
  }
  user_init(NULL);          /* an error when it is initialized already */
  /* Without these two the page stays open. */
  shell_init = load_sym(shell, "sceShellUIUtilInitialize", &missing);
  g_shell.go = load_sym(shell, "sceShellUIUtilLaunchByUri", &missing);
  if(missing) {
    g_shell.go = NULL;
  } else {
    shell_init();
  }
  missing = 0;
  g_shell.open = load_sym(system, "sceSystemServiceLaunchWebBrowser",
                          &missing);
  return missing ? -1 : 0;
}

int
platform_browser_open(const char *url) {
  return shell_load() ? -1 : g_shell.open(url, NULL);
}

int
platform_browser_close(void) {
  struct { uint32_t size, user; } param = { sizeof(param), 0 };
  int user = 0;

  if(shell_load() || !g_shell.go) {
    return -1;
  }
  g_shell.user(&user);
  param.user = (uint32_t)user;
  return g_shell.go("pshomeui:navigateToHome?bootCondition=psButton", &param);
}

void
platform_last_access(void) {
  pthread_mutex_lock(&g_sdk_lock);     /* for good */
}
