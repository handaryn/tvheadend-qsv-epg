/*
 *  EPG Grabber - built-in XMLTV sources (url / file:// / pipe://)
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, either version 3 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

/*
 * Each source is an idnode (epggrab_xmltv_source_class) persisted in
 * epggrab/xmltv_source/config/<uuid>. Every source is backed by a
 * dynamically registered internal XMLTV grabber module, so the existing
 * EPG channel handling (mapping, matching, priority, post-processing hook)
 * is reused. The module related settings are proxied by the source class,
 * they can be also edited in the EPG Grabber Modules tab.
 *
 * The data are fetched by a dedicated thread, each source has its own
 * cron schedule.
 */

#include <signal.h>
#include <fcntl.h>
#include <poll.h>

#include "tvheadend.h"
#include "settings.h"
#include "htsmsg.h"
#include "channels.h"
#include "spawn.h"
#include "cron.h"
#include "http.h"
#include "epg.h"
#include "epggrab.h"
#include "epggrab/private.h"

#if ENABLE_ZLIB
#include <zlib.h>
#endif

#define XS_CONFIG_PATH      "epggrab/xmltv_source/config"
#define XS_MAX_SIZE         (512 * 1024 * 1024) ///< Max. data size (bytes)
#define XS_CHUNK            (64 * 1024)
#define XS_DEFAULT_CRON     "# Default config (00:14 and 12:14 everyday)\n" \
                            "14 */12 * * *"
#define XS_DEFAULT_TIMEOUT  120

typedef enum {
  XS_KIND_URL  = 0,
  XS_KIND_FILE = 1,
  XS_KIND_PIPE = 2,
} xs_kind_t;

typedef enum {
  XS_STATE_IDLE = 0,
  XS_STATE_QUEUED,
  XS_STATE_RUNNING,
} xs_state_t;

typedef struct xmltv_source {
  idnode_t                    xs_id;
  TAILQ_ENTRY(xmltv_source)   xs_link;
  TAILQ_ENTRY(xmltv_source)   xs_qlink;

  epggrab_module_int_t       *xs_mod;          ///< Backing grabber module

  /* Configuration */
  int                         xs_kind;
  char                       *xs_target;
  char                       *xs_cron;
  int                         xs_timeout;
  char                       *xs_comment;

  /* Runtime */
  cron_multi_t               *xs_cron_multi;
  gtimer_t                    xs_timer;
  xs_state_t                  xs_state;
  int                         xs_deleted;
  int                         xs_delconf;
  time_t                      xs_last_run;
  char                       *xs_last_status;
} xmltv_source_t;

typedef struct xs_buf {
  char   *data;
  size_t  len;
  size_t  size;
} xs_buf_t;

static TAILQ_HEAD(, xmltv_source) xmltv_sources;
static TAILQ_HEAD(, xmltv_source) xmltv_source_queue;
static tvh_cond_t                  xmltv_source_cond;
static pthread_t                   xmltv_source_tid;
static int                         xmltv_source_running;

static void xmltv_source_apply ( xmltv_source_t *xs );
static void xmltv_source_free ( xmltv_source_t *xs );

/* **************************************************************************
 * Helpers
 * *************************************************************************/

static inline int
xmltv_source_alive ( void )
{
  return tvheadend_is_running() &&
         atomic_get(&xmltv_source_running) && atomic_get(&epggrab_running);
}

static void
xmltv_source_set_status ( xmltv_source_t *xs, const char *status )
{
  free(xs->xs_last_status);
  xs->xs_last_status = status ? strdup(status) : NULL;
  idnode_notify_changed(&xs->xs_id);
}

static int
xs_buf_append ( xs_buf_t *b, const void *data, size_t len )
{
  size_t nsize;
  char *n;

  if (b->len + len > XS_MAX_SIZE)
    return -EFBIG;
  if (b->len + len + 1 > b->size) {
    nsize = MAX(b->size * 2, b->len + len + 1);
    nsize = MAX(nsize, (size_t)XS_CHUNK);
    if ((n = realloc(b->data, nsize)) == NULL)
      return -ENOMEM;
    b->data = n;
    b->size = nsize;
  }
  memcpy(b->data + b->len, data, len);
  b->len += len;
  b->data[b->len] = '\0';
  return 0;
}

static void
xs_buf_free ( xs_buf_t *b )
{
  free(b->data);
  memset(b, 0, sizeof(*b));
}

/*
 * Read whole descriptor contents (non-blocking, with deadline)
 */
static int
xs_read_fd ( int fd, int64_t deadline, xs_buf_t *b,
             char *err, size_t errlen )
{
  char buf[XS_CHUNK];
  struct pollfd pfd;
  ssize_t len;
  int r;

  fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
  while (1) {
    if (!xmltv_source_alive()) {
      snprintf(err, errlen, "cancelled");
      return -1;
    }
    if (mclk() >= deadline) {
      snprintf(err, errlen, "timeout");
      return -1;
    }
    pfd.fd = fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    r = poll(&pfd, 1, 500);
    if (r < 0) {
      if (ERRNO_AGAIN(errno))
        continue;
      snprintf(err, errlen, "poll failed: %s", strerror(errno));
      return -1;
    }
    if (r == 0)
      continue;
    len = read(fd, buf, sizeof(buf));
    if (len == 0)
      return 0;
    if (len < 0) {
      if (ERRNO_AGAIN(errno))
        continue;
      snprintf(err, errlen, "read failed: %s", strerror(errno));
      return -1;
    }
    if ((r = xs_buf_append(b, buf, len)) < 0) {
      snprintf(err, errlen, "%s", r == -EFBIG ? "data too large" : "out of memory");
      return -1;
    }
  }
}

