/*
 *  Digital Video Recorder - commercial detection (comskip)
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

#ifndef DVR_COMSKIP_H
#define DVR_COMSKIP_H

#include "htsmsg.h"
#include "dvr.h"

void dvr_comskip_init(void);
void dvr_comskip_done(void);

/* A recording has finished / its files are going to be removed */
void dvr_comskip_enqueue(dvr_entry_t *de);
void dvr_comskip_cancel(dvr_entry_t *de);

/* The current state; full = including the configuration and comskip.ini */
htsmsg_t *dvr_comskip_state(int full);

/* Return zero or -1 and the message for the user */
int dvr_comskip_save(htsmsg_t *args, char *err, size_t errlen,
                     char *backup, size_t backuplen);
int dvr_comskip_run(const char *uuid, char *err, size_t errlen);

#endif /* DVR_COMSKIP_H */
