/*
 *  EPG Grabber - module functions
 *  Copyright (C) 2012 Adam Sutton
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

#include <signal.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>

#include "tvheadend.h"
#include "settings.h"
#include "htsmsg.h"
#include "htsmsg_xml.h"
#include "service.h"
#include "channels.h"
#include "spawn.h"
#include "file.h"
#include "epg.h"
#include "epggrab.h"
#include "epggrab/private.h"

extern gtimer_t epggrab_save_timer;

/* **************************************************************************
 * Module Access
 * *************************************************************************/

epggrab_module_t* epggrab_module_find_by_id ( const char *id )
{
  epggrab_module_t *m;
  LIST_FOREACH(m, &epggrab_modules, link)
    if (!strcmp(m->id, id))
      return m;
  return NULL;
}

const char *
epggrab_module_type(epggrab_module_t *mod)
{
  switch (mod->type) {
  case EPGGRAB_OTA: return N_("Over-the-air");
  case EPGGRAB_INT: return N_("Internal");
  case EPGGRAB_EXT: return N_("External");
  default:          return N_("Unknown");
  }
}

const char *
epggrab_module_get_status(epggrab_module_t *mod)
{
  if (mod->enabled)
    return "epggrabmodEnabled";
  return "epggrabmodNone";
}

/*
 * Class
 */

static void epggrab_mod_class_title
  (idnode_t *self, const char *lang, char *dst, size_t dstsize)
{
  epggrab_module_t *mod = (epggrab_module_t *)self;
  const char *s1 = tvh_gettext_lang(lang, epggrab_module_type(mod));
  const char *s2 = tvh_str_default(mod->name, mod->id);
  snprintf(dst, dstsize, "%s: %s", s1, s2);
}

static void
epggrab_mod_class_changed(idnode_t *self)
{
  epggrab_module_t *mod = (epggrab_module_t *)self;
  epggrab_activate_module(mod, mod->enabled);
  if (mod->match_changed) {
    mod->match_changed = 0;
    epggrab_channel_module_rematch(mod);
  }
  idnode_changed(&epggrab_conf.idnode);
}

static void
epggrab_mod_class_match_notify(void *o, const char *lang)
{
  ((epggrab_module_t *)o)->match_changed = 1;
}

const void *
epggrab_mod_class_match_tags_get(void *o)
{
  epggrab_module_t *mod = (epggrab_module_t *)o;
  return mod->match_tags ? htsmsg_copy(mod->match_tags) : htsmsg_create_list();
}

int
epggrab_mod_class_match_tags_set(void *o, const void *v)
{
  epggrab_module_t *mod = (epggrab_module_t *)o;
  htsmsg_t *l = NULL;
  htsmsg_field_t *f;
  const char *s;

  if (v) {
    HTSMSG_FOREACH(f, (htsmsg_t *)v)
      if ((s = htsmsg_field_get_str(f)) != NULL && s[0]) {
        if (l == NULL)
          l = htsmsg_create_list();
        htsmsg_add_str(l, NULL, s);
      }
  }
  if (l == NULL && mod->match_tags == NULL)
    return 0;
  if (l && mod->match_tags && !htsmsg_cmp(l, mod->match_tags)) {
    htsmsg_destroy(l);
    return 0;
  }
  htsmsg_destroy(mod->match_tags);
  mod->match_tags = l;
  return 1;
}

char *
epggrab_mod_class_match_tags_rend(void *o, const char *lang)
{
  epggrab_module_t *mod = (epggrab_module_t *)o;
  htsmsg_t *l;
  htsmsg_field_t *f;
  channel_tag_t *ct;
  const char *s;
  char *r;

  if (mod->match_tags == NULL)
    return strdup("");
  l = htsmsg_create_list();
  HTSMSG_FOREACH(f, mod->match_tags)
    if ((s = htsmsg_field_get_str(f)) != NULL &&
        (ct = channel_tag_find_by_uuid(s)) != NULL)
      htsmsg_add_str(l, NULL, ct->ct_name ?: "");
  r = htsmsg_list_2_csv(l, ',', 1);
  htsmsg_destroy(l);
  return r ?: strdup("");
}

htsmsg_t *
epggrab_mod_class_match_name_mode_list(void *o, const char *lang)
{
  static const struct strtab tab[] = {
    { N_("Exact"),      EPGGRAB_MATCH_NAME_EXACT },
    { N_("Normalized"), EPGGRAB_MATCH_NAME_NORMALIZED },
    { N_("Fuzzy"),      EPGGRAB_MATCH_NAME_FUZZY },
  };
  return strtab2htsmsg(tab, 1, lang);
}

static const void *epggrab_mod_class_type_get(void *o)
{
  static const char *s;
  s = epggrab_module_type((epggrab_module_t *)o);
  return &s;
}

static int epggrab_mod_class_type_set(void *o, const void *v)
{
  return 0;
}