/* **************************************************************************
 * Fetch: file
 * *************************************************************************/

static int
xs_fetch_file ( const char *target, int64_t deadline, xs_buf_t *b,
                char *err, size_t errlen )
{
  char *path;
  int fd, r;

  if (strncmp(target, "file://", 7) == 0) {
    path = tvh_strdupa(target + 7);
    http_deescape(path);
  } else {
    path = tvh_strdupa(target);
  }
  fd = tvh_open(path, O_RDONLY, 0);
  if (fd < 0) {
    snprintf(err, errlen, "unable to open '%s': %s", path, strerror(errno));
    return -1;
  }
  r = xs_read_fd(fd, deadline, b, err, errlen);
  close(fd);
  return r;
}

/* **************************************************************************
 * Fetch: pipe
 * *************************************************************************/

static int
xs_fetch_pipe ( const char *target, const char *uuid, int64_t deadline,
                xs_buf_t *b, char *err, size_t errlen )
{
  th_pipe_t p = { .rd = -1, .wr = -1 };
  char **argv = NULL, *envp[2], envbuf[128], errtxt[128];
  pid_t pid = -1;
  int wd = -1, r = -1, i;

  if (strncmp(target, "pipe://", 7) == 0)
    target += 7;
  errtxt[0] = '\0';

  if (spawn_parse_args(&argv, 64, target, NULL)) {
    snprintf(err, errlen, "unable to parse arguments");
    goto out;
  }
  if (tvh_pipe(0, &p)) {
    snprintf(err, errlen, "unable to create pipe");
    goto out;
  }
  snprintf(envbuf, sizeof(envbuf), "TVH_EPGGRAB_SOURCE=%s", uuid);
  envp[0] = envbuf;
  envp[1] = NULL;
  if (spawn_with_passthrough(argv[0], argv, envp, p.wr, &wd, &pid, 1)) {
    snprintf(err, errlen, "unable to execute '%s'", argv[0]);
    pid = -1;
    goto out;
  }
  close(p.wr);
  p.wr = -1;
  close(wd); /* no input for the command */
  wd = -1;

  if (xs_read_fd(p.rd, deadline, b, err, errlen))
    goto out;

  while ((r = spawn_reap(pid, errtxt, sizeof(errtxt))) == -EAGAIN) {
    if (mclk() >= deadline || !xmltv_source_alive()) {
      snprintf(err, errlen, "timeout");
      r = -1;
      goto out;
    }
    tvh_safe_usleep(20000);
  }
  pid = -1;
  if (r == -ECHILD)
    r = 0; /* reaped elsewhere, status unknown */
  if (r) {
    snprintf(err, errlen, "%s", errtxt[0] ? errtxt : "command failed");
    r = -1;
  }

out:
  if (pid > 0) {
    spawn_kill(pid, SIGKILL, 1);
    for (i = 0; i < 100; i++) {
      if (spawn_reap(pid, NULL, 0) != -EAGAIN)
        break;
      tvh_safe_usleep(20000);
    }
  }
  if (wd >= 0)
    close(wd);
  if (p.rd >= 0)
    close(p.rd);
  if (p.wr >= 0)
    close(p.wr);
  if (argv)
    spawn_free_args(argv);
  return r ? -1 : 0;
}

/* **************************************************************************
 * Fetch: url (http_client)
 * *************************************************************************/

typedef struct xs_http {
  tvh_mutex_t lock;
  tvh_cond_t  cond;
  int         done;
  int         code;
  int         error;
  int         overflow;
  xs_buf_t    buf;
} xs_http_t;

static int
xs_http_is_redirect ( int code )
{
  return code == HTTP_STATUS_MOVED ||
         code == HTTP_STATUS_FOUND ||
         code == HTTP_STATUS_SEE_OTHER ||
         code == HTTP_STATUS_NOT_MODIFIED;
}

static int
xs_http_data_received ( http_client_t *hc, void *data, size_t len )
{
  xs_http_t *h = hc->hc_aux;
  int r;

  if (hc->hc_code != HTTP_STATUS_OK)
    return 0; /* ignore bodies of redirects and errors */
  tvh_mutex_lock(&h->lock);
  r = xs_buf_append(&h->buf, data, len);
  if (r < 0)
    h->overflow = r;
  tvh_mutex_unlock(&h->lock);
  return r < 0 ? r : 0;
}

static int
xs_http_data_complete ( http_client_t *hc )
{
  xs_http_t *h = hc->hc_aux;

  if (xs_http_is_redirect(hc->hc_code) &&
      http_arg_get(&hc->hc_args, "Location") != NULL)
    return 0; /* handled by the http client (hc_handle_location) */
  tvh_mutex_lock(&h->lock);
  if (!h->done) {
    h->code = hc->hc_code;
    h->done = 1;
    tvh_cond_signal(&h->cond, 0);
  }
  tvh_mutex_unlock(&h->lock);
  return 0;
}

static void
xs_http_conn_closed ( http_client_t *hc, int err )
{
  xs_http_t *h = hc->hc_aux;

  /* the old connection is closed (without error) when following a redirect */
  if (err == 0 && xs_http_is_redirect(hc->hc_code))
    return;
  tvh_mutex_lock(&h->lock);
  if (!h->done) {
    h->code = hc->hc_code;
    h->error = err ? err : ECONNRESET;
    h->done = 1;
    tvh_cond_signal(&h->cond, 0);
  }
  tvh_mutex_unlock(&h->lock);
}

