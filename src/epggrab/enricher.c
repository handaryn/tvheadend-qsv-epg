/*
 *  Electronic Program Guide - XMLTV enrichers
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
 * The enrichers operate on the parsed XMLTV tree (htsmsg_t) before it is
 * imported into the EPG database, so they automatically apply to all
 * XMLTV grabbers (internal, external socket and the XMLTV sources).
 *
 * Missing data is only ever *added* to a <programme>, existing data is
 * never modified:
 *
 *   - DVB genre:  <category> mapped to a EN 300 468 genre name
 *   - SxxExx:     <episode-num system="xmltv_ns">
 *   - TheTVDB:    <icon src=""> (2:3 poster), <image type="backdrop">
 *                 (16:9 fanart), <desc>, <date>, <category>
 *   - TMDB:       artwork which is not available on TheTVDB
 *
 * Locking: the whole run is serialized by enricher_mutex (protects the
 * lookup cache and the TheTVDB token). global_lock is only taken briefly to snapshot
 * the configuration and to publish the statistics, it is NEVER held
 * across network I/O. Lock order: enricher_mutex -> global_lock.
 */

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "tvheadend.h"
#include "settings.h"
#include "htsmsg_json.h"
#include "htsmsg_xml.h"
#include "http.h"
#include "url.h"
#include "epg.h"
#include "epggrab.h"
#include "epggrab/enricher.h"

#ifndef TVDB_API /* might be overridden for testing */
#define TVDB_API              "https://api4.thetvdb.com/v4"
#endif
#define TVDB_ARTWORKS         "https://artworks.thetvdb.com"
#define TVDB_ART_SERIES_BG    3                /* /artwork/types */
#define TVDB_ART_MOVIE_BG     15
#define TVDB_TIMEOUT_SEC      15
#define TVDB_MAX_BODY         (4 * 1024 * 1024)
#define TVDB_SEARCH_LIMIT     5
#define TVDB_TOKEN_MAX_AGE    (25 * 24 * 3600) /* tokens are valid 1 month */
#define TVDB_MAX_ERRORS       3                /* consecutive, per run */
#define ENR_MAX_LOOKUP_SEC    (10 * 60)        /* remote lookups, per run */
#define TVDB_CACHE_FILE       "epggrab/tvdb_cache.json"
#define TVDB_TOKEN_FILE       "epggrab/tvdb_token.json"

#ifndef TMDB_API
#define TMDB_API              "https://api.themoviedb.org/3"
#endif
#define TMDB_IMAGES           "https://image.tmdb.org/t/p"

#define ENR_KEY_MAX           200              /* htsmsg field name limit */

/* **************************************************************************
 * State
 * *************************************************************************/

static tvh_mutex_t  enricher_mutex;
static htsmsg_t    *enricher_cache;       /* normalized title -> entry */
static int          enricher_cache_dirty;
static char        *enricher_token;
static char        *enricher_token_key;   /* fingerprint of apikey+pin */
static time_t       enricher_token_time;

typedef struct enr_run {
  /* configuration snapshot */
  int     dvb_genre;
  int     sxxexx;
  int     tvdb;
  int     tmdb;
  char   *api_key;
  char   *tmdb_key;
  char   *pin;
  int     max_lookups;
  time_t  ttl;
  time_t  now;
  /* state */
  int64_t deadline;                            /* for the remote lookups */
  int     tvdb_stop;
  int     tvdb_errors_seq;
  int     tmdb_stop;
  int     tmdb_errors_seq;
  /* statistics */
  int     programmes;
  int     genres_added;
  int     sxxexx_added;
  int     tvdb_lookups;
  int     tvdb_found;
  int     tvdb_notfound;
  int     tvdb_errors;
  int     tvdb_cached;
  int     tvdb_applied;
  int     tmdb_lookups;
  int     tmdb_found;
  int     tmdb_errors;
} enr_run_t;

static inline int
enricher_alive ( void )
{
  return tvheadend_is_running() && atomic_get(&epggrab_running);
}

/* **************************************************************************
 * Helpers
 * *************************************************************************/

/*
 * Append a new XMLTV element: <name attr="value">cdata</name>
 */
static void
enr_add_element ( htsmsg_t *tags, const char *name, const char *cdata,
                  const char *attr, const char *value )
{
  htsmsg_t *e = htsmsg_create_map(), *a;

  if (attr) {
    a = htsmsg_create_map();
    htsmsg_add_str(a, attr, value);
    htsmsg_add_msg(e, "attrib", a);
  }
  if (cdata)
    htsmsg_add_str(e, "cdata", cdata);
  htsmsg_add_msg(tags, name, e);
}

static inline int
enr_is_http_url ( const char *s )
{
  return s && (!strncmp(s, "http://", 7) || !strncmp(s, "https://", 8));
}

const char *
epggrab_enricher_get_backdrop ( htsmsg_t *tags )
{
  htsmsg_field_t *f;
  htsmsg_t *e;
  const char *s;

  HTSMSG_FOREACH(f, tags) {
    if (strcmp(htsmsg_field_name(f), "image") ||
        (e = htsmsg_get_map_by_field(f)) == NULL ||
        (s = htsmsg_xml_get_attr_str(e, "type")) == NULL ||
        strcmp(s, "backdrop"))
      continue;
    if (enr_is_http_url(s = htsmsg_get_str(e, "cdata")))
      return s;
  }
  return NULL;
}

/*
 * Case-insensitive search for a whole word (or phrase)
 */
static int
enr_word_match ( const char *hay, const char *word )
{
  size_t wl = strlen(word);
  const char *p;

  for (p = hay; *p; p++) {
    if (p != hay && isalnum((unsigned char)p[-1]))
      continue;
    if (strncasecmp(p, word, wl) == 0 && !isalnum((unsigned char)p[wl]))
      return 1;
  }
  return 0;
}

/*
 * Normalized lookup key: lower-case alphanumerics only (UTF-8 kept as is)
 */
static size_t
enr_key ( char *dst, size_t dstlen, const char *src, size_t srclen )
{
  size_t l = 0;
  unsigned char c;

  for ( ; srclen > 0 && *src && l + 1 < dstlen; src++, srclen--) {
    c = (unsigned char)*src;
    if (c >= 0x80)
      dst[l++] = c;
    else if (isalnum(c))
      dst[l++] = tolower(c);
  }
  dst[l] = '\0';
  return l;
}

static char *
enr_url_encode ( const char *s )
{
  static const char hex[] = "0123456789ABCDEF";
  char *r = malloc(strlen(s) * 3 + 1), *p = r;
  unsigned char c;

  for ( ; *s; s++) {
    c = (unsigned char)*s;
    if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
      *p++ = c;
    } else {
      *p++ = '%';
      *p++ = hex[c >> 4];
      *p++ = hex[c & 15];
    }
  }
  *p = '\0';
  return r;
}

static void
enr_fingerprint ( const char *a, const char *b, char *out, size_t outlen )
{
  uint64_t h = 1469598103934665603ULL; /* FNV-1a */
  const char *s;

  for (s = a; *s; s++) { h ^= (uint8_t)*s; h *= 1099511628211ULL; }
  h ^= '\n'; h *= 1099511628211ULL;
  for (s = b; *s; s++) { h ^= (uint8_t)*s; h *= 1099511628211ULL; }
  snprintf(out, outlen, "%016"PRIx64, h);
}

/* **************************************************************************
 * DVB genre mapping
 * *************************************************************************/

/*
 * The DVB names must match the EN 300 468 names in epg.c exactly
 * (checked at startup). More specific keywords first.
 */
