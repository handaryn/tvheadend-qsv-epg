/*
 *  API - epggrab related calls
 *
 *  Copyright (C) 2013 Adam Sutton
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
#include "access.h"
#include "api.h"
#include "htsmsg_json.h"
#include "epggrab.h"
#include "epggrab/enricher.h"

static void
api_epggrab_channel_grid
  ( access_t *perm, idnode_set_t *ins, api_idnode_grid_conf_t *conf, htsmsg_t *args )
{
  epggrab_channel_t *ec;

  TAILQ_FOREACH(ec, &epggrab_channel_entries, all_link)
    idnode_set_add(ins, (idnode_t*)ec, &conf->filter, perm->aa_lang_ui);
}

static int
api_epggrab_module_list
  ( access_t *perm, void *opaque, const char *op, htsmsg_t *args, htsmsg_t **resp )
{
  htsmsg_t *l = htsmsg_create_list(), *m;
  epggrab_module_t *mod;
  char buf[384];
  tvh_mutex_lock(&global_lock);
  LIST_FOREACH(mod, &epggrab_modules, link) {
    m = htsmsg_create_map();
    htsmsg_add_uuid(m, "uuid", &mod->idnode.in_uuid);
    htsmsg_add_str(m, "status", epggrab_module_get_status(mod));
    htsmsg_add_str(m, "title", idnode_get_title(&mod->idnode, perm->aa_lang_ui, buf, sizeof(buf)));
    htsmsg_add_msg(l, NULL, m);
  }
  tvh_mutex_unlock(&global_lock);
  *resp = htsmsg_create_map();
  htsmsg_add_msg(*resp, "entries", l);
  return 0;
}

static int
api_epggrab_ota_trigger
  ( access_t *perm, void *opaque, const char *op, htsmsg_t *args, htsmsg_t **resp )
{
  int32_t s32;
  if (htsmsg_get_s32(args, "trigger", &s32))
    return EINVAL;
  if (s32 > 0) {
    tvh_mutex_lock(&global_lock);
    epggrab_ota_trigger(s32);
    tvh_mutex_unlock(&global_lock);
  }
  return 0;
}

static int
api_epggrab_rerun_internal
  ( access_t *perm, void *opaque, const char *op, htsmsg_t *args, htsmsg_t **resp )
{
  int32_t s32;
  if (htsmsg_get_s32(args, "rerun", &s32))
    return EINVAL;
  if (s32 > 0) {
    tvh_mutex_lock(&global_lock);
    epggrab_rerun_internal();
    tvh_mutex_unlock(&global_lock);
  }
  return 0;
}

/*
 * XMLTV sources
 */
static void
api_epggrab_source_grid
  ( access_t *perm, idnode_set_t *ins, api_idnode_grid_conf_t *conf, htsmsg_t *args )
{
  epggrab_xmltv_source_grid(ins, &conf->filter, perm->aa_lang_ui);
}

static int
api_epggrab_source_create
  ( access_t *perm, void *opaque, const char *op, htsmsg_t *args, htsmsg_t **resp )
{
  htsmsg_t *conf;
  idnode_t *in;

  if (!(conf = htsmsg_get_map(args, "conf")))
    return EINVAL;

  tvh_mutex_lock(&global_lock);
  in = epggrab_xmltv_source_create(conf);
  if (in)
    api_idnode_create(resp, in);
  tvh_mutex_unlock(&global_lock);

  return in ? 0 : EINVAL;
}

static int
api_epggrab_source_run
  ( access_t *perm, void *opaque, const char *op, htsmsg_t *args, htsmsg_t **resp )
{
  htsmsg_field_t *f;
  htsmsg_t *uuids;
  const char *uuid;
  int r = 0;

  if (!(f = htsmsg_field_find(args, "uuid")))
    return EINVAL;
  if ((uuids = htsmsg_field_get_list(f))) {
    HTSMSG_FOREACH(f, uuids) {
      if (!(uuid = htsmsg_field_get_str(f))) continue;
      tvh_mutex_lock(&global_lock);
      epggrab_xmltv_source_run(uuid);
      tvh_mutex_unlock(&global_lock);
    }
  } else if ((uuid = htsmsg_field_get_str(f))) {
    tvh_mutex_lock(&global_lock);
    r = epggrab_xmltv_source_run(uuid);
    tvh_mutex_unlock(&global_lock);
  } else {
    return EINVAL;
  }
  return r;
}

/*
 * JSON EPG ingest
 *
 * The payload is passed in the 'data' argument (form field or the raw
 * request body with Content-Type: application/json).
 */
static int
api_epggrab_json_ingest
  ( access_t *perm, void *opaque, const char *op, htsmsg_t *args, htsmsg_t **resp )
{
  htsmsg_t *payload;
  const char *s;
  int r;

  if ((s = htsmsg_get_str(args, "data")) == NULL)
    return EINVAL;
  if ((payload = htsmsg_json_deserialize(s)) == NULL)
    return EINVAL;
  r = epggrab_json_ingest(payload, resp);
  htsmsg_destroy(payload);
  return r;
}

void api_epggrab_init ( void )
{
  static api_hook_t ah[] = {
    { "epggrab/channel/list", ACCESS_ANONYMOUS, api_idnode_load_by_class, (void*)&epggrab_channel_class },
    { "epggrab/channel/class", ACCESS_ADMIN, api_idnode_class, (void*)&epggrab_channel_class },
    { "epggrab/channel/grid", ACCESS_ADMIN, api_idnode_grid, api_epggrab_channel_grid },

    { "epggrab/module/list",  ACCESS_ADMIN, api_epggrab_module_list, NULL },
    { "epggrab/config/load",  ACCESS_ADMIN, api_idnode_load_simple, &epggrab_conf.idnode },
    { "epggrab/config/save",  ACCESS_ADMIN, api_idnode_save_simple, &epggrab_conf.idnode },
    { "epggrab/ota/trigger",  ACCESS_ADMIN, api_epggrab_ota_trigger, NULL },
    { "epggrab/internal/rerun",  ACCESS_ADMIN, api_epggrab_rerun_internal, NULL },

    { "epggrab/enricher/load", ACCESS_ADMIN, api_idnode_load_simple, &epggrab_enricher_conf.idnode },
    { "epggrab/enricher/save", ACCESS_ADMIN, api_idnode_save_simple, &epggrab_enricher_conf.idnode },

    { "epggrab/source/class", ACCESS_ADMIN, api_idnode_class, (void*)&epggrab_xmltv_source_class },
    { "epggrab/source/grid",  ACCESS_ADMIN, api_idnode_grid, api_epggrab_source_grid },
    { "epggrab/source/create", ACCESS_ADMIN, api_epggrab_source_create, NULL },
    { "epggrab/source/run",   ACCESS_ADMIN, api_epggrab_source_run, NULL },

    { "epggrab/json/ingest",  ACCESS_ADMIN, api_epggrab_json_ingest, NULL },
    { NULL },
  };

  api_register_all(ah);
}