static int
xs_fetch_url ( const char *target, int64_t deadline, xs_buf_t *b,
               char *err, size_t errlen )
{
  http_client_t *hc;
  xs_http_t h;
  url_t u;
  int r = -1, res;

  memset(&h, 0, sizeof(h));
  tvh_mutex_init(&h.lock, NULL);
  tvh_cond_init(&h.cond, 1);
  urlinit(&u);

  if (urlparse(target, &u) < 0 || u.host == NULL) {
    snprintf(err, errlen, "invalid url");
    goto out;
  }
  hc = http_client_connect(&h, HTTP_VERSION_1_1, u.scheme, u.host, u.port, NULL);
  if (hc == NULL) {
    snprintf(err, errlen, "unable to connect to '%s'", u.host);
    goto out;
  }
  hc->hc_handle_location = 1;
  hc->hc_data_received   = xs_http_data_received;
  hc->hc_data_complete   = xs_http_data_complete;
  hc->hc_conn_closed     = xs_http_conn_closed;
  http_client_register(hc);
  if (http_client_simple(hc, &u) < 0) {
    http_client_close(hc);
    snprintf(err, errlen, "unable to send http request");
    goto out;
  }

  tvh_mutex_lock(&h.lock);
  while (!h.done) {
    if (!xmltv_source_alive()) {
      snprintf(err, errlen, "cancelled");
      break;
    }
    if (mclk() >= deadline) {
      snprintf(err, errlen, "timeout");
      break;
    }
    tvh_cond_timedwait(&h.cond, &h.lock, mclk() + ms2mono(500));
    if (h.done)
      break;
    /* TLS and redirect failures shut down the client without any callback */
    tvh_mutex_unlock(&h.lock);
    tvh_mutex_lock(&hc->hc_mutex);
    res = hc->hc_shutdown ? hc->hc_result : 0;
    tvh_mutex_unlock(&hc->hc_mutex);
    tvh_mutex_lock(&h.lock);
    if (res < 0) {
      snprintf(err, errlen, "connection or TLS error: %s", strerror(-res));
      break;
    }
  }
  tvh_mutex_unlock(&h.lock);

  /* no more callbacks after this call (but it may invoke hc_conn_closed) */
  http_client_close(hc);

  if (h.overflow) {
    snprintf(err, errlen, "%s",
             h.overflow == -EFBIG ? "data too large" : "out of memory");
  } else if (err[0]) {
    /* cancelled, timeout or failed (see above) */
  } else if (h.error) {
    snprintf(err, errlen, "connection error: %s", strerror(h.error));
  } else if (h.code != HTTP_STATUS_OK) {
    snprintf(err, errlen, "http error %d", h.code);
  } else {
    *b = h.buf;
    memset(&h.buf, 0, sizeof(h.buf));
    r = 0;
  }

out:
  xs_buf_free(&h.buf);
  urlreset(&u);
  tvh_cond_destroy(&h.cond);
  tvh_mutex_destroy(&h.lock);
  return r;
}

/* **************************************************************************
 * Gzip
 * *************************************************************************/

static int
xs_is_gzip ( const xs_buf_t *b )
{
  return b->len >= 2 &&
         (uint8_t)b->data[0] == 0x1f && (uint8_t)b->data[1] == 0x8b;
}

#if ENABLE_ZLIB
static int
xs_gunzip ( xs_buf_t *b, char *err, size_t errlen )
{
  xs_buf_t out = { 0 };
  uint8_t chunk[XS_CHUNK];
  z_stream z;
  int r;

  memset(&z, 0, sizeof(z));
  if (inflateInit2(&z, 16 + MAX_WBITS) != Z_OK) {
    snprintf(err, errlen, "gzip: init failed");
    return -1;
  }
  z.next_in  = (Bytef *)b->data;
  z.avail_in = b->len;
  do {
    z.next_out  = chunk;
    z.avail_out = sizeof(chunk);
    r = inflate(&z, Z_NO_FLUSH);
    if (r != Z_OK && r != Z_STREAM_END) {
      snprintf(err, errlen, "gzip: %s", z.msg ? z.msg : "inflate failed");
      goto fail;
    }
    if (xs_buf_append(&out, chunk, sizeof(chunk) - z.avail_out) < 0) {
      snprintf(err, errlen, "gzip: data too large");
      goto fail;
    }
    /* concatenated gzip members */
    if (r == Z_STREAM_END && z.avail_in > 0) {
      if (inflateReset(&z) != Z_OK) {
        snprintf(err, errlen, "gzip: reset failed");
        goto fail;
      }
      r = Z_OK;
    }
  } while (r != Z_STREAM_END);
  inflateEnd(&z);
  xs_buf_free(b);
  *b = out;
  return 0;

fail:
  inflateEnd(&z);
  xs_buf_free(&out);
  return -1;
}
#else
static int
xs_gunzip ( xs_buf_t *b, char *err, size_t errlen )
{
  snprintf(err, errlen, "gzip: not supported (no zlib)");
  return -1;
}
#endif

/* **************************************************************************
 * Grab (fetch thread, global_lock is not held)
 * *************************************************************************/

