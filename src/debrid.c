/* blep - debrid: see debrid.h.

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <fcntl.h>
#include <unistd.h>

#include <sys/stat.h>

#include "debrid.h"
#include "http.h"
#include "jobs.h"
#include "platform.h"
#include "tls.h"
#include "util.h"

#define SERVICE        "real-debrid"
#define TOKEN_MAX      128
#define USER_MAX       64
#define DOMAINS_MAX    1024
#define DOMAIN_LEN     64
#define ANSWER_MAX     (256 * 1024)
#define DOMAINS_TTL_MS (24 * 3600 * 1000LL)
#define DOMAINS_RETRY_MS (5 * 60 * 1000LL)
#define DOMAINS_FIRST_RETRY_MS (30 * 1000LL)   /* never fetched yet */

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_set_lock = PTHREAD_MUTEX_INITIALIZER;  /* one set at a time */
static char g_token[TOKEN_MAX];       /* empty: no debrid */
static char g_user[USER_MAX];
static int g_premium;
static char (*g_domains)[DOMAIN_LEN];
static int g_domain_count;
static int64_t g_domains_at;          /* when the list was fetched, 0 = never */
static int64_t g_domains_retry_at;
static int g_domains_fetching;        /* one fetch at a time */
static char g_domains_error[200];     /* why the last fetch failed, or empty */

static const char *
api_base(void) {
#ifdef BLEP_HOST
  const char *fake = getenv("BLEP_DEBRID_API");   /* tests: a fake service */

  if(fake && fake[0]) {
    return fake;
  }
#endif
  return "https://api.real-debrid.com/rest/1.0";
}

static void
settings_path(char *out, size_t outsz) {
  snprintf(out, outsz, "%s/debrid", platform_state_dir());
}

/* Tokens are letters and digits; anything else is refused before it could
   end up in a header. */
static int
token_ok(const char *t) {
  size_t i;

  for(i = 0; t[i]; i++) {
    if(!isalnum((unsigned char)t[i])) {
      return 0;
    }
  }
  return i > 0 && i < TOKEN_MAX;
}

void
debrid_init(void) {
  char path[512], line[4][TOKEN_MAX + 8];
  FILE *fp;
  int i;

  settings_path(path, sizeof(path));
  if(!(fp=fopen(path, "r"))) {
    return;
  }
  for(i = 0; i < 4; i++) {
    if(!fgets(line[i], sizeof(line[i]), fp)) {
      line[i][0] = 0;
    }
    line[i][strcspn(line[i], "\r\n")] = 0;
  }
  fclose(fp);
  pthread_mutex_lock(&g_lock);
  if(!strcmp(line[0], SERVICE) && token_ok(line[1])) {
    wipe(g_token, sizeof(g_token));
    snprintf(g_token, sizeof(g_token), "%s", line[1]);
    snprintf(g_user, sizeof(g_user), "%.*s", USER_MAX - 1, line[2]);
    utf8_clean(g_user);
    g_premium = !strcmp(line[3], "premium");
  }
  pthread_mutex_unlock(&g_lock);
  wipe(line, sizeof(line));
  if(g_token[0]) {
    platform_log("debrid: %s token loaded", SERVICE);
  }
}

static int
save(const char *token, const char *user, const char *type) {
  char path[512], tmp[520];
  FILE *fp;
  int fd, ok;

  settings_path(path, sizeof(path));
  if(!token[0]) {
    return unlink(path) && access(path, F_OK) == 0 ? -1 : 0;
  }
  /* Created 0600 from the start; O_EXCL never follows a planted link. */
  snprintf(tmp, sizeof(tmp), "%s.new", path);
  unlink(tmp);
  if((fd=open(tmp, O_WRONLY | O_CREAT | O_EXCL, 0600)) < 0) {
    return -1;
  }
  if(!(fp=fdopen(fd, "w"))) {
    close(fd);
    unlink(tmp);
    return -1;
  }
  ok = fprintf(fp, "%s\n%s\n%s\n%s\n", SERVICE, token, user, type) > 0;
  ok = !fflush(fp) && !fsync(fd) && ok;
  ok = !fclose(fp) && ok;
  if(!ok || rename(tmp, path)) {
    unlink(tmp);
    return -1;
  }
  return 0;
}