static const struct {
  const char *keyword;
  const char *dvb;
} enr_genre_map[] = {
  { "football",        "Football / Soccer" },
  { "soccer",          "Football / Soccer" },
  { "tennis",          "Tennis / Squash" },
  { "squash",          "Tennis / Squash" },
  { "rugby",           "Team sports (excluding football)" },
  { "cricket",         "Team sports (excluding football)" },
  { "basketball",      "Team sports (excluding football)" },
  { "baseball",        "Team sports (excluding football)" },
  { "hockey",          "Team sports (excluding football)" },
  { "ice hockey",      "Team sports (excluding football)" },
  { "volleyball",      "Team sports (excluding football)" },
  { "handball",        "Team sports (excluding football)" },
  { "american football", "Team sports (excluding football)" },
  { "athletics",       "Athletics" },
  { "motor sport",     "Motor sport" },
  { "motorsport",      "Motor sport" },
  { "motor racing",    "Motor sport" },
  { "formula 1",       "Motor sport" },
  { "swimming",        "Water sport" },
  { "sailing",         "Water sport" },
  { "winter sports",   "Winter sports" },
  { "skiing",          "Winter sports" },
  { "equestrian",      "Equestrian" },
  { "horse racing",    "Equestrian" },
  { "boxing",          "Martial sports" },
  { "martial arts",    "Martial sports" },
  { "wrestling",       "Martial sports" },
  { "mma",             "Martial sports" },
  { "darts",           "Sports" },
  { "snooker",         "Sports" },
  { "golf",            "Sports" },
  { "cycling",         "Sports" },
  { "sports",          "Sports" },
  { "sport",           "Sports" },
  { "weather",         "News / Weather report" },
  { "news",            "News / Current affairs" },
  { "current affairs", "News / Current affairs" },
  { "documentary",     "Documentary" },
  { "documentaries",   "Documentary" },
  { "talk show",       "Talk show" },
  { "game show",       "Game show / Quiz / Contest" },
  { "quiz",            "Game show / Quiz / Contest" },
  { "reality",         "Show / Game show" },
  { "entertainment",   "Show / Game show" },
  { "variety",         "Variety show" },
  { "animation",       "Cartoons / Puppets" },
  { "animated",        "Cartoons / Puppets" },
  { "cartoon",         "Cartoons / Puppets" },
  { "cartoons",        "Cartoons / Puppets" },
  { "anime",           "Cartoons / Puppets" },
  { "kids",            "Children's / Youth programs" },
  { "children",        "Children's / Youth programs" },
  { "children's",      "Children's / Youth programs" },
  { "youth",           "Children's / Youth programs" },
  { "musical",         "Musical / Opera" },
  { "opera",           "Musical / Opera" },
  { "jazz",            "Jazz" },
  { "classical",       "Serious music / Classical music" },
  { "rock",            "Rock / Pop" },
  { "pop",             "Rock / Pop" },
  { "music",           "Music / Ballet / Dance" },
  { "dance",           "Music / Ballet / Dance" },
  { "sci-fi",          "Science fiction / Fantasy / Horror" },
  { "scifi",           "Science fiction / Fantasy / Horror" },
  { "science fiction", "Science fiction / Fantasy / Horror" },
  { "science-fiction", "Science fiction / Fantasy / Horror" },
  { "fantasy",         "Science fiction / Fantasy / Horror" },
  { "horror",          "Science fiction / Fantasy / Horror" },
  { "thriller",        "Detective / Thriller" },
  { "crime",           "Detective / Thriller" },
  { "detective",       "Detective / Thriller" },
  { "mystery",         "Detective / Thriller" },
  { "suspense",        "Detective / Thriller" },
  { "action",          "Adventure / Western / War" },
  { "adventure",       "Adventure / Western / War" },
  { "western",         "Adventure / Western / War" },
  { "war",             "Adventure / Western / War" },
  { "comedy",          "Comedy" },
  { "sitcom",          "Comedy" },
  { "soap",            "Soap / Melodrama / Folkloric" },
  { "romance",         "Romance" },
  { "drama",           "Movie / Drama" },
  { "movie",           "Movie / Drama" },
  { "film",            "Movie / Drama" },
  { "cooking",         "Cooking" },
  { "cookery",         "Cooking" },
  { "food",            "Cooking" },
  { "travel",          "Tourism / Travel" },
  { "tourism",         "Tourism / Travel" },
  { "gardening",       "Gardening" },
  { "diy",             "Handicraft" },
  { "motoring",        "Motoring" },
  { "cars",            "Motoring" },
  { "fitness",         "Fitness and health" },
  { "health",          "Fitness and health" },
  { "shopping",        "Advertisement / Shopping" },
  { "lifestyle",       "Leisure hobbies" },
  { "nature",          "Nature / Animals / Environment" },
  { "wildlife",        "Nature / Animals / Environment" },
  { "animals",         "Nature / Animals / Environment" },
  { "technology",      "Technology / Natural sciences" },
  { "science",         "Education / Science / Factual topics" },
  { "education",       "Education / Science / Factual topics" },
  { "educational",     "Education / Science / Factual topics" },
  { "history",         "Education / Science / Factual topics" },
  { "factual",         "Education / Science / Factual topics" },
  { "politics",        "Social / Political issues / Economics" },
  { "economics",       "Social / Political issues / Economics" },
  { "business",        "Social / Political issues / Economics" },
  { "religion",        "Religion" },
  { "arts",            "Arts / Culture (without music)" },
  { "culture",         "Arts / Culture (without music)" },
  { "fashion",         "Fashion" },
};

static const char *
enr_genre_lookup ( const char *category )
{
  size_t i;

  for (i = 0; i < ARRAY_SIZE(enr_genre_map); i++)
    if (enr_word_match(category, enr_genre_map[i].keyword))
      return enr_genre_map[i].dvb;
  return NULL;
}

static void
enr_genre_selftest ( void )
{
  epg_genre_list_t *egl;
  size_t i;

  for (i = 0; i < ARRAY_SIZE(enr_genre_map); i++) {
    egl = calloc(1, sizeof(*egl));
    if (!epg_genre_list_add_by_str(egl, enr_genre_map[i].dvb, NULL))
      tvhwarn(LS_EPGGRAB, "enricher: unknown DVB genre '%s'",
              enr_genre_map[i].dvb);
    epg_genre_list_destroy(egl);
  }
}

/*
 * Add <category> elements with the DVB genre names for categories which
 * are not already recognized by the XMLTV importer.
 */
static int
enr_dvb_genre ( htsmsg_t *tags )
{
  epg_genre_list_t *egl;
  htsmsg_field_t *f;
  htsmsg_t *e;
  const char *cat, *dvb, *add[8];
  int i, n = 0;

  egl = calloc(1, sizeof(*egl));
  HTSMSG_FOREACH(f, tags)
    if (!strcmp(htsmsg_field_name(f), "category") &&
        (e = htsmsg_get_map_by_field(f)) &&
        (cat = htsmsg_get_str(e, "cdata")))
      epg_genre_list_add_by_str(egl, cat, NULL);
  HTSMSG_FOREACH(f, tags) {
    if (strcmp(htsmsg_field_name(f), "category") ||
        (e = htsmsg_get_map_by_field(f)) == NULL ||
        (cat = htsmsg_get_str(e, "cdata")) == NULL ||
        (dvb = enr_genre_lookup(cat)) == NULL)
      continue;
    if (epg_genre_list_add_by_str(egl, dvb, NULL) && n < (int)ARRAY_SIZE(add))
      add[n++] = dvb;
  }
  epg_genre_list_destroy(egl);

  for (i = 0; i < n; i++)
    enr_add_element(tags, "category", add[i], NULL, NULL);
  return n;
}

