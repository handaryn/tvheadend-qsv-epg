/*
 *  IPTV - HTTP/HTTPS handler
 *
 *  Copyright (C) 2013 Adam Sutton
 *  Copyright (C) 2014,2015 Jaroslav Kysela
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

#include "tvheadend.h"
#include "iptv_private.h"
#include "http.h"
#include "misc/m3u.h"
#include "openssl/aes.h"

#if AES_BLOCK_SIZE != 16
#error "Wrong openssl!"
#endif

#define HLS_SI_TBL_ANALYZE (4*188)

#define STALL_TIMEOUT_MIN   3 /* seconds */
#define STALL_TIMEOUT_MAX  10 /* seconds */
#define RECONNECT_MAX      10 /* maximum delay in seconds */
#define RECONNECT_STABLE   10 /* no delay after this streaming time (seconds) */

/*
 * Reconnection (non-HLS streams only)
 *
 * The mux stays active, only the HTTP client is replaced, so the subscriptions
 * do not notice anything except the missing data. The original URL is used
 * again, because the redirected URLs have usually a limited validity.
 *
 * RC_IDLE -> RC_WAIT (timer is armed) -> RC_RUN (tasklet) -> RC_IDLE
 *
 * The tasklet is used, because the old client cannot be closed in its
 * callbacks and the name resolving might block (global_lock is held in the
 * timer callbacks).
 */
enum {
  RC_IDLE = 0,
  RC_WAIT,
  RC_RUN
};

typedef struct http_priv {
  iptv_input_t  *mi;
  iptv_mux_t    *im;
  http_client_t *hc;         /* protected by iptv_lock */
  int            refcnt;     /* protected by iptv_lock */
  char          *url;
  char          *hdr;
  mtimer_t       timer;      /* data watchdog or reconnection delay */
  int64_t        last_data;
  int64_t        data_start; /* first data from this connection */
  int            rc_state;
  int            rc_count;
  uint8_t        shutdown;
  uint8_t        paused;
  uint8_t        hls;        /* m3u playlist received */
  uint8_t        finished;   /* a complete file was received */
  sbuf_t         m3u_sbuf;
  sbuf_t         key_sbuf;
  int            m3u_header;
  uint64_t       off;
  char          *host_url;
  int64_t        hls_seq;
  char          *hls_url;
  uint8_t        hls_url2;
  uint8_t        hls_encrypted;
  char          *hls_url_after_key;
  char          *hls_key_url;
  htsmsg_t      *hls_m3u;
  htsmsg_t      *hls_key;
  struct {
    char          tmp[AES_BLOCK_SIZE];
    int           tmp_len;
    AES_KEY       key;
    unsigned char iv[AES_BLOCK_SIZE];
  } hls_aes128;
} http_priv_t;

/***/

static int iptv_http_complete_key ( http_client_t *hc );
static void iptv_http_timer_cb ( void *aux );
static void iptv_http_stop ( iptv_input_t *mi, iptv_mux_t *im );

/*
 * Check if the callback is for the current connection, iptv_lock must be held
 */
static inline int
iptv_http_valid( http_priv_t *hp, http_client_t *hc )
{
  return !hp->shutdown && hp->hc == hc;
}

/*
 * Schedule the reconnection, iptv_lock must be held
 */
static void
iptv_http_schedule( http_priv_t *hp, const char *reason )
{
  int delay;

  if (hp->shutdown || hp->hls || hp->finished || hp->rc_state != RC_IDLE)
    return;

  /* a short pause is enough for the servers which close the working streams */
  if (hp->data_start)
    hp->rc_count = mclk() - hp->data_start > sec2mono(RECONNECT_STABLE) ?
                     0 : MIN(hp->rc_count, 1);
  delay = hp->rc_count ? MIN(1 << MIN(hp->rc_count - 1, 8), RECONNECT_MAX) : 0;
  hp->rc_count++;
  hp->rc_state = RC_WAIT;
  hp->data_start = 0;
  hp->paused = 0;
  tvhwarn(LS_IPTV, "%s - HTTP: %s, reconnecting in %d seconds (attempt %d)",
          hp->im->mm_nicename, reason, delay, hp->rc_count);
  mtimer_arm_rel(&hp->timer, iptv_http_timer_cb, hp, sec2mono(delay));
}

/*
 *
 */