static char *
xmltv_source_grab
  ( epggrab_module_int_t *mod, const char *name, const char *uuid,
    int kind, const char *target, int timeout )
{
  static const char *kinds[] = { "url", "file", "pipe" };
  epggrab_stats_t stats;
  xs_buf_t b = { 0 };
  htsmsg_t *data;
  int64_t deadline, tm1, tm2;
  size_t rawlen;
  char err[256], res[256];
  int r, gz = 0;

  err[0] = '\0';
  timeout = MINMAX(timeout, 5, 24 * 3600);
  deadline = mclk() + sec2mono(timeout);
  tm1 = getfastmonoclock();

  tvhinfo(LS_XMLTV, "%s: fetching %s '%s'", name,
          kinds[MINMAX(kind, XS_KIND_URL, XS_KIND_PIPE)], target);

  switch (kind) {
  case XS_KIND_FILE:
    r = xs_fetch_file(target, deadline, &b, err, sizeof(err));
    break;
  case XS_KIND_PIPE:
    r = xs_fetch_pipe(target, uuid, deadline, &b, err, sizeof(err));
    break;
  case XS_KIND_URL:
    r = xs_fetch_url(target, deadline, &b, err, sizeof(err));
    break;
  default:
    snprintf(err, sizeof(err), "unknown source type");
    r = -1;
    break;
  }
  if (r == 0 && b.len == 0) {
    snprintf(err, sizeof(err), "no data");
    r = -1;
  }
  rawlen = b.len;
  if (r == 0 && xs_is_gzip(&b)) {
    gz = 1;
    r = xs_gunzip(&b, err, sizeof(err));
  }
  if (r) {
    xs_buf_free(&b);
    tvherror(LS_XMLTV, "%s: fetch failed: %s", name, err);
    snprintf(res, sizeof(res), "Failed: %s", err);
    return strdup(res);
  }

  tvhinfo(LS_XMLTV, "%s: fetched %zu bytes%s", name, rawlen,
          gz ? " (gzip)" : "");

  /* Translate (incl. the XMLTV post-processing hook) and parse */
  data = mod->trans(mod, b.data); /* takes the buffer ownership */
  if (data == NULL) {
    snprintf(res, sizeof(res), "Failed: invalid XMLTV data (%zu bytes)", rawlen);
    return strdup(res);
  }
  epggrab_module_parse_stats(mod, data, &stats);
  tm2 = getfastmonoclock();

  snprintf(res, sizeof(res),
           "OK: %zu bytes%s, %d channels, %d broadcasts "
           "(%d new, %d modified), %"PRId64" sec",
           rawlen, gz ? " (gzip)" : "",
           stats.channels.total, stats.broadcasts.total,
           stats.broadcasts.created, stats.broadcasts.modified,
           mono2sec(tm2 - tm1));
  return strdup(res);
}

static void *
xmltv_source_thread ( void *aux )
{
  xmltv_source_t *xs;
  epggrab_module_int_t *mod;
  char *target, *name, *status, ubuf[UUID_HEX_SIZE];
  int kind, timeout;

  tvh_mutex_lock(&global_lock);
  while (atomic_get(&xmltv_source_running)) {
    xs = TAILQ_FIRST(&xmltv_source_queue);
    if (xs == NULL) {
      tvh_cond_wait(&xmltv_source_cond, &global_lock);
      continue;
    }
    TAILQ_REMOVE(&xmltv_source_queue, xs, xs_qlink);
    xs->xs_state = XS_STATE_RUNNING;
    xmltv_source_set_status(xs, "Running");

    /* Snapshot */
    mod     = xs->xs_mod;
    kind    = xs->xs_kind;
    timeout = xs->xs_timeout;
    target  = strdup(xs->xs_target ?: "");
    name    = strdup(mod->name ?: "");
    idnode_uuid_as_str(&xs->xs_id, ubuf);
    tvh_mutex_unlock(&global_lock);

    if (target[0])
      status = xmltv_source_grab(mod, name, ubuf, kind, target, timeout);
    else
      status = strdup("Failed: no target configured");
    free(target);
    free(name);

    tvh_mutex_lock(&global_lock);
    xs->xs_state = XS_STATE_IDLE;
    if (xs->xs_deleted) {
      /* deleted while running - finish the deferred destroy */
      xmltv_source_free(xs);
      free(status);
      continue;
    }
    xs->xs_last_run = gclk();
    xmltv_source_set_status(xs, status);
    free(status);
  }
  tvh_mutex_unlock(&global_lock);
  return NULL;
}

/* **************************************************************************
 * Scheduling (global_lock is held)
 * *************************************************************************/

static int
xmltv_source_enqueue ( xmltv_source_t *xs, int force )
{
  lock_assert(&global_lock);

  if (xs->xs_deleted)
    return ENOENT;
  if (!force && !xs->xs_mod->enabled)
    return 0;
  if (xs->xs_state != XS_STATE_IDLE)
    return 0; /* already queued or running */
  xs->xs_state = XS_STATE_QUEUED;
  TAILQ_INSERT_TAIL(&xmltv_source_queue, xs, xs_qlink);
  tvh_cond_signal(&xmltv_source_cond, 0);
  xmltv_source_set_status(xs, "Queued");
  return 0;
}

static void xmltv_source_timer_cb ( void *aux );

static void
xmltv_source_arm ( xmltv_source_t *xs )
{
  time_t t, now = gclk();

  gtimer_disarm(&xs->xs_timer);
  /* note: the enabled flag is checked when the timer fires (it can be
   *       also changed from the EPG Grabber Modules tab) */
  if (xs->xs_deleted || xs->xs_cron_multi == NULL)
    return;
  if (cron_multi_next(xs->xs_cron_multi, now, &t))
    return;
  if (t <= now)
    t = now + 60;
  gtimer_arm_absn(&xs->xs_timer, xmltv_source_timer_cb, xs, t);
}

static void
xmltv_source_timer_cb ( void *aux )
{
  xmltv_source_t *xs = aux;

  xmltv_source_enqueue(xs, 0);
  xmltv_source_arm(xs);
}

/* **************************************************************************
 * Create / delete (global_lock is held)
 * *************************************************************************/

