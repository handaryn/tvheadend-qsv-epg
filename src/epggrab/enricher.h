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

#ifndef __EPGGRAB_ENRICHER_H__
#define __EPGGRAB_ENRICHER_H__

#include "idnode.h"
#include "htsmsg.h"

/*
 * Configuration (singleton, saved to epggrab/enricher)
 *
 * All fields are protected by global_lock.
 */
typedef struct epggrab_enricher_conf {
  idnode_t  idnode;
  int       dvb_genre_enabled;   ///< Map XMLTV categories to DVB genres
  int       sxxexx_enabled;      ///< Scrape S04E13 & co. into xmltv_ns
  int       tvdb_enabled;        ///< TheTVDB v4 lookups
  char     *tvdb_api_key;
  char     *tvdb_pin;
  int       tvdb_max_lookups;    ///< Max. remote lookups per XMLTV import
  int       tvdb_cache_ttl_days;
  char     *tvdb_last_stats;     ///< Read-only, statistics of the last run
  char     *tmdb_api_key;        ///< Optional, TMDB artwork fallback
  int       framegrab_enabled;   ///< Recordings: artwork from the video
} epggrab_enricher_conf_t;

extern epggrab_enricher_conf_t epggrab_enricher_conf;
extern const idclass_t         epggrab_enricher_class;

void epggrab_enricher_init ( void );
void epggrab_enricher_done ( void );

/*
 * Enrich a parsed XMLTV <tv> element in place (before it is imported).
 *
 * Must be called WITHOUT global_lock held - it may perform blocking
 * network I/O (TheTVDB and TMDB lookups).
 */
void epggrab_enricher_run ( const char *modid, htsmsg_t *tv );

/*
 * Get the widescreen artwork URL from the XMLTV <programme> tags:
 * <image type="backdrop">URL</image>
 */
const char *epggrab_enricher_get_backdrop ( htsmsg_t *tags );

#endif /* __EPGGRAB_ENRICHER_H__ */