static char *
iptv_http_get_url( http_priv_t *hp, htsmsg_t *m )
{
  htsmsg_t *items, *item, *inf, *sel = NULL, *key;
  htsmsg_field_t *f;
  int64_t seq, bandwidth, sel_bandwidth = 0;
  int width, height, sel_width = 0, sel_height = 0;
  const char *s;

  items = htsmsg_get_list(m, "items");

  /*
   * sequence sync
   */
  if (!hp->hls_url2) {
    seq = htsmsg_get_s64_or_default(m, "media-sequence", -1);
    if (seq >= 0) {
      hp->hls_url2 = 1;
      hp->hls_m3u = m;
      if (hp->hls_url == NULL && hp->hc->hc_url != NULL)
        hp->hls_url = strdup(hp->hc->hc_url);
    }
    if (seq >= 0 && hp->hls_seq) {
      for (; seq < hp->hls_seq; seq++) {
        if (items) {
          f = HTSMSG_FIRST(items);
          if (f)
            htsmsg_field_destroy(items, f);
        }
      }
    } else {
      if (seq >= 0)
        hp->hls_seq = seq;
    }
    htsmsg_delete_field(m, "media-sequence");
  }

  /*
   * extract the URL
   */
  if (items == NULL)
    return NULL;
  HTSMSG_FOREACH(f, items) {
    if ((item = htsmsg_field_get_map(f)) == NULL) continue;
    inf = htsmsg_get_map(item, "stream-inf");
    if (inf) {
      bandwidth = htsmsg_get_s64_or_default(inf, "BANDWIDTH", 0);
      s = htsmsg_get_str(inf, "RESOLUTION");
      width = height = 0;
      if (s)
        sscanf(s, "%dx%d", &width, &height);
      if (htsmsg_get_str(item, "m3u-url"))
        if ((width == 0 && sel_bandwidth < bandwidth) ||
            (bandwidth > 200000 && sel_width < width && sel_height < height) ||
            (sel == NULL && bandwidth > 1000)) {
          sel = item;
          sel_bandwidth = bandwidth;
          sel_width = width;
          sel_height = height;
        }
    } else {
      s = htsmsg_get_str(item, "m3u-url");
      if (s && s[0]) {
        key = htsmsg_get_map(item, "x-key");
        if (key && strcmp(htsmsg_get_str(key, "METHOD") ?: "NONE", "NONE") != 0)
          key = htsmsg_copy(key);
        else
          key = NULL;
        s = strdup(s);
        htsmsg_field_destroy(items, f);
        if (hp->hls_url) {
          hp->hls_url2 = 1;
          hp->hls_m3u = m;
          htsmsg_destroy(hp->hls_key);
          hp->hls_key = key;
          hp->hls_seq++;
        }
        return (char *)s;
      }
    }
  }
  if (sel && hp->hls_url == NULL) {
    inf = htsmsg_get_map(sel, "stream-inf");
    bandwidth = htsmsg_get_s64_or_default(inf, "BANDWIDTH", 0);
    tvhdebug(LS_IPTV, "HLS - selected stream %s, %"PRId64"kb/s, %s",
             htsmsg_get_str(inf, "RESOLUTION"),
             bandwidth / 1024,
             htsmsg_get_str(inf, "CODECS"));
    s = htsmsg_get_str(sel, "m3u-url");
    if (s && s[0]) {
      free(hp->hls_url);
      hp->hls_url = strdup(s);
      return strdup(s);
    }
  }
  return NULL;
}

/*
 *
 */
static void
iptv_http_data_aes128 ( http_priv_t *hp, sbuf_t *sb, int off )
{
  unsigned char *in  = sb->sb_data + off;
  unsigned char *out = in;
  size_t size        = sb->sb_ptr - off;

  AES_cbc_encrypt(in, out, size, &hp->hls_aes128.key, hp->hls_aes128.iv, AES_DECRYPT);
}

/*
 * Connected
 */