static void
xmltv_source_free ( xmltv_source_t *xs )
{
  if (xs->xs_mod) {
    epggrab_module_destroy((epggrab_module_t *)xs->xs_mod, xs->xs_delconf);
    xs->xs_mod = NULL;
    if (xs->xs_delconf)
      idnode_changed(&epggrab_conf.idnode); /* drop the module settings */
  }
  free(xs->xs_cron_multi);
  free(xs->xs_target);
  free(xs->xs_cron);
  free(xs->xs_comment);
  free(xs->xs_last_status);
  free(xs);
}

static void
xmltv_source_delete ( xmltv_source_t *xs, int delconf )
{
  char ubuf[UUID_HEX_SIZE];

  lock_assert(&global_lock);

  if (delconf)
    hts_settings_remove(XS_CONFIG_PATH "/%s",
                        idnode_uuid_as_str(&xs->xs_id, ubuf));
  gtimer_disarm(&xs->xs_timer);
  if (xs->xs_state == XS_STATE_QUEUED) {
    TAILQ_REMOVE(&xmltv_source_queue, xs, xs_qlink);
    xs->xs_state = XS_STATE_IDLE;
  }
  TAILQ_REMOVE(&xmltv_sources, xs, xs_link);
  idnode_unlink(&xs->xs_id);
  xs->xs_deleted = 1;
  xs->xs_delconf = delconf;
  if (xs->xs_state == XS_STATE_RUNNING)
    return; /* freed by the fetch thread */
  xmltv_source_free(xs);
}

static xmltv_source_t *
xmltv_source_create0 ( const char *uuid, htsmsg_t *conf )
{
  xmltv_source_t *xs;
  epggrab_module_int_t *mod;
  char id[64], ubuf[UUID_HEX_SIZE];

  lock_assert(&global_lock);

  xs = calloc(1, sizeof(*xs));
  xs->xs_kind    = XS_KIND_URL;
  xs->xs_timeout = XS_DEFAULT_TIMEOUT;
  xs->xs_cron    = strdup(XS_DEFAULT_CRON);

  if (idnode_insert(&xs->xs_id, uuid, &epggrab_xmltv_source_class, 0)) {
    if (uuid)
      tvherror(LS_XMLTV, "invalid source uuid '%s'", uuid);
    free(xs->xs_cron);
    free(xs);
    return NULL;
  }

  /* Backing grabber module */
  snprintf(id, sizeof(id), "xmltv-src-%s", idnode_uuid_as_str(&xs->xs_id, ubuf));
  mod = epggrab_module_int_create(NULL, &epggrab_mod_int_xmltv_class,
                                  id, LS_XMLTV, "xmltv", "XMLTV source", 3,
                                  "", NULL, xmltv_parse, NULL);
  mod->dynamic = 1;
  mod->enabled = 1;
  xs->xs_mod = mod;

  TAILQ_INSERT_TAIL(&xmltv_sources, xs, xs_link);

  if (conf)
    idnode_load(&xs->xs_id, conf);
  mod->match_changed = 0;

  return xs;
}

/*
 * Propagate the source configuration to the backing module / scheduler
 */
static void
xmltv_source_apply ( xmltv_source_t *xs )
{
  epggrab_module_int_t *mod = xs->xs_mod;

  free((char *)mod->path);
  mod->path = strdup(xs->xs_target ?: "");
  if (mod->name == NULL || mod->name[0] == '\0') {
    free((char *)mod->name);
    mod->name = strdup("XMLTV source");
  }
  epggrab_activate_module((epggrab_module_t *)mod, mod->enabled);

  free(xs->xs_cron_multi);
  xs->xs_cron_multi = cron_multi_set(xs->xs_cron);
  xmltv_source_arm(xs);
}

/* **************************************************************************
 * Class
 * *************************************************************************/

static htsmsg_t *
xmltv_source_class_save ( idnode_t *self, char *filename, size_t fsize )
{
  htsmsg_t *c = htsmsg_create_map();
  char ubuf[UUID_HEX_SIZE];

  idnode_save(self, c);
  if (filename)
    snprintf(filename, fsize, XS_CONFIG_PATH "/%s",
             idnode_uuid_as_str(self, ubuf));
  return c;
}

static void
xmltv_source_class_delete ( idnode_t *self )
{
  xmltv_source_delete((xmltv_source_t *)self, 1);
}

static void
xmltv_source_class_changed ( idnode_t *self )
{
  xmltv_source_t *xs = (xmltv_source_t *)self;
  epggrab_module_t *mod = (epggrab_module_t *)xs->xs_mod;

  xmltv_source_apply(xs);
  if (mod->match_changed) {
    mod->match_changed = 0;
    epggrab_channel_module_rematch(mod);
  }
  /* persist the backing module settings (epggrab/config) */
  idnode_changed(&epggrab_conf.idnode);
}

static void
xmltv_source_class_get_title
  ( idnode_t *self, const char *lang, char *dst, size_t dstsize )
{
  xmltv_source_t *xs = (xmltv_source_t *)self;
  snprintf(dst, dstsize, "%s", xs->xs_mod->name ?: "");
}

static htsmsg_t *
xmltv_source_class_kind_list ( void *o, const char *lang )
{
  static const struct strtab tab[] = {
    { N_("URL (http/https)"), XS_KIND_URL },
    { N_("File"),             XS_KIND_FILE },
    { N_("Pipe (command)"),   XS_KIND_PIPE },
  };
  return strtab2htsmsg(tab, 1, lang);
}

/*
 * Proxies to the backing module
 */
#define XS_MOD(o) (((xmltv_source_t *)(o))->xs_mod)

