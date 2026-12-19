/*
 *  API - commercial detection (comskip)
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
 * Problems the user can act on are reported as
 * { "success": 0, "error": "text" }, because the webui API handler has no way
 * to attach a message to a HTTP error status.
 */

#include "tvheadend.h"
#include "access.h"
#include "api.h"
#include "htsmsg_json.h"
#include "dvr/dvr_comskip.h"

static int
api_comskip_error ( htsmsg_t **resp, const char *err )
{
  *resp = htsmsg_create_map();
  htsmsg_add_bool(*resp, "success", 0);
  htsmsg_add_str(*resp, "error", err);
  return 0;
}

/*
 * The "data" argument (JSON) or the ordinary arguments,
 * the result must be destroyed
 */
static htsmsg_t *
api_comskip_args ( htsmsg_t *args )
{
  const char *s = htsmsg_get_str(args, "data");
  return s ? htsmsg_json_deserialize(s) : htsmsg_copy(args);
}

/*
 * status=1: only the state of the worker (for polling)
 */
static int
api_comskip_load
  ( access_t *perm, void *opaque, const char *op, htsmsg_t *args, htsmsg_t **resp )
{
  *resp = dvr_comskip_state(!htsmsg_get_bool_or_default(args, "status", 0));
  htsmsg_add_bool(*resp, "success", 1);
  return 0;
}

static int
api_comskip_save
  ( access_t *perm, void *opaque, const char *op, htsmsg_t *args, htsmsg_t **resp )
{
  char err[PATH_MAX + 256], backup[PATH_MAX];
  htsmsg_t *conf = api_comskip_args(args);
  int r;

  if (conf == NULL)
    return EINVAL;
  r = dvr_comskip_save(conf, err, sizeof(err), backup, sizeof(backup));
  htsmsg_destroy(conf);
  if (r)
    return api_comskip_error(resp, err);
  *resp = dvr_comskip_state(1);
  htsmsg_add_bool(*resp, "success", 1);
  if (backup[0])
    htsmsg_add_str(*resp, "backup", backup);
  return 0;
}

static int
api_comskip_run
  ( access_t *perm, void *opaque, const char *op, htsmsg_t *args, htsmsg_t **resp )
{
  char err[PATH_MAX + 256];
  htsmsg_t *m = api_comskip_args(args);
  const char *uuid;
  int r;

  if (m == NULL)
    return EINVAL;
  if ((uuid = htsmsg_get_str(m, "uuid")) == NULL) {
    htsmsg_destroy(m);
    return EINVAL;
  }
  r = dvr_comskip_run(uuid, err, sizeof(err));
  htsmsg_destroy(m);
  if (r)
    return api_comskip_error(resp, err);
  *resp = dvr_comskip_state(0);
  htsmsg_add_bool(*resp, "success", 1);
  return 0;
}

void api_comskip_init ( void )
{
  static api_hook_t ah[] = {
    { "comskip/load", ACCESS_ADMIN, api_comskip_load, NULL },
    { "comskip/save", ACCESS_ADMIN, api_comskip_save, NULL },
    { "comskip/run",  ACCESS_ADMIN, api_comskip_run,  NULL },
    { NULL },
  };

  api_register_all(ah);
}