static int
iptv_http_header ( http_client_t *hc )
{
  http_priv_t *hp = hc->hc_aux;
  iptv_mux_t *im;
  char *argv[3], *s;
  int n;

  if (hp == NULL)
    return 0;
  im = hp->im;
  if (im == NULL)
    return 0;

  /* multiple headers for redirections */
  if (hc->hc_code != HTTP_STATUS_OK)
    return 0;

  s = http_arg_get(&hc->hc_args, "Content-Type");
  if (s) {
    n = http_tokenize(s, argv, ARRAY_SIZE(argv), ';');
    if (n > 0 &&
        (strcasecmp(s, "audio/mpegurl") == 0 ||
         strcasecmp(s, "audio/x-mpegurl") == 0 ||
         strcasecmp(s, "application/x-mpegurl") == 0 ||
         strcasecmp(s, "application/apple.vnd.mpegurl") == 0 ||
         strcasecmp(s, "application/vnd.apple.mpegurl") == 0)) {
      if (hp->m3u_header > 10) {
        hp->m3u_header = 0;
        return 0;
      }
      hp->m3u_header++;
      hp->hls = 1;
      sbuf_reset(&hp->m3u_sbuf, 8192);
      sbuf_reset(&hp->key_sbuf, 32);
      hp->hls_encrypted = 0;
      return 0;
    }
  }

  hp->m3u_header = 0;
  hp->off = 0;
  tvh_mutex_lock(&iptv_lock);
  if (iptv_http_valid(hp, hc)) {
    hp->last_data = mclk();
    iptv_input_recv_flush(im);
  }
  tvh_mutex_unlock(&iptv_lock);

  return 0;
}

/*
 * Receive data
 */
static int
iptv_http_data
  ( http_client_t *hc, void *buf, size_t len )
{
  http_priv_t *hp = hc->hc_aux;
  iptv_mux_t *im;
  int off, rem;
  sbuf_t *sb;

  if (hp == NULL || hp->shutdown || hp->im == NULL ||
      hc->hc_code != HTTP_STATUS_OK)
    return 0;

  im = hp->im;

  if (hp->m3u_header) {
    sbuf_append(&hp->m3u_sbuf, buf, len);
    return 0;
  }
  if (hc->hc_data_complete == iptv_http_complete_key) {
    sbuf_append(&hp->key_sbuf, buf, len);
    return 0;
  }

  tvh_mutex_lock(&iptv_lock);

  if (!iptv_http_valid(hp, hc)) {
    tvh_mutex_unlock(&iptv_lock);
    return 0;
  }

  if (len > 0) {
    hp->last_data = mclk();
    if (hp->data_start == 0) {
      hp->data_start = hp->last_data;
      if (hp->rc_count)
        tvhinfo(LS_IPTV, "%s - HTTP: reconnected", im->mm_nicename);
    }
  }

  sb = &im->mm_iptv_buffer;
  if (hp->hls_encrypted) {
    off = sb->sb_ptr;
    if (hp->hls_aes128.tmp_len + len >= AES_BLOCK_SIZE) {
      if (hp->hls_aes128.tmp_len) {
        sbuf_append(sb, hp->hls_aes128.tmp, hp->hls_aes128.tmp_len);
        rem = AES_BLOCK_SIZE - hp->hls_aes128.tmp_len;
        hp->hls_aes128.tmp_len = 0;
        sbuf_append(sb, buf, rem);
        len -= rem;
        buf += rem;
      }
      rem = len % AES_BLOCK_SIZE;
      sbuf_append(sb, buf, len - rem);
      buf += len - rem;
      len = rem;
    }
    memcpy(hp->hls_aes128.tmp + hp->hls_aes128.tmp_len, buf, len);
    hp->hls_aes128.tmp_len += len;
    if (off == sb->sb_ptr) {
      tvh_mutex_unlock(&iptv_lock);
      return 0;
    }
    buf = sb->sb_data + sb->sb_ptr;
    len = sb->sb_ptr - off;
    assert((len % 16) == 0);
    iptv_http_data_aes128(hp, sb, off);
  } else {
    sbuf_append(sb, buf, len);
  }
  hp->off += len;

  if (len > 0 && iptv_input_recv_packets(im, len) == 1) {
    hp->paused = 1;
    http_client_pause(hc);
    mtimer_arm_rel(&im->im_pause_timer, iptv_input_unpause, im, sec2mono(1));
  }
  tvh_mutex_unlock(&iptv_lock);
  return 0;
}

/*
 * Complete data
 */