static htsmsg_t *
epggrab_module_ota_scrapper_config_list ( void *o, const char *lang )
{
  htsmsg_t *m = htsmsg_create_list();
  htsmsg_t *e = htsmsg_create_map();
  htsmsg_add_str(e, "key", "");
  htsmsg_add_str(e, "val", tvh_gettext_lang(lang, N_("Use default configuration")));
  htsmsg_add_msg(m, NULL, e);
  htsmsg_t *config;
  /* We load all the config so we can get the names of ones that are
   * valid. This is a bit of overhead but we are rarely called since
   * this is for the configuration GUI drop-down.
   */
  if((config = hts_settings_load_r(1, "epggrab/eit/scrape")) != NULL) {
    htsmsg_field_t *f;
    HTSMSG_FOREACH(f, config) {
      e = htsmsg_create_map();
      htsmsg_add_str(e, "key", htsmsg_field_name(f));
      htsmsg_add_str(e, "val", htsmsg_field_name(f));
      htsmsg_add_msg(m, NULL, e);
    }
    htsmsg_destroy(config);
  }
  return m;
}



CLASS_DOC(epggrabber_modules)
PROP_DOC(epggrabber_priority)

const idclass_t epggrab_mod_class = {
  .ic_class      = "epggrab_mod",
  .ic_caption    = N_("Channels / EPG - EPG Grabber Modules"),
  .ic_doc        = tvh_doc_epggrabber_modules_class,
  .ic_event      = "epggrab_mod",
  .ic_perm_def   = ACCESS_ADMIN,
  .ic_get_title  = epggrab_mod_class_title,
  .ic_changed    = epggrab_mod_class_changed,
  .ic_groups     = (const property_group_t[]) {
     {
        .name   = N_("Grabber Settings"),
        .number = 1,
     },
     {
        .name   = N_("Channel Matching"),
        .number = 3,
     },
     {
        .name   = N_("Post-processing"),
        .number = 4,
     },
     {}
  },
  .ic_properties = (const property_t[]){
    {
      .type   = PT_STR,
      .id     = "name",
      .name   = N_("Name"),
      .desc   = N_("The EPG grabber name."),
      .off    = offsetof(epggrab_module_t, name),
      .opts   = PO_RDONLY,
      .group  = 1,
    },
    {
      .type   = PT_STR,
      .id     = "type",
      .name   = N_("Type"),
      .desc   = N_("The EPG grabber type."),
      .get    = epggrab_mod_class_type_get,
      .set    = epggrab_mod_class_type_set,
      .opts   = PO_RDONLY | PO_LOCALE,
      .group  = 1,
    },
    {
      .type   = PT_BOOL,
      .id     = "enabled",
      .name   = N_("Enabled"),
      .desc   = N_("Enable/disable the grabber."),
      .off    = offsetof(epggrab_module_t, enabled),
      .group  = 1,
    },
    {
      .type   = PT_INT,
      .id     = "priority",
      .name   = N_("Priority"),
      .desc   = N_("Grabber priority. This option lets you pick which "
                   "EPG grabber's data get used first. Priority is "
                   "given to the grabber with the highest value set here. "
                   "See Help for more info."),
      .doc    = prop_doc_epggrabber_priority,
      .off    = offsetof(epggrab_module_t, priority),
      .opts   = PO_EXPERT,
      .group  = 1
    },
    {
      .type   = PT_STR,
      .islist = 1,
      .id     = "match_tags",
      .name   = N_("Match only tagged channels"),
      .desc   = N_("If set, the automatic EPG channel matching considers "
                   "only channels carrying at least one of the selected "
                   "channel tags. Manual mappings are not affected."),
      .get    = epggrab_mod_class_match_tags_get,
      .set    = epggrab_mod_class_match_tags_set,
      .list   = channel_tag_class_get_list,
      .rend   = epggrab_mod_class_match_tags_rend,
      .notify = epggrab_mod_class_match_notify,
      .opts   = PO_ADVANCED,
      .group  = 3
    },
    {
      .type   = PT_BOOL,
      .id     = "match_keys_epgid",
      .name   = N_("Match by EPG ID"),
      .desc   = N_("Use the EPG ID to match the EPG data to channels."),
      .off    = offsetof(epggrab_module_t, match_keys_epgid),
      .def.i  = 1,
      .notify = epggrab_mod_class_match_notify,
      .opts   = PO_ADVANCED,
      .group  = 3
    },
    {
      .type   = PT_BOOL,
      .id     = "match_keys_number",
      .name   = N_("Match by channel number"),
      .desc   = N_("Use the channel number to match the EPG data to channels."),
      .off    = offsetof(epggrab_module_t, match_keys_number),
      .def.i  = 1,
      .notify = epggrab_mod_class_match_notify,
      .opts   = PO_ADVANCED,
      .group  = 3
    },
    {
      .type   = PT_BOOL,
      .id     = "match_keys_name",
      .name   = N_("Match by channel name"),
      .desc   = N_("Use the channel name to match the EPG data to channels."),
      .off    = offsetof(epggrab_module_t, match_keys_name),
      .def.i  = 1,
      .notify = epggrab_mod_class_match_notify,
      .opts   = PO_ADVANCED,
      .group  = 3
    },
    {
      .type   = PT_BOOL,
      .id     = "match_require_all",
      .name   = N_("Require all match keys"),
      .desc   = N_("A channel is matched only when all enabled keys "
                   "(EPG ID, number, name) match. Otherwise any enabled "
                   "key is sufficient (tried in this order)."),
      .off    = offsetof(epggrab_module_t, match_require_all),
      .notify = epggrab_mod_class_match_notify,
      .opts   = PO_ADVANCED,
      .group  = 3
    },
    {
      .type   = PT_INT,
      .id     = "match_name_mode",
      .name   = N_("Name match mode"),
      .desc   = N_("Exact: case-insensitive name comparison. "
                   "Normalized: ignore quality and country decorations "
                   "(HD, SD, FHD, UHD, 4K, 50FPS, \"UK:\" ...), leading "
                   "zeros and sport/sports; time-shift markers like +1 "
                   "are never ignored. "
                   "Fuzzy: normalized names scored by common words."),
      .off    = offsetof(epggrab_module_t, match_name_mode),
      .list   = epggrab_mod_class_match_name_mode_list,
      .notify = epggrab_mod_class_match_notify,
      .opts   = PO_ADVANCED,
      .group  = 3
    },
    {
      .type   = PT_BOOL,
      .id     = "match_variants",
      .name   = N_("Map to all channel variants"),
      .desc   = N_("Allow one EPG channel to be mapped automatically to "
                   "multiple channels sharing the same (normalized) name, "
                   "e.g. HD, HD 50FPS and UHD versions."),
      .off    = offsetof(epggrab_module_t, match_variants),
      .def.i  = 1,
      .notify = epggrab_mod_class_match_notify,
      .opts   = PO_ADVANCED,
      .group  = 3
    },
    {}
  }
};

