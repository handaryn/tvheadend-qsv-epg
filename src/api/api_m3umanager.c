/*
 *  API - IPTV / M3U playlist manager
 *
 *  Copyright (C) 2026 Tvheadend contributors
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
 * Arguments may be passed as ordinary request arguments or as a JSON
 * object in the request body (Content-Type: application/json).
 *
 * Problems the user can act on (missing folder, unreachable URL, ...) are
 * reported as { "success": 0, "error": "text" }, because the webui API
 * handler has no way to attach a message to a HTTP error status.
 */

#include "tvheadend.h"
#include "access.h"
#include "api.h"
#include "htsbuf.h"
#include "htsmsg_json.h"
#include "http.h"
#include "settings.h"
#include "url.h"
#include "misc/m3u.h"

#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>

#define M3UM_DEFAULT_FOLDER  "/config/list"
#define M3UM_MAX_SIZE        (64*1024*1024)
/* parse_m3u() duplicates attribute values on the stack */
#define M3UM_MAX_LINE        (128*1024)
#define M3UM_FETCH_TIMEOUT   60 /* seconds */
#define M3UM_MAX_CHNO        999999999

/* Comment lines remembering how a playlist was generated */
#define M3UM_TAG_TEMPLATE    "#TVHM3U-TEMPLATE:"
#define M3UM_TAG_CUSTOM      "#TVHM3U-CUSTOM:"

/* EXTINF attributes remembering the original source of a pipe:// entry */
#define M3UM_ATTR_URL        "x-source-url"
#define M3UM_ATTR_HEADERS    "x-source-headers"

enum {
  M3UM_TPL_RAW,
  M3UM_TPL_FFMPEG_COPY,
  M3UM_TPL_FFMPEG_VAAPI,
  M3UM_TPL_STREAMLINK,
  M3UM_TPL_CUSTOM
};

static const struct strtab m3um_templates[] = {
  { "raw",          M3UM_TPL_RAW },
  { "ffmpeg_copy",  M3UM_TPL_FFMPEG_COPY },
  { "ffmpeg_vaapi", M3UM_TPL_FFMPEG_VAAPI },
  { "streamlink",   M3UM_TPL_STREAMLINK },
  { "custom",       M3UM_TPL_CUSTOM },
};

/* **************************************************************************
 * Helpers
 * *************************************************************************/

static int
m3um_error ( htsmsg_t **resp, const char *fmt, ... )
{
  char buf[1024];
  va_list ap;

  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  htsmsg_destroy(*resp);
  *resp = htsmsg_create_map();
  htsmsg_add_bool(*resp, "success", 0);
  htsmsg_add_str(*resp, "error", buf);
  return 0;
}

/*
 * Return the arguments, unpacking a JSON request body when there is one.
 * *tofree must be destroyed by the caller.
 */
static htsmsg_t *
m3um_args ( htsmsg_t *args, htsmsg_t **tofree )
{
  const char *s = htsmsg_get_str(args, "data");

  *tofree = NULL;
  if (s && (*tofree = htsmsg_json_deserialize(s)) != NULL)
    return *tofree;
  return args;
}

static int
m3um_has_prefix ( const char *s, const char *prefix )
{
  return strncmp(s, prefix, strlen(prefix)) == 0;
}

static int
m3um_is_http ( const char *url )
{
  return m3um_has_prefix(url, "http://") || m3um_has_prefix(url, "https://");
}

/* Something which runs a command or reads a file on this machine */
static int
m3um_is_local ( const char *url )
{
  return m3um_has_prefix(url, "pipe://") || m3um_has_prefix(url, "file://");
}

/* Schemes accepted by the IPTV automatic network */
static int
m3um_is_supported ( const char *url )
{
  return m3um_is_http(url) || m3um_is_local(url) ||
         m3um_has_prefix(url, "rtsp://") || m3um_has_prefix(url, "rtsps://") ||
         m3um_has_prefix(url, "udp://")  || m3um_has_prefix(url, "rtp://");
}

/*
 * Copy of a string which is safe for one line of a playlist (and for JSON):
 * control characters are replaced, surrounding white space is removed.
 */
static char *
m3um_clean ( const char *src )
{
  unsigned char *s, *e;
  char *r;

  while (*src && (unsigned char)*src <= ' ') src++;
  r = strdup(src);
  for (s = e = (unsigned char *)r; *s; s++) {
    if (*s < ' ' || *s == 0x7f) *s = ' ';
    if (*s != ' ') e = s + 1;
  }
  *e = '\0';
  return r;
}

static void
m3um_add_clean ( htsmsg_t *m, const char *name, const char *val )
{
  char *s;

  if (val == NULL)
    return;
  s = m3um_clean(val);
  if (*s)
    htsmsg_add_str(m, name, s);
  free(s);
}

/*
 * Playlist folder: absolute path without any ".." component
 */
static int
m3um_folder ( htsmsg_t *args, char *buf, size_t len, htsmsg_t **resp )
{
  const char *s = htsmsg_get_str(args, "folder"), *p;
  size_t l;

  if (s == NULL || *s == '\0')
    s = M3UM_DEFAULT_FOLDER;
  if (*s != '/') {
    m3um_error(resp, _("The playlist folder must be an absolute path"));
    return -1;
  }
  for (p = s; (p = strstr(p, "/..")) != NULL; p += 3)
    if (p[3] == '/' || p[3] == '\0') {
      m3um_error(resp, _("The playlist folder must not contain '..'"));
      return -1;
    }
  for (p = s; *p; p++)
    if ((unsigned char)*p < ' ') {
      m3um_error(resp, _("Invalid playlist folder"));
      return -1;
    }
  if (strlcpy(buf, s, len) >= len) {
    m3um_error(resp, _("The playlist folder path is too long"));
    return -1;
  }
  for (l = strlen(buf); l > 1 && buf[l-1] == '/'; l--)
    buf[l-1] = '\0';
  return 0;
}