static void
iptv_http_reconnect ( http_client_t *hc, const char *url )
{
  url_t u;
  int r;

  urlinit(&u);
  if (!urlparse(url, &u)) {
    tvh_mutex_lock(&hc->hc_mutex);
    hc->hc_keepalive = 0;
    r = http_client_simple_reconnect(hc, &u, HTTP_VERSION_1_1);
    tvh_mutex_unlock(&hc->hc_mutex);
    if (r < 0)
      tvherror(LS_IPTV, "cannot reopen http client: %d'", r);
  } else {
    tvherror(LS_IPTV, "m3u url invalid '%s'", url);
  }
  urlreset(&u);
}

/*
 * Return the index of the last occurrence of character `x` in string `s`
 */
static
int last_index_of(const char *s, char x) {
  int i;
  int len = strlen(s);
  assert(s != NULL);
  for (i = len - 1; i >= 0; i--) {
    if (s[i] == x) {
      return i;
    }
  }
  return -1; // x not found
}

/*
 * Allocates a string with the absolute URL obtained by merging the absolute base and the relative URLs
 */
static char * merge_absolute_and_relative_urls(const char * absolute_url, const char * relative_url) {
  size_t absoute_key_url_len, last_slash_pos;
  char * absolute_key_url;
  const unsigned int max_levels = 100;
  int i;

  // allocate enough memory to contain `s` + `url` + \0
  absoute_key_url_len = strlen(absolute_url) + strlen(relative_url) + 1;
  absolute_key_url = (char*)tvh_malloc(absoute_key_url_len);
  memset(absolute_key_url, 0, absoute_key_url_len);

  // copy the url up to the last /
  // http://test/ab/cd becomes http://test/ab/
  last_slash_pos = last_index_of(absolute_url, '/');
  assert(last_slash_pos < absoute_key_url_len);
  assert(last_slash_pos > 0);
  memcpy(absolute_key_url, absolute_url, last_slash_pos+1);

  for (i = 0; i < max_levels && (strncmp(relative_url, "../", strlen("../")) == 0); i++) {
    // skip `../` in relative_url
    relative_url = relative_url + 3;

    // replace the last / with \0
    // http://test/ab/ becomes http://test/ab
    last_slash_pos = last_index_of(absolute_key_url, '/');
    assert(last_slash_pos < absoute_key_url_len);
    assert(last_slash_pos > 0);
    absolute_key_url[last_slash_pos] = 0;

    // keep until the remaining /
    // http://test/ab becomes http://test/
    last_slash_pos = last_index_of(absolute_key_url, '/');
    assert(last_slash_pos < absoute_key_url_len);
    assert(last_slash_pos > 0);
    absolute_key_url[last_slash_pos+1] = 0;
  }

  // concat `s` to the base URL
  assert(strlen(absolute_key_url) + strlen(relative_url) < absoute_key_url_len);
  memcpy(absolute_key_url+strlen(absolute_key_url), relative_url, strlen(relative_url)+1);

  return absolute_key_url;
}

static void
iptv_http_stream_end
  ( http_priv_t *hp, http_client_t *hc )
{
  char buf[64];

  tvh_mutex_lock(&iptv_lock);
  if (iptv_http_valid(hp, hc) && !hp->hls && !hp->finished) {
    if (hc->hc_code != HTTP_STATUS_OK) {
      snprintf(buf, sizeof(buf), "server returned code %d", hc->hc_code);
      iptv_http_schedule(hp, buf);
    } else if (hc->hc_csize && hc->hc_csize != (size_t)-1 &&
               hp->off >= hc->hc_csize) {
      /* a file, not a live stream */
      hp->finished = 1;
      tvhinfo(LS_IPTV, "%s - HTTP: end of file", hp->im->mm_nicename);
    } else {
      iptv_http_schedule(hp, "stream closed by the server");
    }
  }
  tvh_mutex_unlock(&iptv_lock);
}