#define EPGGRAB_MOD_POSTPROC_PROPERTIES \
    { \
      .type   = PT_STR, \
      .id     = "postproc_cmd", \
      .name   = N_("Post-processing command"), \
      .desc   = N_("Command used to filter the grabbed XMLTV data. " \
                   "The data are passed on standard input and the " \
                   "modified UTF-8 XMLTV document must be written to " \
                   "standard output. If empty, the global command " \
                   "from the EPG grabber configuration is used."), \
      .off    = offsetof(epggrab_module_t, postproc_cmd), \
      .opts   = PO_EXPERT, \
      .group  = 4 \
    }, \
    { \
      .type   = PT_INT, \
      .id     = "postproc_timeout", \
      .name   = N_("Post-processing timeout (seconds)"), \
      .desc   = N_("Maximum time the post-processing command may run."), \
      .off    = offsetof(epggrab_module_t, postproc_timeout), \
      .def.i  = 60, \
      .opts   = PO_EXPERT, \
      .group  = 4 \
    }, \
    { \
      .type   = PT_BOOL, \
      .id     = "postproc_abort_on_fail", \
      .name   = N_("Drop data on post-processing failure"), \
      .desc   = N_("If the post-processing command fails or times out, " \
                   "drop the grabbed data. Otherwise the original " \
                   "(unmodified) data are used."), \
      .off    = offsetof(epggrab_module_t, postproc_abort_on_fail), \
      .opts   = PO_EXPERT, \
      .group  = 4 \
    }

const idclass_t epggrab_mod_int_class = {
  .ic_super      = &epggrab_mod_class,
  .ic_class      = "epggrab_mod_int",
  .ic_caption    = N_("Internal EPG grabber"),
  .ic_properties = (const property_t[]){
    {
      .type   = PT_STR,
      .id     = "path",
      .name   = N_("Path"),
      .desc   = N_("Path to the grabber executable."),
      .off    = offsetof(epggrab_module_int_t, path),
      .opts   = PO_RDONLY | PO_NOSAVE,
      .group  = 1
    },
    {
      .type   = PT_STR,
      .id     = "args",
      .name   = N_("Extra arguments"),
      .desc   = N_("Additional arguments to pass to the grabber."),
      .off    = offsetof(epggrab_module_int_t, args),
      .opts   = PO_ADVANCED,
      .group  = 1
    },
    EPGGRAB_MOD_POSTPROC_PROPERTIES,
    {}
  }
};

const idclass_t epggrab_mod_ext_class = {
  .ic_super      = &epggrab_mod_class,
  .ic_class      = "epggrab_mod_ext",
  .ic_caption    = N_("External EPG grabber"),
  .ic_properties = (const property_t[]){
    {
      .type   = PT_STR,
      .id     = "path",
      .name   = N_("Path"),
      .desc   = N_("Path to the socket Tvheadend will read data from."),
      .off    = offsetof(epggrab_module_ext_t, path),
      .opts   = PO_RDONLY | PO_NOSAVE,
      .group  = 1
    },
    EPGGRAB_MOD_POSTPROC_PROPERTIES,
    {}
  }
};

const idclass_t epggrab_mod_ota_class = {
  .ic_super      = &epggrab_mod_class,
  .ic_class      = "epggrab_mod_ota",
  .ic_caption    = N_("EPG - Over-the-air EPG Grabber"),
  .ic_properties = (const property_t[]){
    {}
  }
};