/*
 * Only a plain (not hidden) basename with the .m3u / .m3u8 extension
 */
static int
m3um_filename_valid ( const char *name )
{
  const char *ext, *p;

  if (name == NULL || *name == '.' || strlen(name) > 200)
    return 0;
  for (p = name; *p; p++)
    if (*p == '/' || *p == '\\' || (unsigned char)*p < ' ' || *p == 0x7f)
      return 0;
  ext = strrchr(name, '.');
  return ext && ext != name &&
         (!strcasecmp(ext, ".m3u") || !strcasecmp(ext, ".m3u8"));
}

static int
m3um_path ( char *buf, size_t len, const char *folder, const char *name )
{
  const char *sep = folder[1] ? "/" : "";
  return snprintf(buf, len, "%s%s%s", folder, sep, name) < len ? 0 : -1;
}

/*
 * file:// URL - the reader uses http_deescape() for the path
 */
static char *
m3um_file_url ( const char *path )
{
  static const char hex[] = "0123456789ABCDEF";
  char *r = malloc(strlen(path) * 3 + 8), *d;
  const unsigned char *s;

  strcpy(r, "file://");
  d = r + 7;
  for (s = (const unsigned char *)path; *s; s++) {
    if ((*s < 0x80 && isalnum(*s)) || strchr("/-_.~", *s)) {
      *d++ = *s;
    } else {
      *d++ = '%';
      *d++ = hex[*s >> 4];
      *d++ = hex[*s & 15];
    }
  }
  *d = '\0';
  return r;
}

/* O_NONBLOCK: do not hang when someone puts a fifo to the folder */
static int
m3um_open ( const char *path, struct stat *st )
{
  int fd = tvh_open(path, O_RDONLY | O_NONBLOCK, 0);

  if (fd < 0)
    return -1;
  if (fstat(fd, st) || !S_ISREG(st->st_mode)) {
    close(fd);
    errno = EINVAL;
    return -1;
  }
  return fd;
}

static char *
m3um_read_file ( const char *path )
{
  struct stat st;
  size_t off = 0;
  ssize_t r;
  char *data;
  int fd;

  if ((fd = m3um_open(path, &st)) < 0)
    return NULL;
  if (st.st_size > M3UM_MAX_SIZE) {
    close(fd);
    errno = EFBIG;
    return NULL;
  }
  if ((data = malloc(st.st_size + 1)) == NULL) {
    close(fd);
    errno = ENOMEM;
    return NULL;
  }
  while (off < st.st_size) {
    r = read(fd, data + off, st.st_size - off);
    if (r < 0 && ERRNO_AGAIN(errno))
      continue;
    if (r <= 0)
      break;
    off += r;
  }
  close(fd);
  data[off] = '\0';
  return data;
}

/* **************************************************************************
 * List
 * *************************************************************************/

static int64_t
m3um_count_channels ( int fd )
{
  static const char tag[] = "#EXTINF:";
  char buf[16384];
  int64_t count = 0;
  ssize_t r, i;
  int match = 0; /* matched characters, -1 = skip to the next line */

  while (1) {
    r = read(fd, buf, sizeof(buf));
    if (r < 0 && ERRNO_AGAIN(errno))
      continue;
    if (r <= 0)
      break;
    for (i = 0; i < r; i++) {
      if (buf[i] == '\n' || buf[i] == '\r') {
        match = 0;
      } else if (match >= 0) {
        if (buf[i] != tag[match]) {
          match = -1;
        } else if (tag[++match] == '\0') {
          count++;
          match = -1;
        }
      }
    }
  }
  return count;
}

static int
api_m3umanager_list
  ( access_t *perm, void *opaque, const char *op, htsmsg_t *args, htsmsg_t **resp )
{
  struct dirent **names = NULL;
  struct stat st;
  char folder[PATH_MAX], path[PATH_MAX], *url;
  htsmsg_t *tofree, *l, *e;
  int i, n, fd;

  args = m3um_args(args, &tofree);
  if (m3um_folder(args, folder, sizeof(folder), resp))
    goto out;

  l = htsmsg_create_list();
  n = scandir(folder, &names, NULL, alphasort);
  if (n < 0 && errno != ENOENT) {
    m3um_error(resp, _("Unable to read folder '%s': %s"), folder, strerror(errno));
    htsmsg_destroy(l);
    goto out;
  }
  for (i = 0; i < n; i++) {
    if (m3um_filename_valid(names[i]->d_name) &&
        !m3um_path(path, sizeof(path), folder, names[i]->d_name) &&
        (fd = m3um_open(path, &st)) >= 0) {
      e = htsmsg_create_map();
      htsmsg_add_str(e, "filename", names[i]->d_name);
      htsmsg_add_s64(e, "size", st.st_size);
      htsmsg_add_s64(e, "mtime", st.st_mtime);
      htsmsg_add_s64(e, "channel_count", m3um_count_channels(fd));
      url = m3um_file_url(path);
      htsmsg_add_str(e, "file_url", url);
      free(url);
      htsmsg_add_msg(l, NULL, e);
      close(fd);
    }
    free(names[i]);
  }
  free(names);

  *resp = htsmsg_create_map();
  htsmsg_add_bool(*resp, "success", 1);
  htsmsg_add_str(*resp, "folder", folder);
  htsmsg_add_bool(*resp, "exists", n >= 0);
  htsmsg_add_msg(*resp, "entries", l);

out:
  htsmsg_destroy(tofree);
  return 0;
}

/* **************************************************************************
 * Fetch (blocking, called from the webui connection thread without locks)
 * *************************************************************************/

typedef struct m3um_fetch {
  tvh_mutex_t lock;
  tvh_cond_t  cond;
  int         done;
  int         code;
  int         error;
  char       *data;
  size_t      len;
  size_t      alloc;
  char       *url;   /* final location */
} m3um_fetch_t;