#define XS_PROXY_INT(field, rematch) \
static const void * \
xmltv_source_class_##field##_get ( void *o ) \
{ \
  return &XS_MOD(o)->field; \
} \
static int \
xmltv_source_class_##field##_set ( void *o, const void *v ) \
{ \
  epggrab_module_int_t *mod = XS_MOD(o); \
  int n = *(const int *)v; \
  if (mod->field == n) \
    return 0; \
  mod->field = n; \
  if (rematch) \
    mod->match_changed = 1; \
  return 1; \
}

XS_PROXY_INT(enabled, 0)
XS_PROXY_INT(priority, 0)
XS_PROXY_INT(match_keys_epgid, 1)
XS_PROXY_INT(match_keys_number, 1)
XS_PROXY_INT(match_keys_name, 1)
XS_PROXY_INT(match_require_all, 1)
XS_PROXY_INT(match_name_mode, 1)
XS_PROXY_INT(match_variants, 1)
XS_PROXY_INT(postproc_timeout, 0)
XS_PROXY_INT(postproc_abort_on_fail, 0)
XS_PROXY_INT(xmltv_chnum, 0)
XS_PROXY_INT(xmltv_scrape_extra, 0)
XS_PROXY_INT(xmltv_scrape_onto_desc, 0)
XS_PROXY_INT(xmltv_use_category_not_genre, 0)

static int
xmltv_source_set_str ( char **dst, const char *s )
{
  if (strcmp(*dst ?: "", s ?: "") == 0)
    return 0;
  free(*dst);
  *dst = s && s[0] ? strdup(s) : NULL;
  return 1;
}

static const void *
xmltv_source_class_name_get ( void *o )
{
  prop_ptr = XS_MOD(o)->name ?: "";
  return &prop_ptr;
}

static int
xmltv_source_class_name_set ( void *o, const void *v )
{
  epggrab_module_int_t *mod = XS_MOD(o);
  const char *s = v;
  char *n = (char *)mod->name;
  int r;

  if (s == NULL || s[0] == '\0')
    s = "XMLTV source";
  r = xmltv_source_set_str(&n, s);
  mod->name = n;
  return r;
}

static const void *
xmltv_source_class_postproc_cmd_get ( void *o )
{
  prop_ptr = XS_MOD(o)->postproc_cmd ?: "";
  return &prop_ptr;
}

static int
xmltv_source_class_postproc_cmd_set ( void *o, const void *v )
{
  return xmltv_source_set_str(&XS_MOD(o)->postproc_cmd, v);
}

static const void *
xmltv_source_class_match_tags_get ( void *o )
{
  return epggrab_mod_class_match_tags_get(XS_MOD(o));
}

static int
xmltv_source_class_match_tags_set ( void *o, const void *v )
{
  epggrab_module_int_t *mod = XS_MOD(o);
  if (!epggrab_mod_class_match_tags_set(mod, v))
    return 0;
  mod->match_changed = 1;
  return 1;
}

static char *
xmltv_source_class_match_tags_rend ( void *o, const char *lang )
{
  return epggrab_mod_class_match_tags_rend(XS_MOD(o), lang);
}

static const void *
xmltv_source_class_module_get ( void *o )
{
  prop_ptr = XS_MOD(o)->id;
  return &prop_ptr;
}

#define XS_PROXY_GETSET(field) \
  .get = xmltv_source_class_##field##_get, \
  .set = xmltv_source_class_##field##_set