const idclass_t epggrab_mod_ota_scraper_class = {
  .ic_super      = &epggrab_mod_ota_class,
  .ic_class      = "epggrab_mod_ota_scraper",
  .ic_caption    = N_("Over-the-air EPG grabber with scraping"),
  .ic_groups     = (const property_group_t[]) {
    {
      .name      = N_("EPG behaviour"),
      .number    = 1,
    },
    {
      .name      = N_("Scrape behaviour"),
      .number    = 2,
    },
    {
      .name      = N_("Channel Matching"),
      .number    = 3,
    },
    {}
  },
  .ic_properties = (const property_t[]){
    {
      /* The "eit" grabber is used by a number of countries so
       * we can't ship a config file named "eit" since regex use
       * in the UK won't be the same as in Italy.
       *
       * So, this option allows the user to specify the configuration
       * file to use from the ones that we do ship without them having
       * to mess around in the filesystem copying files.
       *
       * For example they can simply specify "uk" to use its
       * configuration file.
       */
      .type   = PT_STR,
      .id     = "scrape_config",
      .name   = N_("Scraper configuration to use"),
      .desc   = N_("Configuration containing regular expressions to use for "
                   "scraping additional information from the broadcast guide."
                   "This option does not access or retrieve details from the "
                   "Internet."
                   "This can be left blank to use the default or "
                   "set to one of the Tvheadend configurations from the "
                   "epggrab/eit/scrape directory such as "
                   "\"uk\" (without the quotes)."
                  ),
      .off    = offsetof(epggrab_module_ota_scraper_t, scrape_config),
      .list   = epggrab_module_ota_scrapper_config_list,
      .group  = 2,
    },
    {
      .type   = PT_BOOL,
      .id     = "scrape_episode",
      .name   = N_("Scrape Episode"),
      .desc   = N_("Enable/disable scraping episode details using the grabber."),
      .off    = offsetof(epggrab_module_ota_scraper_t, scrape_episode),
      .group  = 2,
    },
    {
      .type   = PT_BOOL,
      .id     = "scrape_title",
      .name   = N_("Scrape Title"),
      .desc   = N_("Enable/disable scraping title from the programme title and description. "
                   "Some broadcasters can split the title over the separate title, "
                   "and summary fields. This allows scraping of common split title formats "
                   "from within the broadcast title and summary field if supported by the "
                   "configuration file."
                   ),
      .off    = offsetof(epggrab_module_ota_scraper_t, scrape_title),
      .group  = 2,
    },
    {
      .type   = PT_BOOL,
      .id     = "scrape_subtitle",
      .name   = N_("Scrape Subtitle"),
      .desc   = N_("Enable/disable scraping subtitle from the programme description. "
                   "Some broadcasters do not send separate title, subtitle, description, "
                   "and summary fields. This allows scraping of common subtitle formats "
                   "from within the broadcast summary field if supported by the "
                   "configuration file."
                   ),
      .off    = offsetof(epggrab_module_ota_scraper_t, scrape_subtitle),
      .group  = 2,
    },
    {
      .type   = PT_BOOL,
      .id     = "scrape_summary",
      .name   = N_("Scrape Summary"),
      .desc   = N_("Enable/disable scraping summary from the programme description. "
                   "Some broadcasters do not send separate title, subtitle, description, "
                   "and summary fields. This allows scraping of a modified summary "
                   "from within the broadcast summary field if supported by the "
                   "configuration file."
                   ),
      .off    = offsetof(epggrab_module_ota_scraper_t, scrape_summary),
      .group  = 2,
    },
    {}
  }
};

/* **************************************************************************
 * Generic module routines
 * *************************************************************************/

epggrab_module_t *epggrab_module_create
  ( epggrab_module_t *skel, const idclass_t *cls,
    const char *id, int subsys, const char *saveid,
    const char *name, int priority )
{
  assert(skel);

  /* Setup */
  skel->id       = strdup(id);
  skel->subsys   = subsys;
  skel->saveid   = strdup(saveid ?: id);
  skel->name     = strdup(name);
  skel->priority = priority;
  skel->match_keys_epgid  = 1;
  skel->match_keys_number = 1;
  skel->match_keys_name   = 1;
  skel->match_variants    = 1;
  skel->postproc_timeout  = 60;
  RB_INIT(&skel->channels);
  TAILQ_INIT(&skel->data_queue);

  /* Insert */
  assert(!epggrab_module_find_by_id(id));
  LIST_INSERT_HEAD(&epggrab_modules, skel, link);
  tvhinfo(LS_EPGGRAB, "module %s created", id);

  idnode_insert(&skel->idnode, NULL, cls, 0);

  return skel;
}

/*
 * Run the parse
 */
void epggrab_module_parse( void *m, htsmsg_t *data )
{
  epggrab_module_parse_stats(m, data, NULL);
}