/* %XX for every byte but letters, digits and -._~ (a form value). */
static void
form_encode(sbuf_t *sb, const char *s) {
  for(; *s; s++) {
    unsigned char c = (unsigned char)*s;

    if(isalnum(c) || c == '-' || c == '.' || c == '_' || c == '~') {
      sb_printf(sb, "%c", c);
    } else {
      sb_printf(sb, "%%%02X", c);
    }
  }
}

#define CALL_FAILED  (-1)   /* no answer; err says why */
#define CALL_REFUSED (-2)   /* the service's certificate was refused; err
                               holds the reason alone */
#define CALL_NO_TLS  (-3)   /* blep's TLS client cannot be used; err holds
                               the reason alone. Nothing was sent */

/* The call through blep's own client: the certificate must chain to a
   root built into blep and name the service's host. */
static int
call_verified(const char *url, const char *auth, const char *form, char *buf,
              size_t *len, char *err, size_t errsz) {
  static const http_opts_t opts = {
    .connect_ms = 15 * 1000,
    .io_ms = 20 * 1000,      /* an API call answers soon */
    .total_ms = 60 * 1000,
  };
  http_answer_t *a;
  http_t *h;
  long n = 0;
  int rc;

  h = http_new(&opts);
  a = malloc(sizeof(*a));
  if(!h || !a) {
    http_close(h);
    free(a);
    snprintf(err, errsz, "out of memory");
    return CALL_FAILED;
  }
  rc = http_request(h, form ? "POST" : "GET", url, NULL, auth, form, a, err,
                    errsz);
  if(rc) {
    http_close(h);
    free(a);
    return rc == HTTP_E_CERT ? CALL_REFUSED : CALL_FAILED;
  }
  while(*len <= ANSWER_MAX && (n=http_read(h, buf + *len,
                                           ANSWER_MAX + 1 - *len)) > 0) {
    *len += (size_t)n;
  }
  rc = a->status;
  if(a->tls[0]) {
    platform_log("debrid: %s, certificate verified", a->tls);
  }
  http_close(h);
  free(a);
  if(n < 0) {
    snprintf(err, errsz, "the answer was cut off");
    return CALL_FAILED;
  }
  return rc;
}

/* A call to the service: GET, or POST with form. The answer goes to a
   malloc'ed text in *answer. Returns the HTTP status, or one of CALL_*
   with err.

   The token only ever travels over a connection whose certificate blep
   checked itself, and so does every other call. There is no unchecked
   path: when the certificate is refused the call ends, and when blep's TLS
   client cannot be used at all (tls_ready) no call is made. */
static int
call(const char *path, const char *token, const char *form, char **answer,
     char *err, size_t errsz) {
  char url[512], auth[TOKEN_MAX + 32];
  size_t len = 0;
  char *buf;
  int status;

  *answer = NULL;
  if(tls_ready(err, errsz)) {
    return CALL_NO_TLS;
  }
  snprintf(url, sizeof(url), "%s%s", api_base(), path);
  /* Counts against blep's cap on requests to other servers. */
  if(jobs_fetch_slot_take(30 * 1000)) {
    snprintf(err, errsz, "too busy");
    return CALL_FAILED;
  }
  if(!(buf=malloc(ANSWER_MAX + 2))) {
    jobs_fetch_slot_give();
    snprintf(err, errsz, "out of memory");
    return CALL_FAILED;
  }
  snprintf(auth, sizeof(auth), "Authorization: Bearer %s", token ? token : "");
  status = call_verified(url, token ? auth : NULL, form, buf, &len, err,
                         errsz);
  wipe(auth, sizeof(auth));
  jobs_fetch_slot_give();
  if(status >= 0 && len > ANSWER_MAX) {
    snprintf(err, errsz, "the answer is too large");
    status = CALL_FAILED;
  }
  if(status < 0) {
    free(buf);
    return status;
  }
  buf[len] = 0;
  *answer = buf;
  return status;
}

/* err for a call that got no usable answer: before is what was being
   done, for a network failure. */
static void
call_error(int status, const char *before, const char *why, char *err,
           size_t errsz) {
  if(status == CALL_REFUSED) {
    snprintf(err, errsz, "Real-Debrid's certificate could not be checked "
             "(%s)", why);
  } else if(status == CALL_NO_TLS) {
    snprintf(err, errsz, "Real-Debrid is not asked: blep's TLS client is "
             "not usable (%s)", why);
  } else {
    snprintf(err, errsz, "%s: %s", before, why);
  }
}