static int
iptv_http_complete
  ( http_client_t *hc )
{
  http_priv_t *hp = hc->hc_aux;
  const char *s;
  char *url;
  htsmsg_t *m, *m2;
  int r;
  char * absolute_key_url = NULL;

  if (hp == NULL || hp->shutdown || hp->im == NULL)
    return 0;

  if (hp->m3u_header) {
    hp->m3u_header = 0;

    sbuf_append(&hp->m3u_sbuf, "", 1);

    if (hc->hc_url) {
      free(hp->host_url);
      hp->host_url = tvh_strdup(hc->hc_url);
    }
    m = parse_m3u((char *)hp->m3u_sbuf.sb_data, NULL, hp->host_url);
    sbuf_free(&hp->m3u_sbuf);
url:
    url = iptv_http_get_url(hp, m);
    if (hp->hls_m3u == m)
      m = NULL;
    if (hp->hls_key) {
      s = htsmsg_get_str(hp->hls_key, "METHOD");
      if (s == NULL || strcmp(s, "AES-128")) {
        tvherror(LS_IPTV, "unknown crypto method '%s'", s);
        goto end;
      }
      memset(&hp->hls_aes128.iv, 0, sizeof(hp->hls_aes128.iv));
      s = htsmsg_get_str(hp->hls_key, "IV");
      if (s != NULL) {
        if (s[0] != '0' || (s[1] != 'x' && s[1] != 'X') ||
            strlen(s) != (AES_BLOCK_SIZE * 2) + 2) {
          tvherror(LS_IPTV, "unknown IV type or length (%s)", s);
          goto end;
        }
        hex2bin(hp->hls_aes128.iv, sizeof(hp->hls_aes128.iv), s + 2);
      }
      s = htsmsg_get_str(hp->hls_key, "URI");
      if (s == NULL) {
        tvherror(LS_IPTV, "no URI in KEY attribute");
        goto end;
      }
      if (memcmp(s, "../", strlen("../")) == 0) {
        tvhtrace(LS_IPTV, "KEY URI: relative URL detected (%s), rewriting it", s);
        absolute_key_url = merge_absolute_and_relative_urls(url, s);
        s = absolute_key_url;
        tvhtrace(LS_IPTV, "new KEY URI: '%s'", s);
      }
      hp->hls_encrypted = 1;
      if (strcmp(hp->hls_key_url ?: "", s)) {
        free(hp->hls_key_url);
        hp->hls_key_url = strdup(s);
        free(hp->hls_url_after_key);
        hp->hls_url_after_key = url;
        url = strdup(s);
        hc->hc_data_complete = iptv_http_complete_key;
        sbuf_reset(&hp->key_sbuf, 32);
      }
    }
    tvhtrace(LS_IPTV, "m3u url: '%s'", url);
    if (url == NULL) {
      tvherror(LS_IPTV, "m3u contents parsing failed");
      goto fin;
    }
new_m3u:
    iptv_http_reconnect(hc, url);
end:
    free(url);
    free(absolute_key_url);
fin:
    htsmsg_destroy(m);
  } else {
    if (hp->hls_url && hp->hls_m3u) {
      m = hp->hls_m3u;
      hp->hls_m3u = NULL;
      m2 = htsmsg_get_list(m, "items");
      if (m2 && htsmsg_is_empty(m2)) {
        r = htsmsg_get_bool_or_default(m, "x-endlist", 0);
        hp->hls_url2 = 0;
        if (r == 0) {
          url = tvh_strdup(hp->hls_url);
          goto new_m3u;
        }
        htsmsg_destroy(m);
      } else {
        goto url;
      }
    } else if (!hp->hls && (hc->hc_code < 300 || hc->hc_code >= 400)) {
      iptv_http_stream_end(hp, hc);
    }
  }
  return 0;
}

/*
 * Connection closed
 */
static void
iptv_http_closed
  ( http_client_t *hc, int err )
{
  http_priv_t *hp = hc->hc_aux;
  char buf[128];

  /* no error - redirection or a regular end, see iptv_http_complete() */
  if (hp == NULL || err == 0)
    return;
  tvh_mutex_lock(&iptv_lock);
  if (iptv_http_valid(hp, hc)) {
    snprintf(buf, sizeof(buf), "connection failed (%s)", strerror(err));
    iptv_http_schedule(hp, buf);
  }
  tvh_mutex_unlock(&iptv_lock);
}

static int
iptv_http_complete_key
  ( http_client_t *hc )
{
  http_priv_t *hp = hc->hc_aux;

  if (hp == NULL || hp->shutdown)
    return 0;
  tvhtrace(LS_IPTV, "received key len %d", hp->key_sbuf.sb_ptr);
  if (hp->key_sbuf.sb_ptr != AES_BLOCK_SIZE) {
    tvherror(LS_IPTV, "AES-128 key wrong length (%d)\n", hp->key_sbuf.sb_ptr);
    return 0;
  }
  AES_set_decrypt_key(hp->key_sbuf.sb_data, 128, &hp->hls_aes128.key);
  hc->hc_data_complete = iptv_http_complete;
  iptv_http_reconnect(hc, hp->hls_url_after_key);
  free(hp->hls_url_after_key);
  hp->hls_url_after_key = NULL;
  htsmsg_destroy(hp->hls_key);
  hp->hls_key = NULL;
  return 0;
}