void epggrab_module_parse_stats
  ( void *m, htsmsg_t *data, epggrab_stats_t *out )
{
  int64_t tm1, tm2;
  int save = 0;
  epggrab_stats_t stats;
  epggrab_module_int_t *mod = m;

  /* Parse */
  memset(&stats, 0, sizeof(stats));
  tm1 = getfastmonoclock();
  save |= mod->parse(mod, data, &stats);
  tm2 = getfastmonoclock();
  htsmsg_destroy(data);

  /* Debug stats */
  tvhinfo(mod->subsys, "%s: parse took %"PRId64" seconds", mod->id, mono2sec(tm2 - tm1));
  tvhinfo(mod->subsys, "%s:  channels   tot=%5d new=%5d mod=%5d",
          mod->id, stats.channels.total, stats.channels.created,
          stats.channels.modified);
  tvhinfo(mod->subsys, "%s:  brands     tot=%5d new=%5d mod=%5d",
          mod->id, stats.brands.total, stats.brands.created,
          stats.brands.modified);
  tvhinfo(mod->subsys, "%s:  seasons    tot=%5d new=%5d mod=%5d",
          mod->id, stats.seasons.total, stats.seasons.created,
          stats.seasons.modified);
  tvhinfo(mod->subsys, "%s:  episodes   tot=%5d new=%5d mod=%5d",
          mod->id, stats.episodes.total, stats.episodes.created,
          stats.episodes.modified);
  tvhinfo(mod->subsys, "%s:  broadcasts tot=%5d new=%5d mod=%5d",
          mod->id, stats.broadcasts.total, stats.broadcasts.created,
          stats.broadcasts.modified);
  if (out)
    *out = stats;

  /* Now we've parsed, do we need to save? */
  if (save && epggrab_conf.epgdb_saveafterimport) {
    tvhinfo(mod->subsys, "%s: scheduling save epg timer", mod->id);
    tvh_mutex_lock(&global_lock);
    /* Disarm any existing timer first (from a periodic save). */
    gtimer_disarm(&epggrab_save_timer);
    /* Reschedule for a few minutes away so if the user is
     * refreshing from multiple xmltv sources we will give time for
     * them to all complete before persisting, rather than persisting
     * immediately after a parse.
     *
     * If periodic saving is enabled then the callback will then
     * rearm the timer for x hours after the previous save.
     */
    gtimer_arm_rel(&epggrab_save_timer, epg_save_callback, NULL,
                   60 * 2);
    tvh_mutex_unlock(&global_lock);
  }
}

/*
 * Destroy a module created at runtime (global_lock must be held)
 *
 * The EPG broadcasts originating from this module are detached (their
 * grabber reference is cleared), so they can be overridden by any other
 * grabber later.
 */
void epggrab_module_destroy ( epggrab_module_t *mod, int delconf )
{
  channel_t *ch;
  epg_broadcast_t *ebc;

  lock_assert(&global_lock);

  CHANNEL_FOREACH(ch)
    RB_FOREACH(ebc, &ch->ch_epg_schedule, sched_link)
      if (ebc->grabber == mod)
        ebc->grabber = NULL;

  idnode_unlink(&mod->idnode);
  LIST_REMOVE(mod, link);
  if (mod->done)
    mod->done(mod);
  epggrab_channel_flush(mod, delconf);
  tvhinfo(LS_EPGGRAB, "module %s destroyed", mod->id);
  free((void *)mod->id);
  free((void *)mod->saveid);
  free((void *)mod->name);
  htsmsg_destroy(mod->match_tags);
  free(mod->postproc_cmd);
  free(mod);
}

/* **************************************************************************
 * Module channel routines
 * *************************************************************************/

void epggrab_module_channels_load ( const char *modid )
{
  epggrab_module_t *mod = NULL;
  htsmsg_t *m, *e;
  htsmsg_field_t *f;
  const char *id;
  if (!modid) return;
  if ((m = hts_settings_load_r(1, "epggrab/%s/channels", modid))) {
    HTSMSG_FOREACH(f, m) {
      if ((e = htsmsg_get_map_by_field(f))) {
        id = htsmsg_get_str(e, "modid") ?: modid;
        if (mod == NULL || strcmp(mod->id, id))
          mod = epggrab_module_find_by_id(id);
        if (mod)
          epggrab_channel_create(mod, e, htsmsg_field_name(f));
      }
    }
    htsmsg_destroy(m);
  }
}

/* **************************************************************************
 * Internal module routines
 * *************************************************************************/

static void
epggrab_module_int_done( void *m )
{
  epggrab_module_int_t *mod = m;
  mod->active = 0;
  free((char *)mod->path);
  mod->path = NULL;
  free((char *)mod->args);
  mod->args = NULL;
}

epggrab_module_int_t *epggrab_module_int_create
  ( epggrab_module_int_t *skel, const idclass_t *cls,
    const char *id, int subsys, const char *saveid,
    const char *name, int priority,
    const char *path,
    char* (*grab) (void*m),
    int (*parse) (void *m, htsmsg_t *data, epggrab_stats_t *sta),
    htsmsg_t* (*trans) (void *mod, char *data) )
{
  /* Allocate data */
  if (!skel) skel = calloc(1, sizeof(epggrab_module_int_t));

  /* Pass through */
  epggrab_module_create((epggrab_module_t*)skel,
                        cls ?: &epggrab_mod_int_class,
                        id, subsys, saveid, name, priority);

  /* Int data */
  skel->type     = EPGGRAB_INT;
  skel->path     = strdup(path);
  skel->args     = NULL;
  skel->grab     = grab  ?: epggrab_module_grab_spawn;
  skel->trans    = trans ?: epggrab_module_trans_xml;
  skel->parse    = parse;
  skel->done     = epggrab_module_int_done;

  return skel;
}