/* the codes followed by hc_handle_location */
static int
m3um_fetch_redirect ( int code )
{
  return code == HTTP_STATUS_MOVED || code == HTTP_STATUS_FOUND ||
         code == HTTP_STATUS_SEE_OTHER || code == HTTP_STATUS_NOT_MODIFIED;
}

static int
m3um_fetch_received ( http_client_t *hc, void *data, size_t len )
{
  m3um_fetch_t *f = hc->hc_aux;
  size_t need, alloc;
  char *n;
  int r = 0;

  if (hc->hc_code != HTTP_STATUS_OK)
    return 0;
  tvh_mutex_lock(&f->lock);
  need = f->len + len + 1;
  if (need > M3UM_MAX_SIZE) {
    r = -EFBIG;
  } else if (need > f->alloc) {
    alloc = MAX(need, f->alloc * 2);
    if ((n = realloc(f->data, alloc)) == NULL) {
      r = -ENOMEM;
    } else {
      f->data  = n;
      f->alloc = alloc;
    }
  }
  if (r == 0) {
    memcpy(f->data + f->len, data, len);
    f->len += len;
    f->data[f->len] = '\0';
  }
  tvh_mutex_unlock(&f->lock);
  return r;
}

static void
m3um_fetch_finish ( http_client_t *hc, int error )
{
  m3um_fetch_t *f = hc->hc_aux;

  tvh_mutex_lock(&f->lock);
  if (!f->done) {
    f->done  = 1;
    f->code  = hc->hc_code;
    f->error = error;
    f->url   = hc->hc_url ? strdup(hc->hc_url) : NULL;
    tvh_cond_signal(&f->cond, 0);
  }
  tvh_mutex_unlock(&f->lock);
}

static int
m3um_fetch_complete ( http_client_t *hc )
{
  if (!m3um_fetch_redirect(hc->hc_code) ||
      http_arg_get(&hc->hc_args, "Location") == NULL)
    m3um_fetch_finish(hc, 0);
  return 0;
}

static void
m3um_fetch_closed ( http_client_t *hc, int err )
{
  /* the old connection is closed (without error) when following a redirect */
  if (err == 0 && m3um_fetch_redirect(hc->hc_code))
    return;
  m3um_fetch_finish(hc, err ? err : ECONNRESET);
}

static char *
m3um_fetch ( const char *url, int verify, char **final_url, htsmsg_t **resp )
{
  http_client_t *hc;
  m3um_fetch_t f;
  int64_t deadline;
  char *data = NULL;
  int done = 0, failed = 0;
  url_t u;

  *final_url = NULL;
  memset(&f, 0, sizeof(f));
  tvh_mutex_init(&f.lock, NULL);
  tvh_cond_init(&f.cond, 1);
  urlinit(&u);

  if (!m3um_is_http(url) || urlparse(url, &u) || u.host == NULL || !*u.host) {
    m3um_error(resp, _("Invalid playlist URL (only http:// and https:// are supported)"));
    goto out;
  }
  hc = http_client_connect(&f, HTTP_VERSION_1_1, u.scheme, u.host, u.port, NULL);
  if (hc == NULL) {
    m3um_error(resp, _("Unable to connect to '%s'"), u.host);
    goto out;
  }
  hc->hc_handle_location = 1;
  hc->hc_io_size         = 32*1024;
  hc->hc_data_received   = m3um_fetch_received;
  hc->hc_data_complete   = m3um_fetch_complete;
  hc->hc_conn_closed     = m3um_fetch_closed;
  http_client_register(hc);
  http_client_ssl_peer_verify(hc, verify);
  if (http_client_simple(hc, &u) < 0) {
    http_client_close(hc);
    m3um_error(resp, _("Unable to send the request to '%s'"), u.host);
    goto out;
  }

  deadline = mclk() + sec2mono(M3UM_FETCH_TIMEOUT);
  while (1) {
    tvh_mutex_lock(&f.lock);
    if (!f.done)
      tvh_cond_timedwait(&f.cond, &f.lock, mclk() + ms2mono(250));
    done = f.done;
    tvh_mutex_unlock(&f.lock);
    if (done || !tvheadend_is_running() || mclk() >= deadline)
      break;
    /* TLS failures shut down the client without any callback */
    tvh_mutex_lock(&hc->hc_mutex);
    failed = hc->hc_shutdown && hc->hc_result < 0;
    tvh_mutex_unlock(&hc->hc_mutex);
    if (failed)
      break;
  }

  /* no more callbacks after this call (but it may invoke hc_conn_closed) */
  http_client_close(hc);

  if (!done && failed) {
    m3um_error(resp, _("Unable to fetch the playlist from '%s': connection or TLS error"),
               u.host);
  } else if (!done) {
    m3um_error(resp, _("Timeout while fetching the playlist from '%s'"), u.host);
  } else if (f.error) {
    m3um_error(resp, _("Unable to fetch the playlist from '%s': %s"),
               u.host, strerror(f.error));
  } else if (f.code != HTTP_STATUS_OK) {
    m3um_error(resp, _("Unable to fetch the playlist from '%s': HTTP status %d"),
               u.host, f.code);
  } else if (f.len == 0) {
    m3um_error(resp, _("The playlist from '%s' is empty"), u.host);
  } else {
    data       = f.data;
    f.data     = NULL;
    *final_url = f.url;
    f.url      = NULL;
  }

out:
  free(f.data);
  free(f.url);
  urlreset(&u);
  tvh_cond_destroy(&f.cond);
  tvh_mutex_destroy(&f.lock);
  return data;
}

/* **************************************************************************
 * Parse
 * *************************************************************************/