/* **************************************************************************
 * SxxExx scraper
 * *************************************************************************/

static int
enr_parse_num ( const char **pp, int maxdigits, int *out )
{
  const char *p = *pp;
  int n = 0, d = 0;

  while (isdigit((unsigned char)*p)) {
    if (++d > maxdigits)
      return 0;
    n = n * 10 + (*p++ - '0');
  }
  if (d == 0)
    return 0;
  *out = n;
  *pp  = p;
  return 1;
}

static const char *
enr_skip_sep ( const char *p )
{
  while (*p == ' ' || *p == '\t' || *p == '.' || *p == ',' ||
         *p == ':' || *p == '-' || *p == '/' || *p == '_')
    p++;
  return p;
}

static const char *
enr_match_words ( const char *p, const char * const *words )
{
  size_t l;

  for ( ; *words; words++) {
    l = strlen(*words);
    if (strncasecmp(p, *words, l) == 0 && !isalpha((unsigned char)p[l]))
      return p + l;
  }
  return NULL;
}

/* S04E13, s4 e13, S04.E13 */
static int
enr_sxxexx_short ( const char *p, int *sn, int *en )
{
  if (*p != 'S' && *p != 's')
    return 0;
  p++;
  if (!enr_parse_num(&p, 4, sn))
    return 0;
  while (*p == ' ' || *p == '.' || *p == '-' || *p == '_')
    p++;
  if (*p != 'E' && *p != 'e')
    return 0;
  p++;
  return enr_parse_num(&p, 4, en);
}

/* Season X Episode Y, Series X, Ep. Y */
static int
enr_sxxexx_long ( const char *p, int *sn, int *en )
{
  static const char * const season_words[] = {
    "season", "series", "staffel", "saison", "temporada", "stagione", NULL
  };
  static const char * const episode_words[] = {
    "episode", "episodio", "épisode", "folge", "ep", NULL
  };

  if ((p = enr_match_words(p, season_words)) == NULL)
    return 0;
  p = enr_skip_sep(p);
  if (!enr_parse_num(&p, 4, sn))
    return 0;
  p = enr_skip_sep(p);
  if ((p = enr_match_words(p, episode_words)) == NULL)
    return 0;
  p = enr_skip_sep(p);
  return enr_parse_num(&p, 4, en);
}

/* 4x13 */
static int
enr_sxxexx_cross ( const char *p, int *sn, int *en )
{
  if (!enr_parse_num(&p, 2, sn) || (*p != 'x' && *p != 'X'))
    return 0;
  p++;
  return enr_parse_num(&p, 3, en) && !isalnum((unsigned char)*p);
}

static int
enr_sxxexx_scan ( const char *s, int *season, int *episode )
{
  const char *p;
  int sn, en;

  for (p = s; *p; p++) {
    if (p != s && isalnum((unsigned char)p[-1]))
      continue;
    if ((enr_sxxexx_short(p, &sn, &en) ||
         enr_sxxexx_long(p, &sn, &en) ||
         enr_sxxexx_cross(p, &sn, &en)) && sn > 0 && en > 0) {
      *season  = sn;
      *episode = en;
      return 1;
    }
  }
  return 0;
}

/*
 * Add <episode-num system="xmltv_ns"> if missing
 */
static int
enr_sxxexx ( htsmsg_t *tags )
{
  static const char * const fields[] = { "title", "sub-title", "desc" };
  htsmsg_field_t *f;
  htsmsg_t *e;
  const char *sys, *s;
  char buf[32];
  int sn = 0, en = 0, found = 0;
  size_t i;

  HTSMSG_FOREACH(f, tags) {
    if (strcmp(htsmsg_field_name(f), "episode-num") ||
        (e = htsmsg_get_map_by_field(f)) == NULL)
      continue;
    if ((sys = htsmsg_xml_get_attr_str(e, "system")) == NULL)
      continue;
    if (!strcmp(sys, "xmltv_ns"))
      return 0;
    if (!found && !strcmp(sys, "onscreen") &&
        (s = htsmsg_get_str(e, "cdata")) != NULL)
      found = enr_sxxexx_scan(s, &sn, &en);
  }
  for (i = 0; !found && i < ARRAY_SIZE(fields); i++)
    if ((s = htsmsg_xml_get_cdata_str(tags, fields[i])) != NULL)
      found = enr_sxxexx_scan(s, &sn, &en);
  if (!found)
    return 0;

  snprintf(buf, sizeof(buf), "%d.%d.", sn - 1, en - 1);
  enr_add_element(tags, "episode-num", buf, "system", "xmltv_ns");
  return 1;
}

/* **************************************************************************
 * HTTP (blocking, never call with global_lock held)
 * *************************************************************************/

typedef struct enr_http {
  tvh_mutex_t lock;
  tvh_cond_t  cond;
  int         done;
  int         code;
  int         error;
  char       *data;
  size_t      len;
  size_t      alloc;
} enr_http_t;

static int
enr_http_data_received ( http_client_t *hc, void *data, size_t len )
{
  enr_http_t *h = hc->hc_aux;
  size_t need, alloc;
  char *n;
  int r = 0;

  tvh_mutex_lock(&h->lock);
  need = h->len + len + 1;
  if (need > TVDB_MAX_BODY) {
    r = -EFBIG;
  } else if (need > h->alloc) {
    alloc = MAX(need, h->alloc * 2);
    if ((n = realloc(h->data, alloc)) == NULL) {
      r = -ENOMEM;
    } else {
      h->data  = n;
      h->alloc = alloc;
    }
  }
  if (r == 0) {
    memcpy(h->data + h->len, data, len);
    h->len += len;
    h->data[h->len] = '\0';
  } else {
    h->error = -r;
  }
  tvh_mutex_unlock(&h->lock);
  return r;
}