char *epggrab_module_grab_spawn ( void *m )
{
  int        rd = -1, outlen;
  char       *outbuf;
  epggrab_module_int_t *mod = m;
  char      **argv = NULL;
  char       *path;

  /* Debug */
  tvhinfo(mod->subsys, "%s: grab %s", mod->id, mod->path);

  /* Extra arguments */
  if (mod->args && mod->args[0]) {
    path = alloca(strlen(mod->path) + strlen(mod->args) + 2);
    strcpy(path, mod->path);
    strcat(path, " ");
    strcat(path, mod->args);
  } else {
    path = (char *)mod->path;
  }

  /* Arguments */
  if (spawn_parse_args(&argv, 64, path, NULL)) {
    tvherror(mod->subsys, "%s: unable to parse arguments", mod->id);
    return NULL;
  }

  /* Grab */
  outlen = spawn_and_give_stdout(argv[0], argv, NULL, &rd, NULL, 1);

  spawn_free_args(argv);

  if (outlen < 0)
    goto error;

  outlen = file_readall(rd, &outbuf);
  if (outlen < 1)
    goto error;

  close(rd);

  return outbuf;

error:
  if (rd >= 0)
    close(rd);
  tvherror(mod->subsys, "%s: no output detected", mod->id);
  return NULL;
}



/*
 * XMLTV post-processing
 *
 * Run the configured command as a filter: the grabbed data are written
 * to its standard input and the modified document is read back from its
 * standard output. The ownership of 'data' is always taken over.
 *
 * Returns the buffer to parse (the filtered one, or the original one when
 * no command is configured or the command failed without abort) or NULL
 * when the data should be dropped.
 *
 * Note: called from the grabber threads without global_lock held.
 */
