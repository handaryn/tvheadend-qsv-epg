/*
 *  EPG Grabber - native JSON EPG ingest API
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
 * Payload (api/epggrab/json/ingest):
 *
 * {
 *   "channels": [
 *     {
 *       "uuid": "<tvheadend channel uuid>",
 *       "programmes": [
 *         {
 *           "start": <unix time or ISO8601>,  (required)
 *           "stop": <unix time or ISO8601>,   (required)
 *           "title": { "eng": "..." },        (required, or plain string)
 *           "subtitle": { ... }, "summary": { ... }, "desc": { ... },
 *           "dvb_content": [ 16, ... ],
 *           "category": [ "..." ], "keyword": [ "..." ],
 *           "episode": { "season": 1, "season_count": 5,
 *                        "episode": 2, "episode_count": 10,
 *                        "part": 1, "part_count": 2,
 *                        "onscreen": "S01E02" },
 *           "image": "https://...",
 *           "year": 2025, "first_aired": <unix time or ISO8601>,
 *           "age_rating": 12, "star_rating": 80,
 *           "new": true, "repeat": false,
 *           "serieslink": "...", "episodelink": "..."
 *         }
 *       ]
 *     }
 *   ]
 * }
 *
 * The channels are mapped 1:1 by their UUID. The broadcasts are written
 * using the "json" EPG grabber module (priority/enable configurable in
 * the EPG Grabber Modules tab).
 *
 * Response: { "accepted": N, "rejected": [ { "uuid": ..., "index": ...,
 *             "reason": ... }, ... ] }
 */

#include <ctype.h>

#include "tvheadend.h"
#include "htsmsg.h"
#include "htsmsg_json.h"
#include "channels.h"
#include "epg.h"
#include "epggrab.h"
#include "epggrab/private.h"

#define JSON_MAX_REJECTED 1000

extern gtimer_t epggrab_save_timer;

static epggrab_module_t *json_module;

/* **************************************************************************
 * Helpers
 * *************************************************************************/

static int
json_parse_iso8601 ( const char *s, time_t *t )
{
  struct tm tm;
  int y, mo, d, h = 0, mi = 0, sec = 0, oh, om = 0, off = 0, sign, n;
  const char *p;
  int64_t v;

  while (*s && isspace(*s))
    s++;

  /* plain number in a string */
  for (p = s; *p && isdigit(*p); p++);
  if (p != s && *p == '\0') {
    v = strtoll(s, NULL, 10);
    if (v > 100000000000LL)
      v /= 1000; /* milliseconds */
    *t = (time_t)v;
    return v > 0 ? 0 : -1;
  }

  if (sscanf(s, "%4d-%2d-%2d%n", &y, &mo, &d, &n) != 3)
    return -1;
  s += n;
  if (*s == 'T' || *s == 't' || *s == ' ') {
    s++;
    if (sscanf(s, "%2d:%2d%n", &h, &mi, &n) != 2)
      return -1;
    s += n;
    if (*s == ':') {
      if (sscanf(s + 1, "%2d%n", &sec, &n) != 1)
        return -1;
      s += 1 + n;
    }
    if (*s == '.' || *s == ',') {
      s++;
      while (isdigit(*s))
        s++;
    }
  }
  if (*s == 'Z' || *s == 'z') {
    s++;
  } else if (*s == '+' || *s == '-') {
    sign = *s == '-' ? -1 : 1;
    s++;
    if (sscanf(s, "%2d%n", &oh, &n) != 1)
      return -1;
    s += n;
    if (*s == ':')
      s++;
    if (isdigit(*s)) {
      if (sscanf(s, "%2d%n", &om, &n) != 1)
        return -1;
      s += n;
    }
    off = sign * (oh * 3600 + om * 60);
  }
  if (*s != '\0')
    return -1;
  if (y < 1970 || mo < 1 || mo > 12 || d < 1 || d > 31 ||
      h < 0 || h > 23 || mi < 0 || mi > 59 || sec < 0 || sec > 60)
    return -1;

  memset(&tm, 0, sizeof(tm));
  tm.tm_year = y - 1900;
  tm.tm_mon  = mo - 1;
  tm.tm_mday = d;
  tm.tm_hour = h;
  tm.tm_min  = mi;
  tm.tm_sec  = sec;
  *t = timegm(&tm) - off;
  return 0;
}