/* The service's refusal in words. */
static void
refusal(const char *answer, int status, char *err, size_t errsz) {
  char what[96] = "";
  long code = 0;
  size_t i;

  json_get_string(answer, "error", what, sizeof(what));
  json_get_int(answer, "error_code", &code);
  for(i = 0; what[i]; i++) {
    if(what[i] == '_') {
      what[i] = ' ';
    }
  }
  utf8_clean(what);
  switch(code) {
  case 8:
    snprintf(err, errsz, "Real-Debrid: the token is not valid; set it again "
             "on blep's page");
    break;
  case 9:
    snprintf(err, errsz, "Real-Debrid: permission denied (is the account "
             "locked?)");
    break;
  case 20:
    snprintf(err, errsz, "Real-Debrid: this needs a premium account");
    break;
  case 16:
    snprintf(err, errsz, "Real-Debrid does not support this hoster");
    break;
  case 17:
  case 19:
    snprintf(err, errsz, "Real-Debrid: the hoster is not available now");
    break;
  case 23:
  case 36:
    snprintf(err, errsz, "Real-Debrid: the traffic limit is reached");
    break;
  case 24:
    snprintf(err, errsz, "Real-Debrid: the file is not available on the "
             "hoster");
    break;
  case 34:
    snprintf(err, errsz, "Real-Debrid: too many requests; try again soon");
    break;
  default:
    if(what[0]) {
      snprintf(err, errsz, "Real-Debrid: %s (%ld)", what, code);
    } else if(status == 200) {
      snprintf(err, errsz, "Real-Debrid gave no link");
    } else {
      snprintf(err, errsz, "Real-Debrid answered HTTP %d", status);
    }
  }
}

/* ---- which links go to the service -------------------------------------- */

typedef struct domains {
  char (*list)[DOMAIN_LEN];
  int count;
} domains_t;

static int
add_domain(const char *d, void *arg) {
  domains_t *ds = arg;
  size_t i, n = strlen(d);

  if(ds->count >= DOMAINS_MAX) {
    return 1;
  }
  if(n && n < DOMAIN_LEN) {
    for(i = 0; i < n; i++) {
      ds->list[ds->count][i] = (char)tolower((unsigned char)d[i]);
    }
    ds->list[ds->count][n] = 0;
    ds->count++;
  }
  return 0;
}

/* Fetches the list of hosts the service handles; no token is needed. */
static void
refresh_domains(void) {
  domains_t ds = { NULL, 0 };
  char err[160], *answer;
  int status;

  if(!(ds.list=calloc(DOMAINS_MAX, DOMAIN_LEN))) {
    return;
  }
  status = call("/hosts/domains", NULL, NULL, &answer, err, sizeof(err));
  if(status == 200) {
    json_array_each_string(answer, add_domain, &ds);
  }
  free(answer);
  pthread_mutex_lock(&g_lock);
  if(ds.count) {
    free(g_domains);
    g_domains = ds.list;
    g_domain_count = ds.count;
    g_domains_at = now_ms();
    g_domains_error[0] = 0;
    ds.list = NULL;
  } else {
    if(status < 0) {
      call_error(status, "Real-Debrid did not answer", err, g_domains_error,
                 sizeof(g_domains_error));
    } else {
      snprintf(g_domains_error, sizeof(g_domains_error),
               "Real-Debrid's answer was not a list");
    }
    g_domains_retry_at = now_ms() + (g_domains_at ? DOMAINS_RETRY_MS :
                                     DOMAINS_FIRST_RETRY_MS);
  }
  g_domains_fetching = 0;
  pthread_mutex_unlock(&g_lock);
  if(ds.list) {
    free(ds.list);
    platform_log("debrid: no host list (%s%s)",
                 status == CALL_REFUSED ? "certificate refused: " : "",
                 status < 0 ? err : "unexpected answer");
  }
}