/*
 * Custom headers
 */
static void
iptv_http_create_header
  ( http_client_t *hc, http_arg_list_t *h, const url_t *url, int keepalive )
{
  http_priv_t *hp = hc->hc_aux;

  if (hp == NULL || hp->shutdown || hp->im == NULL)
    return;
  http_client_basic_args(hc, h, url, keepalive);
  http_client_add_args(hc, h, hp->hdr);
}

/*
 * Release the private structure, iptv_lock must be held
 */
static void
iptv_http_put( http_priv_t *hp )
{
  if (--hp->refcnt > 0)
    return;
  assert(hp->hc == NULL);
  sbuf_free(&hp->m3u_sbuf);
  sbuf_free(&hp->key_sbuf);
  htsmsg_destroy(hp->hls_m3u);
  htsmsg_destroy(hp->hls_key);
  free(hp->hls_url);
  free(hp->hls_url_after_key);
  free(hp->hls_key_url);
  free(hp->host_url);
  free(hp->url);
  free(hp->hdr);
  free(hp);
}

/*
 * Create HTTP client
 */
static http_client_t *
iptv_http_connect( http_priv_t *hp, const url_t *u )
{
  http_client_t *hc;

  if (!(hc = http_client_connect(hp, HTTP_VERSION_1_1, u->scheme,
                                 u->host, u->port, NULL)))
    return NULL;
  hc->hc_hdr_create      = iptv_http_create_header;
  hc->hc_hdr_received    = iptv_http_header;
  hc->hc_data_received   = iptv_http_data;
  hc->hc_data_complete   = iptv_http_complete;
  hc->hc_handle_location = 1;        /* allow redirects */
  hc->hc_io_size         = 128*1024; /* increase buffering */
  return hc;
}

/*
 * Register the client and send the request, iptv_lock must be held
 */
static int
iptv_http_request( http_client_t *hc, const url_t *u )
{
  int r;

  http_client_register(hc);          /* register to the HTTP thread */
  r = http_client_simple(hc, u);
  /* set the callback now, it must not be invoked with iptv_lock */
  tvh_mutex_lock(&hc->hc_mutex);
  if (r >= 0 && hc->hc_shutdown)
    r = -EIO;
  hc->hc_conn_closed = iptv_http_closed;
  tvh_mutex_unlock(&hc->hc_mutex);
  return r;
}

/*
 * Replace the HTTP client
 */
static void
iptv_http_reconnect_task( void *aux, int disarmed )
{
  http_priv_t *hp = aux;
  http_client_t *hc;
  iptv_mux_t *im;
  url_t u;

  tvh_mutex_lock(&iptv_lock);
  if (disarmed || hp->shutdown)
    goto end;

  /* the callbacks need iptv_lock and they are ignored from now */
  hc = hp->hc;
  hp->hc = NULL;
  tvh_mutex_unlock(&iptv_lock);

  /* close the old connection at first, the server might limit their count */
  http_client_close(hc);
  urlinit(&u);
  hc = urlparse(hp->url, &u) ? NULL : iptv_http_connect(hp, &u);

  tvh_mutex_lock(&iptv_lock);
  if (hp->shutdown) {
    tvh_mutex_unlock(&iptv_lock);
    http_client_close(hc);
    tvh_mutex_lock(&iptv_lock);
  } else {
    im = hp->im;
    hp->rc_state = RC_IDLE;
    hp->last_data = mclk();
    hp->hc = hc;
    /* the time base might be different */
    im->im_pcr = PTS_UNSET;
    im->im_pcr_pid = MPEGTS_PID_NONE;
    if (hc) {
      mtimer_arm_rel(&hp->timer, iptv_http_timer_cb, hp, sec2mono(1));
      if (iptv_http_request(hc, &u) < 0)
        iptv_http_schedule(hp, "unable to send the request");
    } else {
      iptv_http_schedule(hp, "unable to connect");
    }
  }
  urlreset(&u);
end:
  iptv_http_put(hp);
  tvh_mutex_unlock(&iptv_lock);
}