static int
m3um_chno_valid ( const char *s )
{
  int major = 0, minor = 0;

  while (isdigit((unsigned char)*s)) { s++; major++; }
  if (*s == '.') {
    s++;
    while (isdigit((unsigned char)*s)) { s++; minor++; }
    if (minor == 0) return 0;
  }
  return *s == '\0' && major > 0 && major <= 9 && minor <= 9;
}

/* Attributes which have their own field in the channel description */
static int
m3um_attr_known ( const char *name )
{
  static const char *known[] = {
    "group-title", "tvg-id", "tvg-logo", "logo",
    "tvh-chnum", "tvg-chno", "channel-number",
    M3UM_ATTR_URL, M3UM_ATTR_HEADERS
  };
  int i;

  if (m3um_has_prefix(name, "m3u-"))
    return 1;
  for (i = 0; i < ARRAY_SIZE(known); i++)
    if (!strcmp(name, known[i]))
      return 1;
  return 0;
}

/*
 * Make the full URL from a reference relative to the playlist location.
 * This is not left to parse_m3u(), which handles unknown schemes (rtmp://)
 * as relative paths.
 */
static char *
m3um_resolve ( const char *base, const char *ref )
{
  const char *path, *e;
  size_t l, scheme;
  char *r;

  l = strspn(ref, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789+-.");
  if (base == NULL || !strncmp(ref + l, "://", 3))
    return strdup(ref);
  if ((path = strstr(base, "://")) == NULL)
    return strdup(ref);
  scheme = path - base + 1;
  path += 3;
  path += strcspn(path, "/?#");
  if (ref[0] == '/' && ref[1] == '/') {
    l = scheme;                                /* scheme: */
  } else if (ref[0] == '/') {
    l = path - base;                           /* scheme://host */
  } else {
    for (l = path - base, e = path; *e && *e != '?' && *e != '#'; e++)
      if (*e == '/') l = e - base;             /* scheme://host/folder */
  }
  r = malloc(l + strlen(ref) + 2);
  memcpy(r, base, l);
  r[l] = '\0';
  if (ref[0] != '/')
    strcat(r, "/");
  return strcat(r, ref);
}

static int
m3um_attr_valid ( const char *name )
{
  if (*name == '\0')
    return 0;
  for (; *name; name++)
    if (!isalnum((unsigned char)*name) && !strchr("-_.:", *name))
      return 0;
  return 1;
}

static const char *
m3um_item_chno ( htsmsg_t *item )
{
  static const char *names[] = { "tvh-chnum", "tvg-chno", "channel-number" };
  const char *s;
  int i;

  for (i = 0; i < ARRAY_SIZE(names); i++)
    if ((s = htsmsg_get_str(item, names[i])) != NULL && m3um_chno_valid(s))
      return s;
  return NULL;
}

static htsmsg_t *
m3um_channel ( htsmsg_t *item, const char *url )
{
  htsmsg_t *ch = htsmsg_create_map(), *attrs, *l;
  htsmsg_field_t *f;
  htsbuf_queue_t hq;
  const char *s, *src;
  char *h;

  m3um_add_clean(ch, "name", htsmsg_get_str(item, "m3u-name"));
  m3um_add_clean(ch, "group", htsmsg_get_str(item, "group-title") ?:
                              htsmsg_get_str(item, "tvh-tags"));
  m3um_add_clean(ch, "tvg_id", htsmsg_get_str(item, "tvg-id"));
  m3um_add_clean(ch, "tvg_logo", htsmsg_get_str(item, "tvg-logo") ?:
                                 htsmsg_get_str(item, "logo"));
  m3um_add_clean(ch, "chno", m3um_item_chno(item));

  src = htsmsg_get_str(item, M3UM_ATTR_URL);
  if (m3um_has_prefix(url, "pipe://") && src &&
      m3um_is_supported(src) && !m3um_is_local(src)) {
    /* our own pipe, go back to the source, so the template may be changed */
    m3um_add_clean(ch, "url", src);
    m3um_add_clean(ch, "headers", htsmsg_get_str(item, M3UM_ATTR_HEADERS));
  } else {
    m3um_add_clean(ch, "url", url);
    if ((l = htsmsg_get_list(item, "m3u-http-headers")) != NULL) {
      htsbuf_queue_init(&hq, 0);
      HTSMSG_FOREACH(f, l)
        if ((s = htsmsg_field_get_str(f)) != NULL)
          htsbuf_qprintf(&hq, "%s%s", hq.hq_size ? "&" : "", s);
      h = htsbuf_to_string(&hq);
      m3um_add_clean(ch, "headers", h);
      free(h);
      htsbuf_queue_flush(&hq);
    }
  }

  /* keep the other attributes (tvh-epg, tvh-prio, ...) */
  attrs = NULL;
  HTSMSG_FOREACH(f, item) {
    if ((f->hmf_type != HMF_STR && f->hmf_type != HMF_S64) ||
        m3um_attr_known(htsmsg_field_name(f)) ||
        !m3um_attr_valid(htsmsg_field_name(f)))
      continue;
    if (attrs == NULL)
      attrs = htsmsg_create_map();
    m3um_add_clean(attrs, htsmsg_field_name(f), htsmsg_field_get_str(f));
  }
  if (attrs)
    htsmsg_add_msg(ch, "attrs", attrs);
  return ch;
}

static int
m3um_strpcmp ( const void *a, const void *b )
{
  const char *s1 = *(const char **)a, *s2 = *(const char **)b;
  return strcasecmp(s1, s2) ?: strcmp(s1, s2);
}

static htsmsg_t *
m3um_groups ( htsmsg_t *channels, int count )
{
  const char **names = malloc(MAX(count, 1) * sizeof(*names));
  htsmsg_t *l = htsmsg_create_list(), *e;
  htsmsg_field_t *f;
  int i, j, n = 0;

  HTSMSG_FOREACH(f, channels)
    if ((e = htsmsg_field_get_map(f)) != NULL && n < count)
      names[n++] = htsmsg_get_str(e, "group") ?: "";
  qsort(names, n, sizeof(*names), m3um_strpcmp);
  for (i = 0; i < n; i = j) {
    for (j = i + 1; j < n && !strcmp(names[i], names[j]); j++);
    e = htsmsg_create_map();
    htsmsg_add_str(e, "name", names[i]);
    htsmsg_add_s64(e, "count", j - i);
    htsmsg_add_msg(l, NULL, e);
  }
  free(names);
  return l;
}

/* Copy the text after the tag from a comment line */
static char *
m3um_get_tag ( const char *data, const char *tag )
{
  const char *s = data, *e;
  char *line, *r;

  while ((s = strstr(s, tag)) != NULL) {
    if (s != data && s[-1] != '\n' && s[-1] != '\r') {
      s++;
      continue;
    }
    s += strlen(tag);
    e = s + strcspn(s, "\r\n");
    line = strndup(s, e - s);
    r = m3um_clean(line);
    free(line);
    return r;
  }
  return NULL;
}

/*
 * Check the text before it is passed to parse_m3u(); *data may be replaced
 */
static int
m3um_prepare ( char **data, htsmsg_t **resp )
{
  char *s = *data, *n;
  size_t l;

  if (!memcmp(s, "\xef\xbb\xbf", MIN(strlen(s), 3)) && strlen(s) >= 3)
    s += 3;
  while (*s && (unsigned char)*s <= ' ') s++;
  if (!m3um_has_prefix(s, "#EXTM3U") && strstr(s, "#EXTINF:") == NULL) {
    m3um_error(resp, _("This is not a M3U playlist"));
    return -1;
  }
  for (n = s; *n; n += l, n += strspn(n, "\r\n")) {
    l = strcspn(n, "\r\n");
    if (l > M3UM_MAX_LINE) {
      m3um_error(resp, _("The playlist contains a line which is too long"));
      return -1;
    }
  }
  if (!m3um_has_prefix(s, "#EXTM3U")) {
    /* pasted fragment without the header */
    n = malloc(strlen(s) + 9);
    strcpy(n, "#EXTM3U\n");
    strcat(n, s);
    free(*data);
    *data = n;
  } else if (s != *data) {
    memmove(*data, s, strlen(s) + 1);
  }
  return 0;
}

static int
api_m3umanager_parse
  ( access_t *perm, void *opaque, const char *op, htsmsg_t *args, htsmsg_t **resp )
{
  char folder[PATH_MAX], path[PATH_MAX];
  char *data = NULL, *final_url = NULL, *tpl = NULL, *custom = NULL, *full;
  const char *filename, *url, *content, *s;
  htsmsg_t *tofree, *m = NULL, *items, *item, *channels;
  htsmsg_field_t *f;
  int count = 0, unsupported = 0, blocked = 0;
  int64_t s64;

  args     = m3um_args(args, &tofree);
  filename = htsmsg_get_str(args, "filename");
  url      = htsmsg_get_str(args, "url");
  content  = htsmsg_get_str(args, "content");

  if (filename && *filename) {
    url = NULL;
    if (m3um_folder(args, folder, sizeof(folder), resp))
      goto out;
    if (!m3um_filename_valid(filename) ||
        m3um_path(path, sizeof(path), folder, filename)) {
      m3um_error(resp, _("Invalid playlist filename"));
      goto out;
    }
    if ((data = m3um_read_file(path)) == NULL) {
      m3um_error(resp, _("Unable to read '%s': %s"), path, strerror(errno));
      goto out;
    }
  } else if (url && *url) {
    data = m3um_fetch(url, htsmsg_get_bool_or_default(args, "ssl_peer_verify", 0),
                      &final_url, resp);
    if (data == NULL)
      goto out;
  } else if (content && *content) {
    url  = NULL;
    data = strdup(content);
  } else {
    m3um_error(resp, _("No playlist filename, URL or text was given"));
    goto out;
  }

  if (m3um_prepare(&data, resp))
    goto out;
  if (url == NULL) {
    tpl    = m3um_get_tag(data, M3UM_TAG_TEMPLATE);
    custom = m3um_get_tag(data, M3UM_TAG_CUSTOM);
  }

  m = parse_m3u(data, NULL, NULL);
  items = htsmsg_get_list(m, "items");
  if (!htsmsg_get_s64(m, "targetduration", &s64) ||
      (items && (f = HTSMSG_FIRST(items)) != NULL &&
       (item = htsmsg_field_get_map(f)) != NULL &&
       htsmsg_get_map(item, "stream-inf"))) {
    m3um_error(resp, _("This is a HLS stream, not a playlist with channels"));
    goto out;
  }

  channels = htsmsg_create_list();
  if (items) {
    HTSMSG_FOREACH(f, items) {
      if ((item = htsmsg_field_get_map(f)) == NULL ||
          (s = htsmsg_get_str(item, "m3u-url")) == NULL)
        continue;
      full = m3um_resolve(final_url, s);
      if (!m3um_is_supported(full)) {
        unsupported++;
      } else if (url && m3um_is_local(full)) {
        /* a remote server must not choose the commands executed here */
        blocked++;
      } else {
        htsmsg_add_msg(channels, NULL, m3um_channel(item, full));
        count++;
      }
      free(full);
    }
  }
  if (blocked)
    tvhwarn(LS_API, "m3umanager: ignored %d pipe:// or file:// entries "
                    "in a downloaded playlist", blocked);

  *resp = htsmsg_create_map();
  htsmsg_add_bool(*resp, "success", 1);
  htsmsg_add_s64(*resp, "total", count);
  htsmsg_add_s64(*resp, "unsupported", unsupported);
  htsmsg_add_s64(*resp, "blocked", blocked);
  if (tpl && str2val(tpl, m3um_templates) >= 0)
    htsmsg_add_str(*resp, "pipe_template", tpl);
  if (custom)
    htsmsg_add_str(*resp, "custom_pattern", custom);
  htsmsg_add_msg(*resp, "groups", m3um_groups(channels, count));
  htsmsg_add_msg(*resp, "channels", channels);

out:
  htsmsg_destroy(m);
  free(tpl);
  free(custom);
  free(final_url);
  free(data);
  htsmsg_destroy(tofree);
  return 0;
}

/* **************************************************************************
 * Save
 * *************************************************************************/

/*
 * Append one argument (or its part) for spawn_parse_args(). There is no
 * shell involved, but the URLs come from third parties and they must not be
 * able to add another arguments.
 */
static void
m3um_append_arg ( htsbuf_queue_t *hq, const char *s )
{
  for (; *s; s++) {
    if (*s == ' ' || *s == '\\' || *s == '"' || *s == '\'')
      htsbuf_append(hq, "\\", 1);
    htsbuf_append(hq, s, 1);
  }
}

/*
 * HTTP headers, the input is "name=value&name=value" (or "name: value")
 */
static void
m3um_append_headers ( htsbuf_queue_t *hq, const char *headers, int streamlink )
{
  char *h, *s, *e, *v;
  int first = 1;

  if (headers == NULL)
    return;
  h = strdup(headers);
  for (s = h; s; s = e) {
    if ((e = strchr(s, '&')) != NULL)
      *e++ = '\0';
    while (*s == ' ') s++;
    v = s + strcspn(s, ":=");
    if (*v == '\0' || v == s)
      continue;
    *v++ = '\0';
    while (*v == ' ') v++;
    if (*v == '\0')
      continue;
    if (streamlink) {
      htsbuf_append_str(hq, " --http-header ");
      m3um_append_arg(hq, s);
      htsbuf_append_str(hq, "=");
      m3um_append_arg(hq, v);
    } else {
      if (first)
        htsbuf_append_str(hq, " -headers ");
      m3um_append_arg(hq, s);
      htsbuf_append_str(hq, ":\\ ");
      m3um_append_arg(hq, v);
      htsbuf_append_str(hq, "\\r\\n"); /* expanded by spawn_parse_args() */
    }
    first = 0;
  }
  free(h);
}

/*
 * Find the installed tool; returns the usual path when it is not available
 */
static const char *
m3um_tool ( const char *name, char *buf, size_t len, int *found )
{
  static const char *dirs[] = { "/usr/bin", "/usr/local/bin" };
  int i;

  for (i = 0; i < ARRAY_SIZE(dirs); i++) {
    snprintf(buf, len, "%s/%s", dirs[i], name);
    if (access(buf, X_OK) == 0) {
      *found = 1;
      return buf;
    }
  }
  *found = 0;
  snprintf(buf, len, "%s/%s", dirs[0], name);
  return buf;
}

/*
 * Generate the URL line
 */
static char *
m3um_make_url ( int tpl, const char *custom, const char *tool,
                const char *url, const char *headers )
{
  htsbuf_queue_t hq;
  const char *s;
  char *r;
  int http = m3um_is_http(url);

  htsbuf_queue_init(&hq, 0);
  switch (tpl) {
  case M3UM_TPL_FFMPEG_COPY:
  case M3UM_TPL_FFMPEG_VAAPI:
    htsbuf_qprintf(&hq, "pipe://%s -hide_banner -loglevel error -nostdin", tool);
    if (tpl == M3UM_TPL_FFMPEG_VAAPI)
      htsbuf_append_str(&hq,
        " -init_hw_device vaapi=hw:/dev/dri/renderD128 -filter_hw_device hw"
        " -hwaccel vaapi -hwaccel_device hw -hwaccel_output_format vaapi");
    if (http) {
      htsbuf_append_str(&hq, " -reconnect 1 -reconnect_streamed 1"
                             " -reconnect_delay_max 5");
      m3um_append_headers(&hq, headers, 0);
    }
    htsbuf_append_str(&hq, " -i ");
    m3um_append_arg(&hq, url);
    if (tpl == M3UM_TPL_FFMPEG_VAAPI)
      htsbuf_append_str(&hq,
        " -vf format=nv12|vaapi,hwupload,deinterlace_vaapi=auto=1,"
        "scale_vaapi=format=nv12"
        " -c:v h264_vaapi -b:v 6M -maxrate 9M -c:a copy");
    else
      htsbuf_append_str(&hq, " -c copy");
    htsbuf_append_str(&hq, " -metadata service_name=${service_name}"
                           " -f mpegts pipe:1");
    break;
  case M3UM_TPL_STREAMLINK:
    htsbuf_qprintf(&hq, "pipe://%s --stdout --quiet", tool);
    m3um_append_headers(&hq, headers, 1);
    htsbuf_append_str(&hq, " ");
    m3um_append_arg(&hq, url);
    htsbuf_append_str(&hq, " best");
    break;
  case M3UM_TPL_CUSTOM:
    if (!m3um_has_prefix(custom, "pipe://"))
      htsbuf_append_str(&hq, "pipe://");
    while ((s = strstr(custom, "{url}")) != NULL) {
      htsbuf_append(&hq, custom, s - custom);
      m3um_append_arg(&hq, url);
      custom = s + 5;
    }
    htsbuf_append_str(&hq, custom);
    break;
  default:
    htsbuf_append_str(&hq, url);
    if (http && headers)
      htsbuf_qprintf(&hq, "|%s", headers);
    break;
  }
  r = htsbuf_to_string(&hq);
  htsbuf_queue_flush(&hq);
  return r;
}

static void
m3um_write_attr ( FILE *fp, const char *name, const char *val, const char *quote )
{
  char *s, *p;

  if (val == NULL)
    return;
  s = m3um_clean(val);
  if (*s) {
    fprintf(fp, " %s=\"", name);
    for (p = s; *p; p++)
      if (*p == '"') fputs(quote, fp); else fputc(*p, fp);
    fputc('"', fp);
  }
  free(s);
}

static int
m3um_intcmp ( const void *a, const void *b )
{
  return *(const int *)a - *(const int *)b;
}

static const char *
m3um_channel_chno ( htsmsg_t *ch )
{
  const char *s = htsmsg_get_str(ch, "chno");
  return s && m3um_chno_valid(s) && strtol(s, NULL, 10) > 0 ? s : NULL;
}

/* Channel belongs to the output? */
static int
m3um_channel_wanted ( htsmsg_t *ch, htsmsg_t *groups )
{
  const char *s = htsmsg_get_str(ch, "url");
  char *url;
  int r;

  if (s == NULL)
    return 0;
  url = m3um_clean(s);
  r = m3um_is_supported(url);
  free(url);
  if (r && groups)
    r = htsmsg_is_string_in_list(groups, htsmsg_get_str(ch, "group") ?: "");
  return r;
}

typedef struct m3um_save {
  int         tpl;
  const char *custom;
  const char *tool;
  htsmsg_t   *groups;
  int         start;      /* 0 = leave the missing numbers empty */
  int        *used;       /* sorted channel numbers */
  int         nused;
  int         count;
  int         untouched;  /* the template was not applied */
} m3um_save_t;

static void
m3um_write_channel ( FILE *fp, m3um_save_t *ms, htsmsg_t *ch, const char *chno )
{
  htsmsg_t *attrs = htsmsg_get_map(ch, "attrs");
  htsmsg_field_t *f;
  const char *name, *s, *vlcprog = NULL;
  char *url, *headers, *out, *clean;
  int tpl = ms->tpl;

  url     = m3um_clean(htsmsg_get_str(ch, "url"));
  headers = m3um_clean(htsmsg_get_str(ch, "headers") ?: "");

  if (m3um_is_local(url) ||
      (tpl == M3UM_TPL_STREAMLINK && !m3um_is_http(url)))
    tpl = M3UM_TPL_RAW;
  if (tpl != ms->tpl)
    ms->untouched++;
  out = m3um_make_url(tpl, ms->custom, ms->tool, url, *headers ? headers : NULL);

  fprintf(fp, "#EXTINF:-1");
  m3um_write_attr(fp, "tvg-id", htsmsg_get_str(ch, "tvg_id"), "'");
  m3um_write_attr(fp, "tvg-chno", chno, "'");
  m3um_write_attr(fp, "tvg-logo", htsmsg_get_str(ch, "tvg_logo"), "%22");
  m3um_write_attr(fp, "group-title", htsmsg_get_str(ch, "group"), "'");
  if (attrs) {
    HTSMSG_FOREACH(f, attrs) {
      name = htsmsg_field_name(f);
      if (!m3um_attr_valid(name) || m3um_attr_known(name) ||
          (s = htsmsg_field_get_str(f)) == NULL)
        continue;
      if (!strcmp(name, "vlc-program"))
        vlcprog = s;
      else
        m3um_write_attr(fp, name, s, "'");
    }
  }
  if (tpl != M3UM_TPL_RAW) {
    m3um_write_attr(fp, M3UM_ATTR_URL, url, "%22");
    m3um_write_attr(fp, M3UM_ATTR_HEADERS, headers, "'");
  }
  clean = m3um_clean(htsmsg_get_str(ch, "name") ?: "");
  fprintf(fp, ",%s\n", clean);
  free(clean);
  if (vlcprog)
    fprintf(fp, "#EXTVLCOPT:program=%d\n", atoi(vlcprog));
  fprintf(fp, "%s\n", out);

  free(out);
  free(headers);
  free(url);
  ms->count++;
}

static void
m3um_write ( FILE *fp, m3um_save_t *ms, htsmsg_t *channels )
{
  htsmsg_field_t *f;
  htsmsg_t *ch;
  const char *chno;
  char buf[16];
  int next = ms->start, u = 0;

  fprintf(fp, "#EXTM3U\n");
  fprintf(fp, M3UM_TAG_TEMPLATE "%s\n", val2str(ms->tpl, m3um_templates));
  if (ms->tpl == M3UM_TPL_CUSTOM)
    fprintf(fp, M3UM_TAG_CUSTOM "%s\n", ms->custom);

  HTSMSG_FOREACH(f, channels) {
    if ((ch = htsmsg_field_get_map(f)) == NULL ||
        !m3um_channel_wanted(ch, ms->groups))
      continue;
    chno = m3um_channel_chno(ch);
    if (chno == NULL && next > 0 && next <= M3UM_MAX_CHNO) {
      /* the next number which is not assigned explicitly */
      for (; u < ms->nused && ms->used[u] <= next; u++)
        if (ms->used[u] == next)
          next++;
      snprintf(buf, sizeof(buf), "%d", next++);
      chno = buf;
    }
    m3um_write_channel(fp, ms, ch, chno);
  }
}

static int
api_m3umanager_save
  ( access_t *perm, void *opaque, const char *op, htsmsg_t *args, htsmsg_t **resp )
{
  char folder[PATH_MAX], path[PATH_MAX], tmp[PATH_MAX], toolbuf[64];
  char *custom = NULL, *url, *clean;
  const char *filename, *s;
  htsmsg_t *tofree, *channels, *ch;
  htsmsg_field_t *f;
  m3um_save_t ms;
  struct stat st;
  mode_t mode = 0644;
  int fd, n = 0, found = 1, err = 0;
  int64_t start;
  FILE *fp;

  memset(&ms, 0, sizeof(ms));
  args = m3um_args(args, &tofree);

  if (m3um_folder(args, folder, sizeof(folder), resp))
    goto out;
  filename = htsmsg_get_str(args, "filename");
  if (!m3um_filename_valid(filename) ||
      m3um_path(path, sizeof(path), folder, filename) ||
      m3um_path(tmp, sizeof(tmp), folder, ".m3umanager.XXXXXX")) {
    m3um_error(resp, _("Invalid filename (a plain name with the .m3u or .m3u8 "
                       "extension is required)"));
    goto out;
  }

  /* Template */
  s = htsmsg_get_str(args, "pipe_template") ?: "raw";
  ms.tpl = str2val(s, m3um_templates);
  if (ms.tpl < 0 && strstr(s, "{url}")) {
    /* the pattern may be passed directly, too */
    ms.tpl = M3UM_TPL_CUSTOM;
    custom = m3um_clean(s);
  } else if (ms.tpl == M3UM_TPL_CUSTOM) {
    custom = m3um_clean(htsmsg_get_str(args, "custom_pattern") ?: "");
  }
  if (ms.tpl < 0) {
    m3um_error(resp, _("Unknown pipe template"));
    goto out;
  }
  if (custom && strstr(custom, "{url}") == NULL) {
    m3um_error(resp, _("The custom pipe pattern must contain {url}"));
    goto out;
  }
  ms.custom = custom;
  if (ms.tpl == M3UM_TPL_FFMPEG_COPY || ms.tpl == M3UM_TPL_FFMPEG_VAAPI)
    ms.tool = m3um_tool("ffmpeg", toolbuf, sizeof(toolbuf), &found);
  else if (ms.tpl == M3UM_TPL_STREAMLINK)
    ms.tool = m3um_tool("streamlink", toolbuf, sizeof(toolbuf), &found);

  /* Numbering */
  start = htsmsg_get_s64_or_default(args, "start_chno", 0);
  if (start < 0 || start > M3UM_MAX_CHNO) {
    m3um_error(resp, _("Invalid starting channel number"));
    goto out;
  }
  ms.start = start;

  /* Channels */
  ms.groups = htsmsg_get_list(args, "groups");
  channels  = htsmsg_get_list(args, "channels");
  if (channels) {
    HTSMSG_FOREACH(f, channels)
      if ((ch = htsmsg_field_get_map(f)) != NULL &&
          m3um_channel_wanted(ch, ms.groups)) {
        n++;
        s = htsmsg_get_str(ch, "chno");
        if (s && *s && m3um_channel_chno(ch) == NULL) {
          clean = m3um_clean(htsmsg_get_str(ch, "name") ?: "");
          m3um_error(resp, _("Invalid channel number '%s' for channel '%s'"),
                     s, clean);
          free(clean);
          goto out;
        }
      }
  }
  if (n == 0) {
    m3um_error(resp, _("No channels to save"));
    goto out;
  }
  ms.used = malloc(n * sizeof(int));
  HTSMSG_FOREACH(f, channels)
    if ((ch = htsmsg_field_get_map(f)) != NULL &&
        m3um_channel_wanted(ch, ms.groups) &&
        (s = m3um_channel_chno(ch)) != NULL)
      ms.used[ms.nused++] = strtol(s, NULL, 10);
  qsort(ms.used, ms.nused, sizeof(int), m3um_intcmp);

  /* Output */
  if (stat(path, &st) == 0) {
    if (!S_ISREG(st.st_mode)) {
      m3um_error(resp, _("'%s' is not a regular file"), path);
      goto out;
    }
    if (!htsmsg_get_bool_or_default(args, "overwrite", 0)) {
      m3um_error(resp, _("The playlist '%s' already exists"), path);
      htsmsg_add_bool(*resp, "exists", 1);
      goto out;
    }
    mode = st.st_mode & 0777;
  }
  if (makedirs(LS_API, folder, 0755, 0, -1, -1)) {
    m3um_error(resp, _("Unable to create folder '%s'"), folder);
    goto out;
  }
  if ((fd = mkstemp(tmp)) < 0) {
    m3um_error(resp, _("Unable to write to folder '%s': %s"), folder, strerror(errno));
    goto out;
  }
  fcntl(fd, F_SETFD, fcntl(fd, F_GETFD) | FD_CLOEXEC);
  if ((fp = fdopen(fd, "w")) == NULL) {
    err = errno;
    close(fd);
  } else {
    m3um_write(fp, &ms, channels);
    if (fflush(fp) || ferror(fp) || fchmod(fd, mode) || fsync(fd))
      err = errno ?: EIO;
    if (fclose(fp) && !err)
      err = errno;
    if (!err && rename(tmp, path))
      err = errno;
  }
  if (err) {
    unlink(tmp);
    m3um_error(resp, _("Unable to write '%s': %s"), path, strerror(err));
    goto out;
  }
  tvhinfo(LS_API, "m3umanager: saved '%s' (%d channels)", path, ms.count);

  *resp = htsmsg_create_map();
  htsmsg_add_bool(*resp, "success", 1);
  htsmsg_add_str(*resp, "filename", filename);
  htsmsg_add_str(*resp, "path", path);
  url = m3um_file_url(path);
  htsmsg_add_str(*resp, "file_url", url);
  free(url);
  htsmsg_add_s64(*resp, "channel_count", ms.count);
  htsmsg_add_s64(*resp, "untouched", ms.untouched);
  if (!found) {
    snprintf(tmp, sizeof(tmp), _("The program '%s' was not found on this system"),
             ms.tool);
    htsmsg_add_str(*resp, "warning", tmp);
  }

out:
  free(ms.used);
  free(custom);
  htsmsg_destroy(tofree);
  return 0;
}

/* **************************************************************************
 * Init
 * *************************************************************************/

void api_m3umanager_init ( void )
{
  static api_hook_t ah[] = {
    { "m3umanager/list",  ACCESS_ADMIN, api_m3umanager_list,  NULL },
    { "m3umanager/parse", ACCESS_ADMIN, api_m3umanager_parse, NULL },
    { "m3umanager/save",  ACCESS_ADMIN, api_m3umanager_save,  NULL },
    { NULL },
  };

  api_register_all(ah);
}