/* The link's host, lower case, without user info or port. */
static void
link_host(const char *url, char *out, size_t outsz) {
  const char *p = strstr(url, "://"), *at;
  size_t authority, n, i;

  p = p ? p + 3 : url;
  authority = strcspn(p, "/?#");
  for(at = p + authority; at > p && at[-1] != '@'; at--) {
  }
  if(at > p) {
    authority -= (size_t)(at - p);
    p = at;
  }
  if(*p == '[') {                      /* an IPv6 address */
    const char *close = memchr(p, ']', authority);

    n = close ? (size_t)(close - p) + 1 : 0;
  } else {
    n = strcspn(p, ":/?#");
  }
  if(n > authority || n >= outsz) {
    n = 0;
  }
  while(n && p[n - 1] == '.') {         /* mega.nz. is mega.nz */
    n--;
  }
  for(i = 0; i < n; i++) {
    out[i] = (char)tolower((unsigned char)p[i]);
  }
  out[n] = 0;
}

/* Hosts no service lists: an address, a one-word name, or a name that only
   exists on the user's network. Their links never wait for the list. */
static int
never_a_hoster(const char *host) {
  static const char *const local[] = {
    ".local", ".lan", ".home", ".arpa", ".internal", ".localdomain", NULL
  };
  size_t hl = strlen(host), i;

  if(!hl || host[0] == '[' || !strchr(host, '.') ||
     strspn(host, "0123456789.") == hl) {
    return 1;
  }
  for(i = 0; local[i]; i++) {
    size_t sl = strlen(local[i]);

    if(hl > sl && !strcmp(host + hl - sl, local[i])) {
      return 1;
    }
  }
  return 0;
}

int
debrid_handles(const char *url) {
  char host[256];
  int64_t now = now_ms();
  int stale, i, found = 0;
  size_t hl;

  link_host(url, host, sizeof(host));
  if(never_a_hoster(host)) {
    return 0;
  }
  pthread_mutex_lock(&g_lock);
  if(!g_token[0]) {
    pthread_mutex_unlock(&g_lock);
    return 0;
  }
  stale = (!g_domains_at || now - g_domains_at > DOMAINS_TTL_MS) &&
          now >= g_domains_retry_at && !g_domains_fetching;
  if(stale) {
    g_domains_fetching = 1;    /* the others use the list they have */
  }
  pthread_mutex_unlock(&g_lock);
  if(stale) {
    refresh_domains();
  }

  hl = strlen(host);
  pthread_mutex_lock(&g_lock);
  for(i = 0; hl && i < g_domain_count && !found; i++) {
    size_t dl = strlen(g_domains[i]);

    found = !strcmp(host, g_domains[i]) ||
            (hl > dl && host[hl - dl - 1] == '.' &&
             !strcmp(host + hl - dl, g_domains[i]));
  }
  pthread_mutex_unlock(&g_lock);
  return found;
}


int
debrid_list_missing(const char *url, char *why, size_t whysz) {
  char host[256];
  int missing;

  if(whysz) {
    why[0] = 0;
  }
  link_host(url, host, sizeof(host));
  if(never_a_hoster(host)) {
    return 0;
  }
  pthread_mutex_lock(&g_lock);
  missing = g_token[0] && !g_domain_count;
  if(missing && whysz) {
    snprintf(why, whysz, "%s", g_domains_error);
  }
  pthread_mutex_unlock(&g_lock);
  return missing;
}

/* ---- turning a link into a direct one ----------------------------------- */

int
debrid_resolve(const char *url, char *out, size_t outsz, char *file,
               size_t filesz, int *conns, char *err, size_t errsz) {
  char token[TOKEN_MAX], form_buf[URL_MAX * 3 + 16], why[160], *answer;
  sbuf_t form;
  long chunks = 0;
  int status;

  out[0] = file[0] = 0;
  *conns = 0;
  pthread_mutex_lock(&g_lock);
  snprintf(token, sizeof(token), "%s", g_token);
  pthread_mutex_unlock(&g_lock);
  if(!token[0]) {
    snprintf(err, errsz, "no debrid account is set");
    return -1;
  }

  sb_init(&form, form_buf, sizeof(form_buf));
  sb_printf(&form, "link=");
  form_encode(&form, url);
  if(form.full) {
    wipe(token, sizeof(token));
    snprintf(err, errsz, "the link is too long");
    return -1;
  }
  status = call("/unrestrict/link", token, form_buf, &answer, why,
                sizeof(why));
  wipe(token, sizeof(token));
  if(status < 0) {
    call_error(status, "Real-Debrid did not answer", why, err, errsz);
    return -1;
  }
  if(status != 200 || !json_get_string(answer, "download", out, outsz)) {
    refusal(answer, status, err, errsz);
    free(answer);
    out[0] = 0;
    return -1;
  }
  json_get_string(answer, "filename", file, filesz);
  if(json_get_int(answer, "chunks", &chunks) && chunks > 0) {
    *conns = chunks > DEBRID_CONNS_MAX ? DEBRID_CONNS_MAX : (int)chunks;
  }
  free(answer);
  if(strlen(out) >= outsz - 1) {   /* json_get_string cut it */
    snprintf(err, errsz, "Real-Debrid gave a link that is too long");
    out[0] = file[0] = 0;
    return -1;
  }
  if(url_check(out)) {
    snprintf(err, errsz, "Real-Debrid gave a link blep cannot use");
    out[0] = file[0] = 0;
    return -1;
  }
  return 0;
}