/*
 * Data watchdog / reconnection delay, global_lock is held
 */
static void
iptv_http_timer_cb( void *aux )
{
  http_priv_t *hp = aux;
  char buf[64];
  int timeout;

  tvh_mutex_lock(&iptv_lock);
  if (hp->shutdown || hp->hls || hp->finished)
    goto end;
  if (hp->rc_state == RC_WAIT) {
    hp->rc_state = RC_RUN;
    hp->refcnt++;
    tasklet_arm_alloc(iptv_http_reconnect_task, hp);
    goto end;
  }
  /*
   * The connection might be half-open, there is no other indication.
   * The time when the input is paused by us is not counted.
   */
  timeout = ((iptv_network_t *)hp->im->mm_network)->in_max_timeout;
  timeout = MINMAX(timeout ?: STALL_TIMEOUT_MAX, STALL_TIMEOUT_MIN, STALL_TIMEOUT_MAX);
  if (!hp->paused && mclk() - hp->last_data >= sec2mono(timeout)) {
    snprintf(buf, sizeof(buf), "no data for %d seconds", timeout);
    iptv_http_schedule(hp, buf);
  } else {
    mtimer_arm_rel(&hp->timer, iptv_http_timer_cb, hp, sec2mono(1));
  }
end:
  tvh_mutex_unlock(&iptv_lock);
}

/*
 * Setup HTTP(S) connection
 */
static int
iptv_http_start
  ( iptv_input_t *mi, iptv_mux_t *im, const char *raw, const url_t *u )
{
  http_priv_t *hp;
  http_client_t *hc;
  int r;

  sbuf_reset_and_alloc(&im->mm_iptv_buffer, IPTV_BUF_SIZE);

  hp = tvh_calloc(1, sizeof(*hp));
  hp->mi = mi;
  hp->im = im;
  hp->refcnt = 1;
  hp->url = strdup(raw);
  hp->hdr = im->mm_iptv_hdr ? strdup(im->mm_iptv_hdr) : NULL;
  sbuf_init(&hp->m3u_sbuf);
  sbuf_init(&hp->key_sbuf);
  if (!(hc = iptv_http_connect(hp, u))) {
    iptv_http_put(hp);
    return SM_CODE_TUNING_FAILED;
  }
  hp->hc = hc;
  hp->last_data = mclk();
  im->im_data = hp;
  iptv_input_mux_started(hp->mi, im, 1);
  r = iptv_http_request(hc, u);
  if (r < 0) {
    iptv_http_stop(mi, im);
    return SM_CODE_TUNING_FAILED;
  }
  mtimer_arm_rel(&hp->timer, iptv_http_timer_cb, hp, sec2mono(1));

  return 0;
}

/*
 * Stop connection
 */
static void
iptv_http_stop
  ( iptv_input_t *mi, iptv_mux_t *im )
{
  http_priv_t *hp = im->im_data;
  http_client_t *hc = hp->hc;

  /* the timers are not armed and im is not used when shutdown is set */
  hp->shutdown = 1;
  hp->hc = NULL;
  im->im_data = NULL;
  mtimer_disarm(&hp->timer);
  mtimer_disarm(&im->im_pause_timer);
  tvh_mutex_unlock(&iptv_lock);
  http_client_close(hc);
  tvh_mutex_lock(&iptv_lock);
  iptv_http_put(hp);
}

/*
 * Pause/Unpause
 */
static void
iptv_http_pause
  ( iptv_input_t *mi, iptv_mux_t *im, int pause )
{
  http_priv_t *hp = im->im_data;

  assert(pause == 0);
  if (hp == NULL || hp->hc == NULL)
    return;
  hp->paused = 0;
  hp->last_data = mclk();
  http_client_unpause(hp->hc);
}

/*
 * Initialise HTTP handler
 */

void
iptv_http_init ( void )
{
  static iptv_handler_t ih[] = {
    {
      .scheme = "http",
      .buffer_limit = 5000,
      .start  = iptv_http_start,
      .stop   = iptv_http_stop,
      .pause  = iptv_http_pause
    },
    {
      .scheme  = "https",
      .buffer_limit = 5000,
      .start  = iptv_http_start,
      .stop   = iptv_http_stop,
      .pause  = iptv_http_pause
    }
  };
  iptv_handler_register(ih, 2);
}