static char *
epggrab_module_postproc ( epggrab_module_t *mod, char *data )
{
  char *cmd = NULL, **argv = NULL, *outbuf = NULL, *n;
  char *envp[2], envbuf[128], errtxt[128];
  const char *reason = NULL;
  size_t inlen, inoff = 0, outlen = 0, outsize = 0;
  int timeout = 0, abort_on_fail = 0, wd = -1, rd = -1, res, nfds, i;
  th_pipe_t outpipe = { .rd = -1, .wr = -1 };
  struct pollfd pfd[2];
  pid_t pid = -1;
  int64_t deadline;
  ssize_t len;

  /* Snapshot the configuration (can be modified from the UI) */
  tvh_mutex_lock(&global_lock);
  if (mod->postproc_cmd && mod->postproc_cmd[0]) {
    cmd = strdup(mod->postproc_cmd);
    timeout = mod->postproc_timeout;
    abort_on_fail = mod->postproc_abort_on_fail;
  } else if (epggrab_conf.postproc_cmd && epggrab_conf.postproc_cmd[0]) {
    cmd = strdup(epggrab_conf.postproc_cmd);
    timeout = epggrab_conf.postproc_timeout;
    abort_on_fail = epggrab_conf.postproc_abort_on_fail;
  }
  tvh_mutex_unlock(&global_lock);

  if (cmd == NULL)
    return data;
  timeout = MINMAX(timeout, 1, 24 * 3600);
  inlen = strlen(data);
  errtxt[0] = '\0';

  tvhinfo(mod->subsys, "%s: post-processing %zu bytes using '%s'",
          mod->id, inlen, cmd);

  if (spawn_parse_args(&argv, 64, cmd, NULL)) {
    reason = "unable to parse arguments";
    goto fail;
  }
  if (tvh_pipe(0, &outpipe)) {
    reason = "unable to create pipe";
    goto fail;
  }
  snprintf(envbuf, sizeof(envbuf), "TVH_EPGGRAB_MODULE=%s", mod->id);
  envp[0] = envbuf;
  envp[1] = NULL;
  if (spawn_with_passthrough(argv[0], argv, envp, outpipe.wr, &wd, &pid, 1)) {
    reason = "unable to execute command";
    goto fail;
  }
  close(outpipe.wr);
  outpipe.wr = -1;
  rd = outpipe.rd;
  outpipe.rd = -1;
  fcntl(rd, F_SETFL, fcntl(rd, F_GETFL) | O_NONBLOCK);
  fcntl(wd, F_SETFL, fcntl(wd, F_GETFL) | O_NONBLOCK);
  if (inlen == 0) {
    close(wd);
    wd = -1;
  }

  /* Feed stdin / collect stdout */
  deadline = mclk() + sec2mono(timeout);
  while (rd >= 0) {
    if (!atomic_get(&epggrab_running)) {
      reason = "cancelled";
      goto fail;
    }
    if (mclk() >= deadline) {
      reason = "timeout";
      goto fail;
    }
    nfds = 0;
    pfd[nfds].fd = rd;
    pfd[nfds].events = POLLIN;
    pfd[nfds++].revents = 0;
    if (wd >= 0) {
      pfd[nfds].fd = wd;
      pfd[nfds].events = POLLOUT;
      pfd[nfds++].revents = 0;
    }
    res = poll(pfd, nfds, 500);
    if (res < 0) {
      if (ERRNO_AGAIN(errno))
        continue;
      reason = "poll failed";
      goto fail;
    }
    if (res == 0)
      continue;
    if (nfds > 1 && pfd[1].revents) {
      if (pfd[1].revents & POLLOUT) {
        len = write(wd, data + inoff, MIN(inlen - inoff, 65536));
        if (len > 0)
          inoff += len;
        else if (len < 0 && !ERRNO_AGAIN(errno))
          inoff = inlen; /* stdin closed by the command (EPIPE) */
      } else {
        inoff = inlen;   /* POLLERR / POLLHUP */
      }
      if (inoff >= inlen) {
        close(wd);
        wd = -1;
      }
    }
    if (pfd[0].revents) {
      if (outsize - outlen < 65536 + 1) {
        outsize = outsize ? outsize * 2 : inlen + 65536 + 1;
        if ((n = realloc(outbuf, outsize)) == NULL) {
          reason = "out of memory";
          goto fail;
        }
        outbuf = n;
      }
      len = read(rd, outbuf + outlen, outsize - outlen - 1);
      if (len > 0) {
        outlen += len;
        /* a local grabber might provide more data */
        if (outlen > MAX(inlen, (size_t)EPGGRAB_XMLTV_MAX_SIZE)) {
          reason = "output too large";
          goto fail;
        }
      } else if (len == 0) {
        close(rd);
        rd = -1;
      } else if (!ERRNO_AGAIN(errno)) {
        reason = "read failed";
        goto fail;
      }
    }
  }
  if (wd >= 0) {
    close(wd);
    wd = -1;
  }

  /* Exit status */
  while ((res = spawn_reap(pid, errtxt, sizeof(errtxt))) == -EAGAIN) {
    if (mclk() >= deadline) {
      reason = "timeout";
      goto fail;
    }
    tvh_safe_usleep(20000);
  }
  pid = -1;
  if (res == -ECHILD)
    res = 0; /* reaped elsewhere, status unknown */
  if (res) {
    reason = errtxt[0] ? errtxt : "command failed";
    goto fail;
  }
  if (outlen == 0) {
    reason = "no output";
    goto fail;
  }
  outbuf[outlen] = '\0';
  utf8_validate_inplace(outbuf);

  tvhinfo(mod->subsys, "%s: post-processing done (%zu -> %zu bytes)",
          mod->id, inlen, outlen);
  spawn_free_args(argv);
  free(cmd);
  free(data);
  return outbuf;

fail:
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
  if (rd >= 0)
    close(rd);
  if (outpipe.rd >= 0)
    close(outpipe.rd);
  if (outpipe.wr >= 0)
    close(outpipe.wr);
  if (argv)
    spawn_free_args(argv);
  free(outbuf);
  if (abort_on_fail) {
    tvherror(mod->subsys, "%s: post-processing '%s' failed (%s), "
                          "dropping data", mod->id, cmd, reason);
    free(cmd);
    free(data);
    return NULL;
  }
  tvhwarn(mod->subsys, "%s: post-processing '%s' failed (%s), "
                       "using original data", mod->id, cmd, reason);
  free(cmd);
  return data;
}

htsmsg_t *epggrab_module_trans_xml ( void *m,  char *c )
{
  htsmsg_t *ret;
  char     errbuf[100];
  epggrab_module_t *mod = m;

  if (!c) return NULL;

  /* Optional XMLTV post-processing filter */
  if ((c = epggrab_module_postproc(mod, c)) == NULL)
    return NULL;

  /* Extract */
  ret = htsmsg_xml_deserialize(c, errbuf, sizeof(errbuf));
  if (!ret)
    tvherror(mod->subsys, "%s: htsmsg_xml_deserialize error %s", mod->id, errbuf);
  return ret;
}

/* **************************************************************************
 * External module routines
 * *************************************************************************/

/*
 * Socket handler
 */
static void _epggrab_socket_handler ( epggrab_module_ext_t *mod, int s )
{
  size_t outlen;
  char *outbuf;
  time_t tm1, tm2;
  htsmsg_t *data = NULL;

  /* Grab/Translate */
  time(&tm1);
  outlen = file_readall(s, &outbuf);
  if (outlen) data = mod->trans(mod, outbuf);
  time(&tm2);

  /* Process */
  if ( data ) {
    tvhinfo(mod->subsys, "%s: grab took %"PRItime_t" seconds", mod->id, tm2 - tm1);
    epggrab_module_parse(mod, data);

  /* Failed */
  } else {
    tvherror(mod->subsys, "%s: failed to read data", mod->id);
  }
}


/*
 * External (socket) grab thread
 */