/* ---- settings ----------------------------------------------------------- */

void
debrid_json(sbuf_t *sb) {
  char why[96];
  int no_tls = tls_ready(why, sizeof(why));

  pthread_mutex_lock(&g_lock);
  sb_printf(sb, "\"service\":\"%s\",\"configured\":%s", SERVICE,
            g_token[0] ? "true" : "false");
  if(g_token[0]) {
    sb_printf(sb, ",\"user\":\"");
    sb_json(sb, g_user);
    sb_printf(sb, "\",\"premium\":%s", g_premium ? "true" : "false");
  }
  pthread_mutex_unlock(&g_lock);
  if(no_tls) {
    sb_printf(sb, ",\"tls\":\"unavailable\",\"tls_reason\":\"");
    sb_json(sb, why);
    sb_printf(sb, "\"");
  } else {
    sb_printf(sb, ",\"tls\":\"verified\"");
  }
}

static int set_locked(const char *service, const char *token, char *err,
                      size_t errsz);

int
debrid_set(const char *service, const char *token, char *err, size_t errsz) {
  int rc;

  pthread_mutex_lock(&g_set_lock);   /* the file and memory change together */
  rc = set_locked(service, token, err, errsz);
  pthread_mutex_unlock(&g_set_lock);
  return rc;
}

static int
set_locked(const char *service, const char *token, char *err, size_t errsz) {
  char user[USER_MAX] = "", type[32] = "", why[160], *answer;
  int status;

  if(service && service[0] && strcmp(service, SERVICE)) {
    snprintf(err, errsz, "the only debrid service is %s", SERVICE);
    return -1;
  }
  if(!token[0]) {
    if(save("", "", "")) {
      snprintf(err, errsz, "cannot remove the saved token");
      return -1;
    }
    pthread_mutex_lock(&g_lock);
    wipe(g_token, sizeof(g_token));
    g_user[0] = 0;
    pthread_mutex_unlock(&g_lock);
    platform_log("debrid: token removed");
    return 0;
  }
  if(!token_ok(token)) {
    snprintf(err, errsz, "a Real-Debrid token is letters and digits");
    return -1;
  }
  if((status=call("/user", token, NULL, &answer, why, sizeof(why))) < 0) {
    call_error(status, "cannot reach Real-Debrid to check the token", why,
               err, errsz);
    return -1;
  }
  if(status != 200 || !json_get_string(answer, "username", user,
                                       sizeof(user))) {
    refusal(answer, status, err, errsz);
    free(answer);
    return -1;
  }
  json_get_string(answer, "type", type, sizeof(type));
  free(answer);
  utf8_clean(user);
  for(char *c = user; *c; c++) {
    if(*c == '\n' || *c == '\r') {
      *c = ' ';
    }
  }
  if(strcmp(type, "premium")) {
    snprintf(type, sizeof(type), "free");
  }
  if(save(token, user, type)) {
    snprintf(err, errsz, "cannot save the token on the console");
    return -1;
  }
  pthread_mutex_lock(&g_lock);
  wipe(g_token, sizeof(g_token));
  snprintf(g_token, sizeof(g_token), "%s", token);
  snprintf(g_user, sizeof(g_user), "%s", user);
  g_premium = !strcmp(type, "premium");
  pthread_mutex_unlock(&g_lock);
  platform_log("debrid: token set for %s (%s)", user, type[0] ? type : "?");
  return 0;
}