/*
 * Unix time (seconds or milliseconds) or ISO8601 string
 * (no timezone = UTC)
 */
static int
json_parse_time ( htsmsg_t *m, const char *name, time_t *t )
{
  htsmsg_field_t *f = htsmsg_field_find(m, name);
  int64_t v;

  if (f == NULL)
    return -1;
  switch (f->hmf_type) {
  case HMF_S64:
    v = f->hmf_s64;
    break;
  case HMF_DBL:
    v = (int64_t)f->hmf_dbl;
    break;
  case HMF_STR:
    return json_parse_iso8601(f->hmf_str, t);
  default:
    return -1;
  }
  if (v > 100000000000LL)
    v /= 1000; /* milliseconds */
  if (v <= 0)
    return -1;
  *t = (time_t)v;
  return 0;
}

static string_list_t *
json_parse_str_list ( htsmsg_t *m, const char *name )
{
  htsmsg_t *l = htsmsg_get_list(m, name);
  htsmsg_field_t *f;
  string_list_t *sl = NULL;
  const char *s;

  if (l == NULL)
    return NULL;
  HTSMSG_FOREACH(f, l)
    if ((s = htsmsg_field_get_str(f)) != NULL && s[0]) {
      if (sl == NULL)
        sl = string_list_create();
      string_list_insert(sl, s);
    }
  return sl;
}

static int
json_set_lang_str
  ( epg_broadcast_t *ebc, htsmsg_t *m, const char *name,
    int (*set)(epg_broadcast_t *, const lang_str_t *, epg_changes_t *),
    epg_changes_t *changes )
{
  lang_str_t *ls = lang_str_deserialize(m, name);
  int save = 0;

  if (ls) {
    if (!lang_str_empty(ls))
      save = set(ebc, ls, changes);
    lang_str_destroy(ls);
  }
  return save;
}

typedef struct json_rejected {
  htsmsg_t *list;
  int       listed;   ///< Entries in the list
  int       total;    ///< Total rejected programmes
} json_rejected_t;

static void
json_reject
  ( json_rejected_t *rej, const char *uuid, int index,
    int programmes, const char *reason )
{
  htsmsg_t *e;

  rej->total += programmes > 0 ? programmes : 1;
  if (rej->listed >= JSON_MAX_REJECTED)
    return;
  rej->listed++;
  e = htsmsg_create_map();
  if (uuid)
    htsmsg_add_str(e, "uuid", uuid);
  htsmsg_add_s32(e, "index", index);
  if (programmes > 0)
    htsmsg_add_s32(e, "count", programmes);
  htsmsg_add_str(e, "reason", reason);
  htsmsg_add_msg(rej->list, NULL, e);
}

/* **************************************************************************
 * Ingest (global_lock is held)
 * *************************************************************************/