static void *_epggrab_socket_thread ( void *p )
{
  int s, s1;
  epggrab_module_ext_t *mod = (epggrab_module_ext_t*)p;
  tvhinfo(mod->subsys, "%s: external socket enabled", mod->id);

  while (mod->enabled && (s1 = atomic_get(&mod->sock)) >= 0) {
    tvhdebug(mod->subsys, "%s: waiting for connection", mod->id);
    s = accept(s1, NULL, NULL);
    if (s < 0) continue;
    tvhdebug(mod->subsys, "%s: got connection %d", mod->id, s);
    _epggrab_socket_handler(mod, s);
    close(s);
  }
  tvhdebug(mod->subsys, "%s: terminated", mod->id);
  return NULL;
}

/*
 * Shutdown socket module
 */
static void
epggrab_module_done_socket( void *m )
{
  epggrab_module_ext_t *mod = (epggrab_module_ext_t*)m;
  int sock;

  assert(mod->type == EPGGRAB_EXT);
  mod->active = 0;
  sock = atomic_exchange(&mod->sock, -1);
  shutdown(sock, SHUT_RDWR);
  close(sock);
  if (mod->tid) {
    tvh_thread_kill(mod->tid, SIGQUIT);
    pthread_join(mod->tid, NULL);
  }
  mod->tid = 0;
  if (mod->path)
    unlink(mod->path);
  epggrab_module_int_done(mod);
}

/*
 * Activate socket module
 */
static int
epggrab_module_activate_socket ( void *m, int a )
{
  pthread_attr_t tattr;
  struct sockaddr_un addr;
  epggrab_module_ext_t *mod = (epggrab_module_ext_t*)m;
  const char *path;
  assert(mod->type == EPGGRAB_EXT);
  int sock;

  /* Ignore */
  if (mod->active == a) return 0;

  /* Disable */
  if (!a) {
    path = strdup(mod->path);
    epggrab_module_done_socket(m);
    mod->path = path;
  /* Enable */
  } else {
    unlink(mod->path); // just in case!
    hts_settings_makedirs(mod->path);

    sock = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(sock >= 0);

    memset(&addr, 0, sizeof(struct sockaddr_un));
    addr.sun_family = AF_UNIX;
    strlcpy(addr.sun_path, mod->path, sizeof(addr.sun_path));
    if (bind(sock, (struct sockaddr*)&addr,
             sizeof(struct sockaddr_un)) != 0) {
      tvherror(mod->subsys, "%s: failed to bind socket: %s", mod->id, strerror(errno));
      close(sock);
      return 0;
    }

    if (listen(sock, 5) != 0) {
      tvherror(mod->subsys, "%s: failed to listen on socket: %s", mod->id, strerror(errno));
      close(sock);
      return 0;
    }

    tvhdebug(mod->subsys, "%s: starting socket thread", mod->id);
    pthread_attr_init(&tattr);
    mod->active = 1;
    atomic_set(&mod->sock, sock);
    tvh_thread_create(&mod->tid, &tattr, _epggrab_socket_thread, mod, "epggrabso");
  }
  return 1;
}

/*
 * Create a module
 */
epggrab_module_ext_t *epggrab_module_ext_create
  ( epggrab_module_ext_t *skel, const idclass_t *cls,
    const char *id, int subsys, const char *saveid,
    const char *name, int priority, const char *sockid,
    int (*parse) (void *m, htsmsg_t *data, epggrab_stats_t *sta),
    htsmsg_t* (*trans) (void *mod, char *data) )
{
  char path[512];

  /* Allocate data */
  if (!skel) skel = calloc(1, sizeof(epggrab_module_ext_t));
  atomic_set(&skel->sock, -1);

  /* Pass through */
  hts_settings_buildpath(path, sizeof(path), "epggrab/%s.sock", sockid);
  epggrab_module_int_create((epggrab_module_int_t*)skel,
                            cls ?: &epggrab_mod_ext_class,
                            id, subsys, saveid, name, priority, path,
                            NULL, parse, trans);

  /* Local */
  skel->type     = EPGGRAB_EXT;
  skel->activate = epggrab_module_activate_socket;
  skel->done     = epggrab_module_done_socket;

  return skel;
}

/* **************************************************************************
 * OTA module functions
 * *************************************************************************/

epggrab_module_ota_t *epggrab_module_ota_create
  ( epggrab_module_ota_t *skel,
    const char *id, int subsys, const char *saveid,
    const char *name, int priority, const idclass_t *idclass,
    const epggrab_ota_module_ops_t *ops )
{
  if (!skel) skel = calloc(1, sizeof(epggrab_module_ota_t));

  /* Pass through */
  epggrab_module_create((epggrab_module_t*)skel,
                        idclass ?: &epggrab_mod_ota_class,
                        id, subsys, saveid, name, priority);

  /* Setup */
  skel->type         = EPGGRAB_OTA;
  skel->activate     = ops->activate;
  skel->start        = ops->start;
  skel->stop         = ops->stop;
  skel->handlers     = ops->handlers;
  skel->done         = ops->done;
  skel->tune         = ops->tune;
  skel->process_data = ops->process_data;
  skel->opaque       = ops->opaque;

  return skel;
}