static int
enr_http_data_complete ( http_client_t *hc )
{
  enr_http_t *h = hc->hc_aux;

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
enr_http_conn_closed ( http_client_t *hc, int err )
{
  enr_http_t *h = hc->hc_aux;

  tvh_mutex_lock(&h->lock);
  if (!h->done) {
    h->code  = hc->hc_code;
    h->error = err ? err : ECONNRESET;
    h->done  = 1;
    tvh_cond_signal(&h->cond, 0);
  }
  tvh_mutex_unlock(&h->lock);
}

/*
 * Perform a GET (body == NULL) or a JSON POST request.
 * On success returns 0, the HTTP status in *code and the (possibly NULL)
 * response body in *resp (to be freed by the caller).
 */
static int
enr_http_request ( const char *url, const char *token, char *body,
                   int *code, char **resp )
{
  http_client_t *hc;
  http_arg_list_t hdr;
  enr_http_t h;
  url_t u;
  char buf[32], *auth;
  int64_t deadline;
  int r = -1;

  *code = 0;
  *resp = NULL;

  memset(&h, 0, sizeof(h));
  tvh_mutex_init(&h.lock, NULL);
  tvh_cond_init(&h.cond, 1);
  urlinit(&u);

  if (!enricher_alive())
    goto out;
  if (urlparse(url, &u) < 0 || u.host == NULL)
    goto out;
  hc = http_client_connect(&h, HTTP_VERSION_1_1, u.scheme, u.host, u.port, NULL);
  if (hc == NULL)
    goto out;
  hc->hc_data_received = enr_http_data_received;
  hc->hc_data_complete = enr_http_data_complete;
  hc->hc_conn_closed   = enr_http_conn_closed;
  http_client_register(hc);

  tvh_mutex_lock(&hc->hc_mutex);
  http_arg_init(&hdr);
  hc->hc_hdr_create(hc, &hdr, &u, 0);
  http_arg_set(&hdr, "Accept", "application/json");
  if (token) {
    auth = malloc(strlen(token) + 8);
    sprintf(auth, "Bearer %s", token);
    http_arg_set(&hdr, "Authorization", auth);
    free(auth);
  }
  if (body) {
    snprintf(buf, sizeof(buf), "%zu", strlen(body));
    http_arg_set(&hdr, "Content-Type", "application/json");
    http_arg_set(&hdr, "Content-Length", buf);
  }
  free(hc->hc_url);
  hc->hc_url = strdup(url);
  r = http_client_send(hc, body ? HTTP_CMD_POST : HTTP_CMD_GET,
                       u.path, u.query, &hdr, body, body ? strlen(body) : 0);
  tvh_mutex_unlock(&hc->hc_mutex);
  if (r < 0) {
    http_client_close(hc);
    r = -1;
    goto out;
  }

  deadline = mclk() + sec2mono(TVDB_TIMEOUT_SEC);
  tvh_mutex_lock(&h.lock);
  while (!h.done && enricher_alive() && mclk() < deadline)
    tvh_cond_timedwait(&h.cond, &h.lock, mclk() + ms2mono(500));
  tvh_mutex_unlock(&h.lock);

  /* no more callbacks after this call */
  http_client_close(hc);

  r = -1;
  if (h.done && !h.error) {
    *code = h.code;
    *resp = h.data;
    h.data = NULL;
    r = 0;
  }

out:
  free(h.data);
  urlreset(&u);
  tvh_cond_destroy(&h.cond);
  tvh_mutex_destroy(&h.lock);
  return r;
}

/* **************************************************************************
 * TheTVDB (enricher_mutex must be held)
 * *************************************************************************/

static void
tvdb_token_save ( void )
{
  htsmsg_t *m = htsmsg_create_map();

  if (enricher_token) {
    htsmsg_add_str(m, "token", enricher_token);
    htsmsg_add_str(m, "key", enricher_token_key ?: "");
    htsmsg_add_s64(m, "created", enricher_token_time);
  }
  hts_settings_save(m, TVDB_TOKEN_FILE);
  htsmsg_destroy(m);
}

static void
tvdb_token_clear ( void )
{
  free(enricher_token);
  free(enricher_token_key);
  enricher_token      = NULL;
  enricher_token_key  = NULL;
  enricher_token_time = 0;
}

static int
tvdb_token_valid ( enr_run_t *run )
{
  char fp[32];

  if (enricher_token == NULL || enricher_token_key == NULL)
    return 0;
  if (enricher_token_time + TVDB_TOKEN_MAX_AGE < run->now)
    return 0;
  enr_fingerprint(run->api_key, run->pin, fp, sizeof(fp));
  return strcmp(fp, enricher_token_key) == 0;
}

static int
tvdb_login ( enr_run_t *run )
{
  htsmsg_t *m, *data;
  const char *tok;
  char *body, *json = NULL, fp[32];
  int code, r;

  m = htsmsg_create_map();
  htsmsg_add_str(m, "apikey", run->api_key);
  if (run->pin[0])
    htsmsg_add_str(m, "pin", run->pin);
  body = htsmsg_json_serialize_to_str(m, 0);
  htsmsg_destroy(m);
  r = enr_http_request(TVDB_API "/login", NULL, body, &code, &json);
  free(body);

  tvdb_token_clear();
  if (r || code != HTTP_STATUS_OK || json == NULL) {
    tvherror(LS_EPGGRAB, "enricher: TheTVDB login failed (%s %d)",
             r ? "connection error" : "http", code);
    free(json);
    return -1;
  }
  m = htsmsg_json_deserialize(json);
  free(json);
  if (m && (data = htsmsg_get_map(m, "data")) != NULL &&
      (tok = htsmsg_get_str(data, "token")) != NULL && tok[0]) {
    enr_fingerprint(run->api_key, run->pin, fp, sizeof(fp));
    enricher_token      = strdup(tok);
    enricher_token_key  = strdup(fp);
    enricher_token_time = run->now;
  }
  htsmsg_destroy(m);
  tvdb_token_save();
  if (enricher_token == NULL) {
    tvherror(LS_EPGGRAB, "enricher: TheTVDB login - invalid response");
    return -1;
  }
  tvhinfo(LS_EPGGRAB, "enricher: TheTVDB login successful");
  return 0;
}

/*
 * Compare a TVDB name with the normalized title, ignoring a " (YYYY)" suffix
 */
static int
tvdb_name_match ( const char *name, const char *key )
{
  char buf[ENR_KEY_MAX + 1];
  const char *p;
  size_t l;

  if (name == NULL)
    return 0;
  enr_key(buf, sizeof(buf), name, strlen(name));
  if (strcmp(buf, key) == 0)
    return 1;
  l = strlen(name);
  if (l > 7 && name[l - 1] == ')' && (p = strrchr(name, '(')) != NULL) {
    enr_key(buf, sizeof(buf), name, p - name);
    return strcmp(buf, key) == 0;
  }
  return 0;
}

static int
tvdb_result_match ( htsmsg_t *r, const char *key )
{
  htsmsg_field_t *f;
  htsmsg_t *l;

  if (tvdb_name_match(htsmsg_get_str(r, "name"), key))
    return 1;
  if ((l = htsmsg_get_list(r, "aliases")) != NULL)
    HTSMSG_FOREACH(f, l)
      if (tvdb_name_match(htsmsg_field_get_str(f), key))
        return 1;
  if ((l = htsmsg_get_map(r, "translations")) != NULL)
    HTSMSG_FOREACH(f, l)
      if (tvdb_name_match(htsmsg_field_get_str(f), key))
        return 1;
  return 0;
}

/*
 * Persons and companies have no usable artwork
 */
static int
tvdb_type_match ( htsmsg_t *r )
{
  const char *s = htsmsg_get_str(r, "type");
  return s == NULL || !strcmp(s, "series") || !strcmp(s, "movie");
}

/*
 * Store the artwork URL (ignore the "missing image" placeholders)
 */
static int
tvdb_add_artwork ( htsmsg_t *e, const char *name, const char *url )
{
  char buf[1024];

  if (url && url[0] == '/') {
    snprintf(buf, sizeof(buf), TVDB_ARTWORKS "%s", url);
    url = buf;
  }
  if (!enr_is_http_url(url) || strstr(url, "/images/missing/"))
    return 0;
  htsmsg_set_str(e, name, url);
  return 1;
}

/*
 * Build a cache entry from the search response
 */
static htsmsg_t *
tvdb_entry_create ( enr_run_t *run, htsmsg_t *resp, const char *key )
{
  htsmsg_t *e, *list, *r = NULL, *gl, *ov;
  htsmsg_field_t *f = NULL;
  const char *s;
  int64_t year;
  char buf[16];

  e = htsmsg_create_map();
  htsmsg_add_s64(e, "t", run->now);

  if ((list = htsmsg_get_list(resp, "data")) != NULL)
    HTSMSG_FOREACH(f, list)
      if ((r = htsmsg_get_map_by_field(f)) != NULL &&
          tvdb_type_match(r) && tvdb_result_match(r, key))
        break;
  if (f == NULL || r == NULL) {
    htsmsg_add_s32(e, "found", 0);
    return e;
  }

  htsmsg_add_s32(e, "found", 1);
  if ((s = htsmsg_get_str(r, "tvdb_id")) != NULL)
    htsmsg_add_str(e, "id", s);
  if ((s = htsmsg_get_str(r, "type")) != NULL)
    htsmsg_add_str(e, "type", s);
  if ((s = htsmsg_get_str(r, "name")) != NULL)
    htsmsg_add_str(e, "name", s);
  if (!tvdb_add_artwork(e, "img", htsmsg_get_str(r, "image_url")))
    tvdb_add_artwork(e, "img", htsmsg_get_str(r, "thumbnail"));
  s = htsmsg_get_str(r, "overview");
  if ((s == NULL || !s[0]) && (ov = htsmsg_get_map(r, "overviews")) != NULL)
    s = htsmsg_get_str(ov, "eng");
  if (s && s[0])
    htsmsg_add_str(e, "desc", s);
  if (!htsmsg_get_s64(r, "year", &year) && year > 1800 && year < 2500) {
    snprintf(buf, sizeof(buf), "%"PRId64, year);
    htsmsg_add_str(e, "year", buf);
  }
  if ((list = htsmsg_get_list(r, "genres")) != NULL) {
    gl = htsmsg_create_list();
    HTSMSG_FOREACH(f, list)
      if ((s = htsmsg_field_get_str(f)) != NULL && s[0])
        htsmsg_add_str(gl, NULL, s);
    if (!htsmsg_is_empty(gl)) {
      htsmsg_add_msg(e, "genres", gl);
    } else {
      htsmsg_destroy(gl);
    }
  }
  return e;
}

/*
 * Authorized GET request (renews the token when required).
 * Returns 0 and the HTTP status in *code or a negative value on error.
 */
static int
tvdb_get ( enr_run_t *run, const char *url, int *code, htsmsg_t **resp )
{
  char *json = NULL;
  int attempt, r = -1;

  *code = 0;
  *resp = NULL;
  for (attempt = 0; attempt < 2; attempt++) {
    if (!tvdb_token_valid(run) && tvdb_login(run)) {
      run->tvdb_stop = 1;
      return -1;
    }
    r = enr_http_request(url, enricher_token, NULL, code, &json);
    if (r == 0 && *code == HTTP_STATUS_UNAUTHORIZED) {
      /* token expired or revoked - login again */
      free(json);
      json = NULL;
      tvdb_token_clear();
      r = -1;
      continue;
    }
    break;
  }
  if (r == 0 && *code == HTTP_STATUS_OK &&
      (json == NULL || (*resp = htsmsg_json_deserialize(json)) == NULL))
    r = -1;
  free(json);
  return r;
}

static void
tvdb_error ( enr_run_t *run, const char *what, const char *title, int r, int code )
{
  run->tvdb_errors++;
  if (!run->tvdb_stop)
    tvhwarn(LS_EPGGRAB, "enricher: TheTVDB %s for '%s' failed (%s %d)",
            what, title, r ? "connection error" : "http", code);
  if (++run->tvdb_errors_seq >= TVDB_MAX_ERRORS)
    run->tvdb_stop = 1;
}

/*
 * Select the best background from the (extended) record
 */
static void
tvdb_fanart_select ( htsmsg_t *e, htsmsg_t *resp, int type )
{
  htsmsg_t *data, *list, *a;
  htsmsg_field_t *f;
  const char *s, *best = NULL;
  int64_t score, best_score = 0;

  if ((data = htsmsg_get_map(resp, "data")) == NULL ||
      (list = htsmsg_get_list(data, "artworks")) == NULL)
    return;
  HTSMSG_FOREACH(f, list) {
    if ((a = htsmsg_get_map_by_field(f)) == NULL ||
        htsmsg_get_s32_or_default(a, "type", 0) != type ||
        (s = htsmsg_get_str(a, "image")) == NULL || !s[0])
      continue;
    score = htsmsg_get_s64_or_default(a, "score", 0);
    if (!htsmsg_get_bool_or_default(a, "includesText", 0))
      score += 1LL << 40; /* prefer clean artwork */
    if (best == NULL || score > best_score) {
      best = s;
      best_score = score;
    }
  }
  if (best)
    tvdb_add_artwork(e, "fanart", best);
}

/*
 * Look up the widescreen background of the found series / movie.
 * Returns 0 when the lookup is finished (even if there's no artwork).
 */
static int
tvdb_fanart ( enr_run_t *run, htsmsg_t *e, const char *title )
{
  const char *id = htsmsg_get_str(e, "id");
  const char *type = htsmsg_get_str(e, "type");
  htsmsg_t *resp;
  char url[256];
  int code, r, movie;

  if (id == NULL || type == NULL || !id[0] ||
      strspn(id, "0123456789") != strlen(id))
    return 0;
  movie = !strcmp(type, "movie");
  if (movie)
    snprintf(url, sizeof(url), TVDB_API "/movies/%s/extended", id);
  else /* the extended record, but only with the wanted artworks */
    snprintf(url, sizeof(url), TVDB_API "/series/%s/artworks?type=%d",
             id, TVDB_ART_SERIES_BG);
  r = tvdb_get(run, url, &code, &resp);
  if (r == 0 && resp)
    tvdb_fanart_select(e, resp, movie ? TVDB_ART_MOVIE_BG : TVDB_ART_SERIES_BG);
  htsmsg_destroy(resp);
  if (r == 0 && (code == HTTP_STATUS_OK || code == HTTP_STATUS_NOT_FOUND ||
                 code == HTTP_STATUS_BAD_REQUEST))
    return 0;
  tvdb_error(run, "artwork lookup", title, r, code);
  return -1;
}

/*
 * Search the title, store the result into the cache.
 * Returns the cache entry or NULL on error.
 */
static htsmsg_t *
tvdb_search ( enr_run_t *run, const char *title, const char *key )
{
  htsmsg_t *resp, *e;
  char *q, *url;
  int code, r;
  size_t ul;

  q = enr_url_encode(title);
  ul = strlen(TVDB_API) + strlen(q) + 64;
  url = malloc(ul);
  snprintf(url, ul, TVDB_API "/search?query=%s&limit=%d", q, TVDB_SEARCH_LIMIT);
  free(q);
  r = tvdb_get(run, url, &code, &resp);
  free(url);

  if (resp == NULL) {
    tvdb_error(run, "search", title, r, code);
    return NULL;
  }

  e = tvdb_entry_create(run, resp, key);
  htsmsg_destroy(resp);
  run->tvdb_errors_seq = 0;
  if (htsmsg_get_s32_or_default(e, "found", 0))
    run->tvdb_found++;
  else
    run->tvdb_notfound++;
  /* without this flag, the lookup is repeated in the next run */
  if (tvdb_fanart(run, e, title) == 0)
    htsmsg_add_s32(e, "tvdb", 1);
  enricher_cache_dirty = 1;
  return htsmsg_set_msg(enricher_cache, key, e);
}

/* **************************************************************************
 * TMDB - artwork fallback (enricher_mutex must be held)
 * *************************************************************************/

static int
tmdb_result_match ( htsmsg_t *r, htsmsg_t *e, const char *key )
{
  static const char * const names[] = {
    "title", "original_title", "name", "original_name"
  };
  const char *type = htsmsg_get_str(r, "media_type"), *s;
  int i, y1, y2, movie;

  if (type == NULL || (strcmp(type, "movie") && strcmp(type, "tv")))
    return 0;
  movie = !strcmp(type, "movie");

  for (i = 0; i < ARRAY_SIZE(names); i++)
    if (tvdb_name_match(htsmsg_get_str(r, names[i]), key))
      break;
  if (i >= ARRAY_SIZE(names))
    return 0;

  /* Must be the same programme when it's already known from TheTVDB */
  if ((s = htsmsg_get_str(e, "type")) != NULL && movie != !strcmp(s, "movie"))
    return 0;
  if ((s = htsmsg_get_str(e, "year")) != NULL && (y1 = atoi(s)) > 0 &&
      (s = htsmsg_get_str(r, movie ? "release_date" : "first_air_date")) &&
      (y2 = atoi(s)) > 0 && abs(y1 - y2) > 1)
    return 0;
  return 1;
}

static int
tmdb_add_artwork ( htsmsg_t *e, const char *name, htsmsg_t *r,
                   const char *field, const char *size )
{
  const char *s = htsmsg_get_str(r, field);
  char buf[512];

  if (htsmsg_get_str(e, name) || s == NULL || s[0] != '/')
    return 0;
  snprintf(buf, sizeof(buf), TMDB_IMAGES "/%s%s", size, s);
  htsmsg_set_str(e, name, buf);
  return 1;
}

/*
 * Add the missing artwork to the cache entry
 */
static void
tmdb_search ( enr_run_t *run, const char *title, const char *key, htsmsg_t *e )
{
  /* API read access token (JWT) or the (v3) API key */
  const int bearer = strchr(run->tmdb_key, '.') != NULL;
  htsmsg_t *resp = NULL, *list, *m;
  htsmsg_field_t *f;
  char *q, *k, *url, *json = NULL;
  int code = 0, r, n = 0;
  size_t ul;

  q = enr_url_encode(title);
  k = enr_url_encode(bearer ? "" : run->tmdb_key);
  ul = strlen(TMDB_API) + strlen(q) + strlen(k) + 64;
  url = malloc(ul);
  snprintf(url, ul, TMDB_API "/search/multi?query=%s%s%s",
           q, bearer ? "" : "&api_key=", k);
  free(q);
  free(k);
  run->tmdb_lookups++;
  r = enr_http_request(url, bearer ? run->tmdb_key : NULL, NULL, &code, &json);
  free(url);
  if (r == 0 && code == HTTP_STATUS_OK && json)
    resp = htsmsg_json_deserialize(json);
  free(json);

  if (resp == NULL) {
    run->tmdb_errors++;
    if (r == 0 && code == HTTP_STATUS_UNAUTHORIZED) {
      tvherror(LS_EPGGRAB, "enricher: TMDB API key is not valid");
      run->tmdb_stop = 1;
      return;
    }
    tvhwarn(LS_EPGGRAB, "enricher: TMDB search for '%s' failed (%s %d)",
            title, r ? "connection error" : "http", code);
    if (++run->tmdb_errors_seq >= TVDB_MAX_ERRORS)
      run->tmdb_stop = 1;
    return;
  }
  run->tmdb_errors_seq = 0;

  if ((list = htsmsg_get_list(resp, "results")) != NULL)
    HTSMSG_FOREACH(f, list) {
      if ((m = htsmsg_get_map_by_field(f)) == NULL ||
          !tmdb_result_match(m, e, key))
        continue;
      n  = tmdb_add_artwork(e, "img", m, "poster_path", "w500");
      n += tmdb_add_artwork(e, "fanart", m, "backdrop_path", "w1280");
      if (n)
        break;
    }
  htsmsg_destroy(resp);
  if (n) {
    htsmsg_set_s32(e, "found", 1);
    run->tmdb_found++;
  }
  htsmsg_set_s32(e, "tmdb", 1);
  enricher_cache_dirty = 1;
}

/* **************************************************************************
 * Lookup (enricher_mutex must be held)
 * *************************************************************************/

static inline int
enr_entry_flag ( htsmsg_t *e, const char *name )
{
  return htsmsg_get_s32_or_default(e, name, 0) != 0;
}

static inline int
enr_tmdb_wanted ( enr_run_t *run, htsmsg_t *e )
{
  return run->tmdb && !enr_entry_flag(e, "tmdb") &&
         (!htsmsg_get_str(e, "img") || !htsmsg_get_str(e, "fanart"));
}

/*
 * Remote lookup, e is the current (incomplete) cache entry or NULL.
 * Returns the new entry or NULL.
 */
static htsmsg_t *
enr_lookup ( enr_run_t *run, const char *title, const char *key, htsmsg_t *e )
{
  if (run->tvdb) {
    if (e == NULL || !enr_entry_flag(e, "tvdb")) {
      if (run->tvdb_stop || (e = tvdb_search(run, title, key)) == NULL)
        return NULL;
    }
  } else if (e == NULL) {
    if (run->tmdb_stop)
      return NULL;
    e = htsmsg_create_map();
    htsmsg_add_s64(e, "t", run->now);
    htsmsg_add_s32(e, "found", 0);
    e = htsmsg_set_msg(enricher_cache, key, e);
  }
  if (enr_tmdb_wanted(run, e) && !run->tmdb_stop && enricher_alive())
    tmdb_search(run, title, key, e);
  return e;
}

static int
tvdb_needed ( htsmsg_t *tags )
{
  return htsmsg_get_map(tags, "icon") == NULL ||
         epggrab_enricher_get_backdrop(tags) == NULL ||
         htsmsg_get_map(tags, "desc") == NULL ||
         htsmsg_get_map(tags, "date") == NULL ||
         htsmsg_get_map(tags, "category") == NULL;
}

/*
 * Inject the cached data into the programme (only the missing elements)
 */
static int
tvdb_apply ( htsmsg_t *tags, htsmsg_t *e )
{
  htsmsg_field_t *f;
  htsmsg_t *l;
  const char *s;
  int n = 0;

  if (!htsmsg_get_s32_or_default(e, "found", 0))
    return 0;
  if (htsmsg_get_map(tags, "icon") == NULL &&
      (s = htsmsg_get_str(e, "img")) != NULL) {
    enr_add_element(tags, "icon", NULL, "src", s);
    n++;
  }
  if (epggrab_enricher_get_backdrop(tags) == NULL &&
      (s = htsmsg_get_str(e, "fanart")) != NULL) {
    enr_add_element(tags, "image", s, "type", "backdrop");
    n++;
  }
  if (htsmsg_get_map(tags, "desc") == NULL &&
      (s = htsmsg_get_str(e, "desc")) != NULL) {
    enr_add_element(tags, "desc", s, NULL, NULL);
    n++;
  }
  if (htsmsg_get_map(tags, "date") == NULL &&
      (s = htsmsg_get_str(e, "year")) != NULL) {
    enr_add_element(tags, "date", s, NULL, NULL);
    n++;
  }
  if (htsmsg_get_map(tags, "category") == NULL &&
      (l = htsmsg_get_list(e, "genres")) != NULL) {
    HTSMSG_FOREACH(f, l)
      if ((s = htsmsg_field_get_str(f)) != NULL)
        enr_add_element(tags, "category", s, NULL, NULL);
    n++;
  }
  return n > 0;
}

/*
 * The other imports wait for enricher_mutex, so a slow server must not block
 * them for hours. The remaining titles are looked up in the next run.
 */
static int
enr_expired ( enr_run_t *run )
{
  if (getfastmonoclock() < run->deadline)
    return 0;
  if (!run->tvdb_stop || !run->tmdb_stop)
    tvhwarn(LS_EPGGRAB, "enricher: lookups take too long, "
                        "the rest is postponed to the next run");
  run->tvdb_stop = run->tmdb_stop = 1;
  return 1;
}

static void
tvdb_enrich ( enr_run_t *run, htsmsg_t *tags )
{
  const char *title;
  char key[ENR_KEY_MAX + 1];
  htsmsg_t *e, *n;

  if (!tvdb_needed(tags) ||
      (title = htsmsg_xml_get_cdata_str(tags, "title")) == NULL ||
      enr_key(key, sizeof(key), title, strlen(title)) == 0)
    return;

  e = htsmsg_get_map(enricher_cache, key);
  if (e && htsmsg_get_s64_or_default(e, "t", 0) + run->ttl < run->now)
    e = NULL;
  if (e && (!run->tvdb || enr_entry_flag(e, "tvdb")) &&
      !enr_tmdb_wanted(run, e)) {
    run->tvdb_cached++;
  } else {
    /* an incomplete entry is still usable when the lookup fails */
    if (run->tvdb_lookups < run->max_lookups && enricher_alive() &&
        !enr_expired(run) &&
        !(run->tvdb ? run->tvdb_stop : run->tmdb_stop)) {
      run->tvdb_lookups++;
      if ((n = enr_lookup(run, title, key, e)) != NULL)
        e = n;
    }
    if (e == NULL)
      return;
  }
  if (tvdb_apply(tags, e))
    run->tvdb_applied++;
}

/* **************************************************************************
 * Cache persistence (enricher_mutex must be held)
 * *************************************************************************/

static void
enr_cache_prune ( time_t now, time_t ttl )
{
  htsmsg_field_t *f, *n;
  htsmsg_t *e;

  for (f = TAILQ_FIRST(&enricher_cache->hm_fields); f; f = n) {
    n = TAILQ_NEXT(f, hmf_link);
    e = htsmsg_get_map_by_field(f);
    if (e == NULL || htsmsg_get_s64_or_default(e, "t", 0) + ttl < now) {
      htsmsg_field_destroy(enricher_cache, f);
      enricher_cache_dirty = 1;
    }
  }
}

static void
enr_cache_save ( void )
{
  if (!enricher_cache_dirty)
    return;
  hts_settings_save(enricher_cache, TVDB_CACHE_FILE);
  enricher_cache_dirty = 0;
}

static void
enr_state_load ( void )
{
  htsmsg_t *m;
  const char *s, *k;

  enricher_cache = hts_settings_load(TVDB_CACHE_FILE);
  if (enricher_cache && enricher_cache->hm_islist) {
    htsmsg_destroy(enricher_cache);
    enricher_cache = NULL;
  }
  if (enricher_cache == NULL)
    enricher_cache = htsmsg_create_map();

  if ((m = hts_settings_load(TVDB_TOKEN_FILE)) != NULL) {
    if ((s = htsmsg_get_str(m, "token")) != NULL && s[0] &&
        (k = htsmsg_get_str(m, "key")) != NULL) {
      enricher_token      = strdup(s);
      enricher_token_key  = strdup(k);
      enricher_token_time = htsmsg_get_s64_or_default(m, "created", 0);
    }
    htsmsg_destroy(m);
  }
}

/* **************************************************************************
 * Run
 * *************************************************************************/

static void
enr_publish_stats ( enr_run_t *run, const char *modid, int64_t ms )
{
  char buf[512], tbuf[32];
  struct tm tm;
  size_t l = 0;

  localtime_r(&run->now, &tm);
  strftime(tbuf, sizeof(tbuf), "%F %T", &tm);
  tvh_strlcatf(buf, sizeof(buf), l, "%s [%s]: %d programmes",
               tbuf, modid ?: "xmltv", run->programmes);
  if (run->dvb_genre)
    tvh_strlcatf(buf, sizeof(buf), l, ", %d genres", run->genres_added);
  if (run->sxxexx)
    tvh_strlcatf(buf, sizeof(buf), l, ", %d SxxExx", run->sxxexx_added);
  if (run->tvdb || run->tmdb)
    tvh_strlcatf(buf, sizeof(buf), l,
                 ", TVDB: %d enriched, %d lookups (%d found, %d not found, "
                 "%d errors), %d cached",
                 run->tvdb_applied, run->tvdb_lookups, run->tvdb_found,
                 run->tvdb_notfound, run->tvdb_errors, run->tvdb_cached);
  if (run->tmdb)
    tvh_strlcatf(buf, sizeof(buf), l,
                 ", TMDB: %d lookups (%d found, %d errors)",
                 run->tmdb_lookups, run->tmdb_found, run->tmdb_errors);
  tvh_strlcatf(buf, sizeof(buf), l, ", %"PRId64" ms", ms);

  tvhinfo(LS_EPGGRAB, "enricher: %s", buf);

  tvh_mutex_lock(&global_lock);
  free(epggrab_enricher_conf.tvdb_last_stats);
  epggrab_enricher_conf.tvdb_last_stats = strdup(buf);
  idnode_notify_changed(&epggrab_enricher_conf.idnode);
  tvh_mutex_unlock(&global_lock);
}

void
epggrab_enricher_run ( const char *modid, htsmsg_t *tv )
{
  epggrab_enricher_conf_t *c = &epggrab_enricher_conf;
  htsmsg_t *tags, *prog, *ptags;
  htsmsg_field_t *f;
  enr_run_t run;
  int64_t tm1;

  if (tv == NULL || (tags = htsmsg_get_map(tv, "tags")) == NULL)
    return;

  /* Configuration snapshot */
  memset(&run, 0, sizeof(run));
  tvh_mutex_lock(&global_lock);
  run.dvb_genre   = c->dvb_genre_enabled;
  run.sxxexx      = c->sxxexx_enabled;
  run.tvdb        = c->tvdb_enabled;
  run.api_key     = strdup(c->tvdb_api_key ?: "");
  run.pin         = strdup(c->tvdb_pin ?: "");
  run.tmdb_key    = strdup(c->tmdb_api_key ?: "");
  run.tmdb        = run.tvdb && run.tmdb_key[0];
  run.max_lookups = c->tvdb_max_lookups;
  run.ttl         = (time_t)MAX(c->tvdb_cache_ttl_days, 1) * 24 * 3600;
  tvh_mutex_unlock(&global_lock);

  if (run.tvdb && run.api_key[0] == '\0') {
    if (!run.tmdb)
      tvhwarn(LS_EPGGRAB, "enricher: TheTVDB enabled but no API key configured");
    run.tvdb = 0;
  }
  if (!run.dvb_genre && !run.sxxexx && !run.tvdb && !run.tmdb)
    goto out;

  tm1 = getfastmonoclock();
  tvh_mutex_lock(&enricher_mutex);
  run.now = gclk();
  run.deadline = getfastmonoclock() + sec2mono(ENR_MAX_LOOKUP_SEC);

  HTSMSG_FOREACH(f, tags) {
    if (strcmp(htsmsg_field_name(f), "programme") ||
        (prog = htsmsg_get_map_by_field(f)) == NULL ||
        (ptags = htsmsg_get_map(prog, "tags")) == NULL)
      continue;
    run.programmes++;
    if (run.sxxexx)
      run.sxxexx_added += enr_sxxexx(ptags);
    if (run.tvdb || run.tmdb)
      tvdb_enrich(&run, ptags);
    if (run.dvb_genre) /* last - maps the TVDB genres, too */
      run.genres_added += enr_dvb_genre(ptags);
  }

  if (enricher_cache_dirty)
    enr_cache_prune(run.now, run.ttl);
  enr_cache_save();
  tvh_mutex_unlock(&enricher_mutex);

  enr_publish_stats(&run, modid, mono2ms(getfastmonoclock() - tm1));

out:
  free(run.api_key);
  free(run.pin);
  free(run.tmdb_key);
}

/* **************************************************************************
 * Class
 * *************************************************************************/

static htsmsg_t *
epggrab_enricher_class_save ( idnode_t *self, char *filename, size_t fsize )
{
  htsmsg_t *m = htsmsg_create_map();
  idnode_save(&epggrab_enricher_conf.idnode, m);
  if (filename)
    snprintf(filename, fsize, "epggrab/enricher");
  return m;
}

epggrab_enricher_conf_t epggrab_enricher_conf = {
  .idnode.in_class = &epggrab_enricher_class
};

const idclass_t epggrab_enricher_class = {
  .ic_snode      = &epggrab_enricher_conf.idnode,
  .ic_class      = "epggrab_enricher",
  .ic_caption    = N_("Channels / EPG - EPG Enrichers"),
  .ic_event      = "epggrab_enricher",
  .ic_perm_def   = ACCESS_ADMIN,
  .ic_save       = epggrab_enricher_class_save,
  .ic_groups     = (const property_group_t[]) {
      {
         .name   = N_("Genre"),
         .number = 1,
      },
      {
         .name   = N_("Episode Numbering"),
         .number = 2,
      },
      {
         .name   = N_("TheTVDB"),
         .number = 3,
      },
      {
         .name   = N_("TMDB"),
         .number = 4,
      },
      {
         .name   = N_("Recordings"),
         .number = 5,
      },
    {}
  },
  .ic_properties = (const property_t[]){
    {
      .type   = PT_BOOL,
      .id     = "dvb_genre_enabled",
      .name   = N_("Map categories to DVB genres"),
      .desc   = N_("Map common XMLTV categories (Action, Drama, Comedy, "
                   "Sports, Football, Darts, News, Documentary, Kids, "
                   "Music, Sci-Fi, Horror, Thriller, Reality, Cooking, "
                   "Travel, ...) to the DVB (EN 300 468) content genres "
                   "used by Tvheadend (EPG genre filters, autorecs, "
                   "clients)."),
      .off    = offsetof(epggrab_enricher_conf_t, dvb_genre_enabled),
      .group  = 1,
    },
    {
      .type   = PT_BOOL,
      .id     = "sxxexx_enabled",
      .name   = N_("Scrape season/episode numbers"),
      .desc   = N_("When a programme has no xmltv_ns episode number, "
                   "scrape it from the title, sub-title or description "
                   "(S04E13, Season 4 Episode 13, Series 4 Episode 13, "
                   "4x13)."),
      .off    = offsetof(epggrab_enricher_conf_t, sxxexx_enabled),
      .group  = 2,
    },
    {
      .type   = PT_BOOL,
      .id     = "tvdb_enabled",
      .name   = N_("Enable TheTVDB lookups"),
      .desc   = N_("Look up the programme titles on TheTVDB (API v4) "
                   "and add the missing artwork (poster and widescreen "
                   "fanart), description, year and categories. The "
                   "results are cached."),
      .off    = offsetof(epggrab_enricher_conf_t, tvdb_enabled),
      .group  = 3,
    },
    {
      .type   = PT_STR,
      .id     = "tvdb_api_key",
      .name   = N_("API key"),
      .desc   = N_("TheTVDB v4 API key."),
      .off    = offsetof(epggrab_enricher_conf_t, tvdb_api_key),
      .opts   = PO_PASSWORD,
      .group  = 3,
    },
    {
      .type   = PT_STR,
      .id     = "tvdb_pin",
      .name   = N_("Subscriber PIN"),
      .desc   = N_("TheTVDB subscriber PIN (only required for user "
                   "supported API keys)."),
      .off    = offsetof(epggrab_enricher_conf_t, tvdb_pin),
      .opts   = PO_PASSWORD,
      .group  = 3,
    },
    {
      .type   = PT_INT,
      .id     = "tvdb_max_lookups",
      .name   = N_("Max. lookups per import"),
      .desc   = N_("Maximum number of uncached titles looked up on "
                   "TheTVDB per XMLTV import (0 = use the cache only)."),
      .off    = offsetof(epggrab_enricher_conf_t, tvdb_max_lookups),
      .intextra = INTEXTRA_RANGE(0, 1000, 1),
      .def.i  = 100,
      .group  = 3,
    },
    {
      .type   = PT_INT,
      .id     = "tvdb_cache_ttl_days",
      .name   = N_("Cache lifetime (days)"),
      .desc   = N_("Number of days the TheTVDB results (including "
                   "the titles not found) are cached."),
      .off    = offsetof(epggrab_enricher_conf_t, tvdb_cache_ttl_days),
      .intextra = INTEXTRA_RANGE(1, 365, 1),
      .def.i  = 30,
      .group  = 3,
    },
    {
      .type   = PT_STR,
      .id     = "tvdb_last_stats",
      .name   = N_("Last run"),
      .desc   = N_("Statistics of the last enrichment run."),
      .off    = offsetof(epggrab_enricher_conf_t, tvdb_last_stats),
      .opts   = PO_RDONLY | PO_NOSAVE,
      .group  = 3,
    },
    {
      .type   = PT_STR,
      .id     = "tmdb_api_key",
      .name   = N_("TMDB API key"),
      .desc   = N_("Optional API key (or API read access token) for The "
                   "Movie Database. When set and the lookups are enabled, "
                   "the poster and fanart missing on TheTVDB (movies, "
                   "specials) are searched there. This product uses the "
                   "TMDB API but is not endorsed or certified by TMDB."),
      .off    = offsetof(epggrab_enricher_conf_t, tmdb_api_key),
      .opts   = PO_PASSWORD,
      .group  = 4,
    },
    {
      .type   = PT_BOOL,
      .id     = "framegrab_enabled",
      .name   = N_("Use a video frame when there is no artwork"),
      .desc   = N_("When a recording finishes without a poster or fanart, "
                   "extract one frame from the recorded video (about 6 "
                   "minutes in) and use it instead. Requires the ffmpeg "
                   "executable."),
      .off    = offsetof(epggrab_enricher_conf_t, framegrab_enabled),
      .def.i  = 1,
      .group  = 5,
    },
    {}
  }
};

/* **************************************************************************
 * Init / done
 * *************************************************************************/

void
epggrab_enricher_init ( void )
{
  htsmsg_t *m;

  tvh_mutex_init(&enricher_mutex, NULL);

  epggrab_enricher_conf.tvdb_max_lookups    = 100;
  epggrab_enricher_conf.tvdb_cache_ttl_days = 30;
  epggrab_enricher_conf.framegrab_enabled   = 1;

  idclass_register(&epggrab_enricher_class);

  if ((m = hts_settings_load("epggrab/enricher")) != NULL) {
    idnode_load(&epggrab_enricher_conf.idnode, m);
    htsmsg_destroy(m);
  }

  /* No enrichment run can be active yet (grabbers start later) */
  enr_state_load();

  enr_genre_selftest();
}

void
epggrab_enricher_done ( void )
{
  epggrab_enricher_conf_t *c = &epggrab_enricher_conf;

  tvh_mutex_lock(&enricher_mutex);
  enr_cache_save();
  htsmsg_destroy(enricher_cache);
  enricher_cache = NULL;
  tvdb_token_clear();
  tvh_mutex_unlock(&enricher_mutex);

  tvh_mutex_lock(&global_lock);
  free(c->tvdb_api_key);
  free(c->tvdb_pin);
  free(c->tvdb_last_stats);
  free(c->tmdb_api_key);
  c->tmdb_api_key    = NULL;
  c->tvdb_api_key    = NULL;
  c->tvdb_pin        = NULL;
  c->tvdb_last_stats = NULL;
  tvh_mutex_unlock(&global_lock);
}