static const char *
json_ingest_programme ( channel_t *ch, htsmsg_t *pm, int *_save )
{
  epg_broadcast_t *ebc;
  epg_changes_t changes = 0;
  epg_genre_list_t *egl = NULL;
  epg_episode_num_t epnum;
  string_list_t *sl;
  htsmsg_t *l, *ep;
  htsmsg_field_t *f;
  lang_str_t *title;
  const char *s;
  time_t start, stop, t;
  int64_t v;
  int save = 0;

  if (json_parse_time(pm, "start", &start))
    return "invalid or missing start";
  if (json_parse_time(pm, "stop", &stop))
    return "invalid or missing stop";
  if (stop <= start)
    return "stop is not after start";
  if (stop <= gclk())
    return "programme is in the past";
  if (!ch->ch_enabled)
    return "channel is disabled";
  if (ch->ch_epg_parent)
    return "channel uses the EPG of another channel";
  if (epg_channel_ignore_broadcast(ch, start))
    return "outside the channel EPG limit";

  title = lang_str_deserialize(pm, "title");
  if (title == NULL || lang_str_empty(title)) {
    if (title)
      lang_str_destroy(title);
    return "invalid or missing title";
  }

  ebc = epg_broadcast_find_by_time(ch, json_module, start, stop, 1,
                                   &save, &changes);
  if (ebc == NULL) {
    lang_str_destroy(title);
    return "overlaps a broadcast from a higher priority grabber";
  }

  save |= epg_broadcast_set_title(ebc, title, &changes);
  lang_str_destroy(title);
  save |= json_set_lang_str(ebc, pm, "subtitle",
                            epg_broadcast_set_subtitle, &changes);
  save |= json_set_lang_str(ebc, pm, "summary",
                            epg_broadcast_set_summary, &changes);
  save |= json_set_lang_str(ebc, pm, "desc",
                            epg_broadcast_set_description, &changes);

  /* Genre (EN 300 468 content nibbles) */
  if ((l = htsmsg_get_list(pm, "dvb_content")) != NULL) {
    HTSMSG_FOREACH(f, l)
      if (!htsmsg_field_get_s64(f, &v) && v >= 0 && v <= 0xff) {
        if (egl == NULL)
          egl = calloc(1, sizeof(epg_genre_list_t));
        epg_genre_list_add_by_eit(egl, (uint8_t)v);
      }
    if (egl) {
      save |= epg_broadcast_set_genre(ebc, egl, &changes);
      epg_genre_list_destroy(egl);
    }
  }

  if ((sl = json_parse_str_list(pm, "category")) != NULL) {
    save |= epg_broadcast_set_category(ebc, sl, &changes);
    string_list_destroy(sl);
  }
  if ((sl = json_parse_str_list(pm, "keyword")) != NULL) {
    save |= epg_broadcast_set_keyword(ebc, sl, &changes);
    string_list_destroy(sl);
  }

  /* Episode numbering */
  memset(&epnum, 0, sizeof(epnum));
  if ((ep = htsmsg_get_map(pm, "episode")) != NULL) {
    epnum.s_num = MINMAX(htsmsg_get_s32_or_default(ep, "season", 0), 0, 0xffff);
    epnum.s_cnt = MINMAX(htsmsg_get_s32_or_default(ep, "season_count", 0), 0, 0xffff);
    epnum.e_num = MINMAX(htsmsg_get_s32_or_default(ep, "episode", 0), 0, 0xffff);
    epnum.e_cnt = MINMAX(htsmsg_get_s32_or_default(ep, "episode_count", 0), 0, 0xffff);
    epnum.p_num = MINMAX(htsmsg_get_s32_or_default(ep, "part", 0), 0, 0xffff);
    epnum.p_cnt = MINMAX(htsmsg_get_s32_or_default(ep, "part_count", 0), 0, 0xffff);
    s = htsmsg_get_str(ep, "onscreen");
    epnum.text = s && s[0] ? (char *)s : NULL;
  }
  save |= epg_broadcast_set_epnum(ebc, &epnum, &changes);

  if ((s = htsmsg_get_str(pm, "serieslink")) != NULL && s[0])
    save |= epg_broadcast_set_serieslink_uri(ebc, s, &changes);
  if ((s = htsmsg_get_str(pm, "episodelink")) != NULL && s[0])
    save |= epg_broadcast_set_episodelink_uri(ebc, s, &changes);

  if ((s = htsmsg_get_str(pm, "image")) != NULL && s[0])
    save |= epg_broadcast_set_image(ebc, s, &changes);

  v = htsmsg_get_s32_or_default(pm, "year", 0);
  if (v > 0 && v <= 0xffff)
    save |= epg_broadcast_set_copyright_year(ebc, (uint16_t)v, &changes);
  if (!json_parse_time(pm, "first_aired", &t))
    save |= epg_broadcast_set_first_aired(ebc, t, &changes);
  v = htsmsg_get_s32_or_default(pm, "age_rating", 0);
  if (v > 0 && v <= 0xff)
    save |= epg_broadcast_set_age_rating(ebc, (uint8_t)v, &changes);
  v = htsmsg_get_s32_or_default(pm, "star_rating", 0);
  if (v > 0 && v <= 100)
    save |= epg_broadcast_set_star_rating(ebc, (uint8_t)v, &changes);
  if (htsmsg_get_bool_or_default(pm, "new", 0))
    save |= epg_broadcast_set_is_new(ebc, 1, &changes);
  if (htsmsg_get_bool_or_default(pm, "repeat", 0))
    save |= epg_broadcast_set_is_repeat(ebc, 1, &changes);

  save |= epg_broadcast_change_finish(ebc, changes, 0);

  *_save |= save;
  return NULL;
}