const idclass_t epggrab_xmltv_source_class = {
  .ic_class      = "epggrab_xmltv_source",
  .ic_caption    = N_("Channels / EPG - EPG Sources"),
  .ic_event      = "epggrab_xmltv_source",
  .ic_perm_def   = ACCESS_ADMIN,
  .ic_save       = xmltv_source_class_save,
  .ic_delete     = xmltv_source_class_delete,
  .ic_changed    = xmltv_source_class_changed,
  .ic_get_title  = xmltv_source_class_get_title,
  .ic_groups     = (const property_group_t[]) {
    { .name = N_("Source"),           .number = 1 },
    { .name = N_("Schedule"),         .number = 2 },
    { .name = N_("Channel Matching"), .number = 3 },
    { .name = N_("XMLTV Parsing"),    .number = 4 },
    { .name = N_("Post-processing"),  .number = 5 },
    { .name = N_("Status"),           .number = 6 },
    {}
  },
  .ic_properties = (const property_t[]){
    {
      .type   = PT_BOOL,
      .id     = "enabled",
      .name   = N_("Enabled"),
      .desc   = N_("Enable/disable the EPG source."),
      XS_PROXY_GETSET(enabled),
      .def.i  = 1,
      .group  = 1,
    },
    {
      .type   = PT_STR,
      .id     = "name",
      .name   = N_("Name"),
      .desc   = N_("The EPG source name."),
      XS_PROXY_GETSET(name),
      .def.s  = "XMLTV source",
      .group  = 1,
    },
    {
      .type   = PT_INT,
      .id     = "priority",
      .name   = N_("Priority"),
      .desc   = N_("Grabber priority. The EPG data from the source "
                   "with the highest value are preferred."),
      XS_PROXY_GETSET(priority),
      .def.i  = 3,
      .group  = 1,
    },
    {
      .type   = PT_INT,
      .id     = "kind",
      .name   = N_("Type"),
      .desc   = N_("URL: download the XMLTV data using HTTP/HTTPS. "
                   "File: read a local file. "
                   "Pipe: run the command and read its standard output. "
                   "Gzip compressed data are detected automatically."),
      .off    = offsetof(xmltv_source_t, xs_kind),
      .list   = xmltv_source_class_kind_list,
      .def.i  = XS_KIND_URL,
      .opts   = PO_DOC_NLIST,
      .group  = 1,
    },
    {
      .type   = PT_STR,
      .id     = "target",
      .name   = N_("URL / Path / Command"),
      .desc   = N_("The URL (http://, https://), the file path "
                   "(optionally file://) or the command line "
                   "(optionally pipe://) depending on the type."),
      .off    = offsetof(xmltv_source_t, xs_target),
      .opts   = PO_TRIM,
      .group  = 1,
    },
    {
      .type   = PT_INT,
      .id     = "timeout",
      .name   = N_("Timeout (seconds)"),
      .desc   = N_("Maximum time to fetch the data."),
      .off    = offsetof(xmltv_source_t, xs_timeout),
      .def.i  = XS_DEFAULT_TIMEOUT,
      .opts   = PO_ADVANCED,
      .group  = 1,
    },
    {
      .type   = PT_STR,
      .id     = "comment",
      .name   = N_("Comment"),
      .desc   = N_("Free-form text field, enter whatever you like."),
      .off    = offsetof(xmltv_source_t, xs_comment),
      .group  = 1,
    },
    {
      .type   = PT_STR,
      .id     = "module",
      .name   = N_("Grabber module"),
      .desc   = N_("The identifier of the backing EPG grabber module."),
      .get    = xmltv_source_class_module_get,
      .opts   = PO_RDONLY | PO_NOSAVE | PO_EXPERT,
      .group  = 1,
    },
    {
      .type   = PT_STR,
      .id     = "cron",
      .name   = N_("Cron multi-line"),
      .desc   = N_("Multiple lines of the cron time specification. "
                   "The default is to fetch the data twice a day."),
      .off    = offsetof(xmltv_source_t, xs_cron),
      .def.s  = XS_DEFAULT_CRON,
      .opts   = PO_MULTILINE,
      .group  = 2,
    },
    {
      .type   = PT_STR,
      .islist = 1,
      .id     = "match_tags",
      .name   = N_("Match only tagged channels"),
      .desc   = N_("If set, the automatic EPG channel matching considers "
                   "only channels carrying at least one of the selected "
                   "channel tags. Manual mappings are not affected."),
      XS_PROXY_GETSET(match_tags),
      .list   = channel_tag_class_get_list,
      .rend   = xmltv_source_class_match_tags_rend,
      .opts   = PO_ADVANCED,
      .group  = 3,
    },
    {
      .type   = PT_BOOL,
      .id     = "match_keys_epgid",
      .name   = N_("Match by EPG ID"),
      .desc   = N_("Use the EPG ID to match the EPG data to channels."),
      XS_PROXY_GETSET(match_keys_epgid),
      .def.i  = 1,
      .opts   = PO_ADVANCED,
      .group  = 3,
    },
    {
      .type   = PT_BOOL,
      .id     = "match_keys_number",
      .name   = N_("Match by channel number"),
      .desc   = N_("Use the channel number to match the EPG data to channels."),
      XS_PROXY_GETSET(match_keys_number),
      .def.i  = 1,
      .opts   = PO_ADVANCED,
      .group  = 3,
    },
    {
      .type   = PT_BOOL,
      .id     = "match_keys_name",
      .name   = N_("Match by channel name"),
      .desc   = N_("Use the channel name to match the EPG data to channels."),
      XS_PROXY_GETSET(match_keys_name),
      .def.i  = 1,
      .opts   = PO_ADVANCED,
      .group  = 3,
    },
    {
      .type   = PT_BOOL,
      .id     = "match_require_all",
      .name   = N_("Require all match keys"),
      .desc   = N_("A channel is matched only when all enabled keys "
                   "(EPG ID, number, name) match."),
      XS_PROXY_GETSET(match_require_all),
      .opts   = PO_ADVANCED,
      .group  = 3,
    },
    {
      .type   = PT_INT,
      .id     = "match_name_mode",
      .name   = N_("Name match mode"),
      .desc   = N_("Exact: case-insensitive name comparison. "
                   "Normalized: ignore quality and country decorations. "
                   "Fuzzy: normalized names scored by common words."),
      XS_PROXY_GETSET(match_name_mode),
      .list   = epggrab_mod_class_match_name_mode_list,
      .opts   = PO_ADVANCED,
      .group  = 3,
    },
    {
      .type   = PT_BOOL,
      .id     = "match_variants",
      .name   = N_("Map to all channel variants"),
      .desc   = N_("Allow one EPG channel to be mapped automatically to "
                   "multiple channels sharing the same (normalized) name."),
      XS_PROXY_GETSET(match_variants),
      .def.i  = 1,
      .opts   = PO_ADVANCED,
      .group  = 3,
    },
    {
      .type   = PT_INT,
      .id     = "dn_chnum",
      .name   = N_("Channel numbers (heuristic)"),
      .desc   = N_("Try to obtain channel numbers from the display-name "
                   "xml tag."),
      XS_PROXY_GETSET(xmltv_chnum),
      .list   = xmltv_dn_chnum_list,
      .opts   = PO_ADVANCED | PO_DOC_NLIST,
      .group  = 4,
    },
    {
      .type   = PT_BOOL,
      .id     = "scrape_extra",
      .name   = N_("Scrape credits and extra information"),
      .desc   = N_("Obtain list of credits (actors, etc.), keywords and "
                   "extra information from the xml tags (if available)."),
      XS_PROXY_GETSET(xmltv_scrape_extra),
      .opts   = PO_ADVANCED,
      .group  = 4,
    },
    {
      .type   = PT_BOOL,
      .id     = "scrape_onto_desc",
      .name   = N_("Alter programme description to include detailed information"),
      .desc   = N_("Append credits, keywords and categories to the "
                   "programme description (for legacy clients)."),
      XS_PROXY_GETSET(xmltv_scrape_onto_desc),
      .opts   = PO_ADVANCED,
      .group  = 4,
    },
    {
      .type   = PT_BOOL,
      .id     = "use_category_not_genre",
      .name   = N_("Use category instead of genre"),
      .desc   = N_("Use the category tags and do not map them to the DVB "
                   "genres."),
      XS_PROXY_GETSET(xmltv_use_category_not_genre),
      .opts   = PO_ADVANCED,
      .group  = 4,
    },
    {
      .type   = PT_STR,
      .id     = "postproc_cmd",
      .name   = N_("Post-processing command"),
      .desc   = N_("Command used to filter the fetched XMLTV data "
                   "(standard input to standard output). If empty, the "
                   "global command from the EPG grabber configuration "
                   "is used."),
      XS_PROXY_GETSET(postproc_cmd),
      .opts   = PO_EXPERT,
      .group  = 5,
    },
    {
      .type   = PT_INT,
      .id     = "postproc_timeout",
      .name   = N_("Post-processing timeout (seconds)"),
      .desc   = N_("Maximum time the post-processing command may run."),
      XS_PROXY_GETSET(postproc_timeout),
      .def.i  = 60,
      .opts   = PO_EXPERT,
      .group  = 5,
    },
    {
      .type   = PT_BOOL,
      .id     = "postproc_abort_on_fail",
      .name   = N_("Drop data on post-processing failure"),
      .desc   = N_("If the post-processing command fails, drop the "
                   "fetched data. Otherwise the original data are used."),
      XS_PROXY_GETSET(postproc_abort_on_fail),
      .opts   = PO_EXPERT,
      .group  = 5,
    },
    {
      .type   = PT_TIME,
      .id     = "last_run",
      .name   = N_("Last run"),
      .desc   = N_("The time of the last fetch."),
      .off    = offsetof(xmltv_source_t, xs_last_run),
      .opts   = PO_RDONLY | PO_NOSAVE,
      .group  = 6,
    },
    {
      .type   = PT_STR,
      .id     = "last_status",
      .name   = N_("Status"),
      .desc   = N_("The result of the last fetch."),
      .off    = offsetof(xmltv_source_t, xs_last_status),
      .opts   = PO_RDONLY | PO_NOSAVE,
      .group  = 6,
    },
    {}
  }
};