/* **************************************************************************
 * Public interface (called without global_lock)
 * *************************************************************************/

int
epggrab_json_ingest ( htsmsg_t *payload, htsmsg_t **resp )
{
  htsmsg_t *channels, *chm, *progs, *pm;
  htsmsg_field_t *f, *f2;
  json_rejected_t rej;
  channel_t *ch;
  const char *uuid, *reason;
  int accepted = 0, gsave = 0, save, enabled, idx, cnt;
  int64_t tm1, tm2;

  if (payload == NULL ||
      (channels = htsmsg_get_list(payload, "channels")) == NULL)
    return EINVAL;

  tvh_mutex_lock(&global_lock);
  enabled = json_module && json_module->enabled;
  tvh_mutex_unlock(&global_lock);
  if (!enabled) {
    tvhwarn(LS_EPGGRAB, "json: ingest refused (module disabled)");
    return EPERM;
  }

  tm1 = getfastmonoclock();
  memset(&rej, 0, sizeof(rej));
  rej.list = htsmsg_create_list();
  HTSMSG_FOREACH(f, channels) {
    chm   = htsmsg_field_get_map(f);
    uuid  = chm ? htsmsg_get_str(chm, "uuid") : NULL;
    progs = chm ? htsmsg_get_list(chm, "programmes") : NULL;
    if (uuid == NULL || progs == NULL) {
      json_reject(&rej, uuid, -1, 0,
                  "invalid channel entry (uuid and programmes required)");
      continue;
    }

    tvh_mutex_lock(&global_lock);
    ch = channel_find_by_uuid(uuid);
    tvh_mutex_unlock(&global_lock);
    if (ch == NULL) {
      cnt = 0;
      HTSMSG_FOREACH(f2, progs)
        cnt++;
      json_reject(&rej, uuid, -1, cnt, "channel not found");
      continue;
    }

    idx = 0;
    HTSMSG_FOREACH(f2, progs) {
      pm = htsmsg_field_get_map(f2);
      save = 0;
      tvh_mutex_lock(&global_lock);
      /* re-lookup, the channel might be removed meanwhile */
      if ((ch = channel_find_by_uuid(uuid)) == NULL)
        reason = "channel not found";
      else if (pm == NULL)
        reason = "invalid programme entry";
      else
        reason = json_ingest_programme(ch, pm, &save);
      if (save)
        epg_updated();
      tvh_mutex_unlock(&global_lock);
      if (reason)
        json_reject(&rej, uuid, idx, 0, reason);
      else
        accepted++;
      gsave |= save;
      idx++;
    }
  }
  tm2 = getfastmonoclock();

  tvhinfo(LS_EPGGRAB, "json: ingest accepted %d, rejected %d programmes "
                      "(%"PRId64" ms)", accepted, rej.total,
                      mono2ms(tm2 - tm1));

  if (gsave && epggrab_conf.epgdb_saveafterimport) {
    tvh_mutex_lock(&global_lock);
    gtimer_disarm(&epggrab_save_timer);
    gtimer_arm_rel(&epggrab_save_timer, epg_save_callback, NULL, 60 * 2);
    tvh_mutex_unlock(&global_lock);
  }

  *resp = htsmsg_create_map();
  htsmsg_add_s32(*resp, "accepted", accepted);
  htsmsg_add_msg(*resp, "rejected", rej.list);
  htsmsg_add_s32(*resp, "rejected_total", rej.total);
  return 0;
}

/* **************************************************************************
 * Init / done
 * *************************************************************************/

void
json_init ( void )
{
  epggrab_module_ext_t *skel = calloc(1, sizeof(*skel));

  /* Push-only module: no socket/thread, the data come through the API */
  skel->sock = -1;
  json_module = epggrab_module_create((epggrab_module_t *)skel,
                                      &epggrab_mod_class, "json",
                                      LS_EPGGRAB, "json",
                                      "JSON EPG ingest API", 3);
  json_module->type    = EPGGRAB_EXT;
  json_module->enabled = 1;
  json_module->active  = 1;
}

void
json_done ( void )
{
  /* the module is freed with the other modules in epggrab_done() */
  json_module = NULL;
}