/* **************************************************************************
 * Public interface (global_lock is held)
 * *************************************************************************/

void
epggrab_xmltv_source_grid
  ( idnode_set_t *ins, idnode_filter_t *filter, const char *lang )
{
  xmltv_source_t *xs;

  TAILQ_FOREACH(xs, &xmltv_sources, xs_link)
    idnode_set_add(ins, &xs->xs_id, filter, lang);
}

idnode_t *
epggrab_xmltv_source_create ( htsmsg_t *conf )
{
  xmltv_source_t *xs;

  if ((xs = xmltv_source_create0(NULL, conf)) == NULL)
    return NULL;
  idnode_changed(&xs->xs_id); /* apply + save */
  return &xs->xs_id;
}

int
epggrab_xmltv_source_run ( const char *uuid )
{
  xmltv_source_t *xs;

  xs = idnode_find(uuid, &epggrab_xmltv_source_class, NULL);
  if (xs == NULL)
    return ENOENT;
  return xmltv_source_enqueue(xs, 1);
}

/* **************************************************************************
 * Init / load / done
 * *************************************************************************/

void
xmltv_source_init ( void )
{
  htsmsg_t *c, *e;
  htsmsg_field_t *f;

  TAILQ_INIT(&xmltv_sources);
  TAILQ_INIT(&xmltv_source_queue);
  tvh_cond_init(&xmltv_source_cond, 1);

  /* Create the sources (and backing modules) before the epggrab
   * configuration is loaded, so the module settings are restored */
  if ((c = hts_settings_load(XS_CONFIG_PATH)) != NULL) {
    HTSMSG_FOREACH(f, c)
      if ((e = htsmsg_field_get_map(f)) != NULL)
        xmltv_source_create0(htsmsg_field_name(f), e);
    htsmsg_destroy(c);
  }

  atomic_set(&xmltv_source_running, 1);
  tvh_thread_create(&xmltv_source_tid, NULL, xmltv_source_thread,
                    NULL, "epgxsrc");
}

void
xmltv_source_load ( void )
{
  xmltv_source_t *xs;
  int delay = 60;

  TAILQ_FOREACH(xs, &xmltv_sources, xs_link) {
    xs->xs_mod->match_changed = 0;
    xmltv_source_apply(xs);
    /* Initial fetch at start-up (staggered) */
    if (epggrab_conf.int_initial && xs->xs_mod->enabled) {
      gtimer_arm_rel(&xs->xs_timer, xmltv_source_timer_cb, xs, delay);
      delay += 30;
    }
  }
}

void
xmltv_source_done ( void )
{
  xmltv_source_t *xs;

  tvh_mutex_lock(&global_lock);
  atomic_set(&xmltv_source_running, 0);
  tvh_cond_signal(&xmltv_source_cond, 1);
  tvh_mutex_unlock(&global_lock);
  pthread_join(xmltv_source_tid, NULL);

  tvh_mutex_lock(&global_lock);
  while ((xs = TAILQ_FIRST(&xmltv_sources)) != NULL)
    xmltv_source_delete(xs, 0);
  tvh_mutex_unlock(&global_lock);
  tvh_cond_destroy(&xmltv_source_cond);
}
