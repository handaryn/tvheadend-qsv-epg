/*
 *  Digital Video Recorder - artwork from the recorded video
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
 * When a recording finishes without a poster or a fanart, one frame is
 * extracted from the recorded file using ffmpeg and assigned to the empty
 * artwork fields of the DVR entry.
 *
 * Everything is done in one background thread (so only one ffmpeg process
 * runs at a time, with a lower priority). ffmpeg is executed directly (no
 * shell) and returns the JPEG through a pipe, it never writes any file.
 *
 * Lock order: global_lock -> framegrab_mutex. No lock is held while
 * ffmpeg is running.
 */

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/stat.h>

#include "tvheadend.h"
#include "settings.h"
#include "dvr.h"
#include "spawn.h"
#include "string_list.h"
#include "epggrab/enricher.h"

#define FRAMEGRAB_FILE      "epggrab/rec_frames/%s.jpg"
#define FRAMEGRAB_TIMEOUT   120                /* seconds, per attempt */
#define FRAMEGRAB_MAX_SIZE  (4 * 1024 * 1024)
#define FRAMEGRAB_MIN_SIZE  6000               /* smaller = (almost) blank */
/* scale=960:-2 with square pixels (SD broadcasts are anamorphic) */
#define FRAMEGRAB_FILTER    "thumbnail=45," \
                            "scale=960:trunc(960/dar/2)*2,setsar=1," \
                            "format=yuvj420p"

/* Positions to try (seconds) */
static const char * const framegrab_seek[] = { "360", "30" };

static tvh_mutex_t    framegrab_mutex = TVH_THREAD_MUTEX_INITIALIZER;
static tvh_cond_t     framegrab_cond;
static pthread_t      framegrab_tid;
static int            framegrab_running;
static string_list_t *framegrab_queue;         /* DVR entry UUIDs */

/*
 *
 */
static int
framegrab_needed ( const dvr_entry_t *de )
{
  return epggrab_enricher_conf.framegrab_enabled &&
         de->de_sched_state == DVR_COMPLETED &&
         !htsmsg_is_empty(de->de_files) &&
         (strempty(dvr_entry_get_image(de)) ||
          strempty(dvr_entry_get_fanart_image(de)));
}

/*
 * Find ffmpeg in PATH (find_exec() does not accept symlinks)
 */
static int
framegrab_find_ffmpeg ( char *out, size_t outlen )
{
  const char *env = getenv("PATH");
  char *path, *dir, *save = NULL;
  struct stat st;
  int r = -1;

  path = strdup(env ?: "/usr/local/bin:/usr/bin:/bin");
  for (dir = strtok_r(path, ":", &save); dir; dir = strtok_r(NULL, ":", &save)) {
    if (dir[0] != '/')
      continue;
    snprintf(out, outlen, "%s/ffmpeg", dir);
    if (stat(out, &st) == 0 && S_ISREG(st.st_mode) && access(out, X_OK) == 0) {
      r = 0;
      break;
    }
  }
  free(path);
  return r;
}

/*
 * The biggest file (there might be more of them after signal problems)
 */
static const char *
framegrab_select_file ( htsmsg_t *files )
{
  htsmsg_field_t *f;
  htsmsg_t *m;
  const char *s, *best = NULL;
  struct stat st;
  off_t size = 0;

  HTSMSG_FOREACH(f, files) {
    if ((m = htsmsg_field_get_map(f)) == NULL ||
        (s = htsmsg_get_str(m, "filename")) == NULL || s[0] != '/')
      continue;
    if (stat(s, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > size) {
      size = st.st_size;
      best = s;
    }
  }
  return best;
}

/*
 * Read the whole ffmpeg output
 */
static int
framegrab_read ( int fd, uint8_t *buf, size_t buflen, size_t *len )
{
  struct pollfd pfd = { .fd = fd, .events = POLLIN };
  int64_t deadline = mclk() + sec2mono(FRAMEGRAB_TIMEOUT);
  ssize_t r;

  *len = 0;
  while (atomic_get(&framegrab_running)) {
    if (mclk() > deadline)
      return -ETIMEDOUT;
    r = poll(&pfd, 1, 250);
    if (r < 0 && !ERRNO_AGAIN(errno))
      return -errno;
    if (r <= 0)
      continue;
    if (*len >= buflen)
      return -EFBIG;
    r = read(fd, buf + *len, buflen - *len);
    if (r == 0)
      return 0;
    if (r > 0)
      *len += r;
    else if (!ERRNO_AGAIN(errno))
      return -errno;
  }
  return -EINTR;
}

/*
 * Run ffmpeg, returns the size of the JPEG image or a negative error
 */
static ssize_t
framegrab_ffmpeg ( const char *ffmpeg, const char *filename,
                   const char *seek, uint8_t *buf, size_t buflen )
{
  char input[PATH_MAX + 8];
  /*
   * The "file:" prefix and the protocol whitelist make sure that neither
   * the file name nor the contents can refer to anything else.
   */
  const char *argv[] = {
    ffmpeg, "-nostdin", "-hide_banner", "-loglevel", "fatal",
    "-threads", "1", "-protocol_whitelist", "file", "-ss", seek, "-i", input,
    "-map", "0:v:0", "-an", "-sn", "-dn", "-frames:v", "1",
    "-vf", FRAMEGRAB_FILTER, "-c:v", "mjpeg", "-q:v", "3",
    "-f", "image2pipe", "pipe:1", NULL
  };
  size_t len;
  pid_t pid = -1;
  int fd = -1, r;

  if (snprintf(input, sizeof(input), "file:%s", filename) >= sizeof(input))
    return -ENAMETOOLONG;
  if (spawn_and_give_stdout(ffmpeg, (char **)argv, NULL, &fd, &pid,
                            tvhtrace_enabled()))
    return -ECHILD;
  setpriority(PRIO_PROCESS, pid, 15);

  r = framegrab_read(fd, buf, buflen, &len);
  close(fd);
  if (r) {
    spawn_kill(pid, SIGKILL, 5);
    return r;
  }
  /* a complete JPEG? */
  if (len < 4 || buf[0] != 0xff || buf[1] != 0xd8 ||
      buf[len - 2] != 0xff || buf[len - 1] != 0xd9)
    return -ENODATA;
  return len;
}

/*
 *
 */
static int
framegrab_save ( const char *path, const uint8_t *buf, size_t len )
{
  char tmp[PATH_MAX + 8];
  int fd, r;

  if (hts_settings_makedirs(path))
    return -1;
  snprintf(tmp, sizeof(tmp), "%s.tmp", path);
  if ((fd = tvh_open(tmp, O_CREAT | O_TRUNC | O_WRONLY, 0600)) < 0)
    return -1;
  r = tvh_write(fd, buf, len);
  if (close(fd))
    r = -1;
  if (r == 0)
    r = rename(tmp, path);
  if (r)
    unlink(tmp);
  return r ? -1 : 0;
}

/*
 * Create the (escaped) file:// URL
 */
static char *
framegrab_url ( const char *path )
{
  char *url, *p, *real = realpath(path, NULL);
  const char *s;

  if (real == NULL)
    return NULL;
  p = url = malloc(strlen(real) * 3 + 8);
  p += sprintf(p, "file://");
  for (s = real; *s; s++)
    if (isalnum((unsigned char)*s) || strchr("/-_.~", *s))
      *p++ = *s;
    else
      p += sprintf(p, "%%%02X", (unsigned char)*s);
  *p = '\0';
  free(real);
  return url;
}

/*
 * Process one DVR entry
 */
static void
framegrab_process ( const char *uuid )
{
  char ffmpeg[PATH_MAX], path[PATH_MAX];
  const char *filename;
  htsmsg_t *files = NULL;
  dvr_entry_t *de;
  uint8_t *buf = NULL;
  char *url = NULL;
  ssize_t len = -ENODATA;
  int i, used = 0;

  tvh_mutex_lock(&global_lock);
  de = dvr_entry_find_by_uuid(uuid);
  if (de && framegrab_needed(de))
    files = htsmsg_copy(de->de_files);
  tvh_mutex_unlock(&global_lock);
  if (files == NULL)
    return;

  if ((filename = framegrab_select_file(files)) == NULL) {
    tvhdebug(LS_DVR, "frame grab: no file for %s", uuid);
    goto out;
  }
  if (framegrab_find_ffmpeg(ffmpeg, sizeof(ffmpeg))) {
    tvhwarn(LS_DVR, "frame grab: ffmpeg not found in PATH");
    goto out;
  }
  if (hts_settings_buildpath(path, sizeof(path), FRAMEGRAB_FILE, uuid))
    goto out;

  buf = malloc(FRAMEGRAB_MAX_SIZE);
  for (i = 0; i < ARRAY_SIZE(framegrab_seek); i++) {
    len = framegrab_ffmpeg(ffmpeg, filename, framegrab_seek[i],
                           buf, FRAMEGRAB_MAX_SIZE);
    if (!atomic_get(&framegrab_running))
      goto out;
    tvhdebug(LS_DVR, "frame grab: \"%s\" at %ss: %zd",
             filename, framegrab_seek[i], len);
    if (len >= FRAMEGRAB_MIN_SIZE)
      break;
  }
  if (len < FRAMEGRAB_MIN_SIZE) {
    tvhinfo(LS_DVR, "frame grab: no usable frame in \"%s\"", filename);
    goto out;
  }
  if (framegrab_save(path, buf, len) || (url = framegrab_url(path)) == NULL) {
    tvherror(LS_DVR, "frame grab: unable to save \"%s\"", path);
    goto out;
  }

  /* The entry might be changed or removed in the meantime */
  tvh_mutex_lock(&global_lock);
  de = dvr_entry_find_by_uuid(uuid);
  if (de && framegrab_needed(de)) {
    if (strempty(dvr_entry_get_image(de))) {
      tvh_str_set(&de->de_image, url);
      used = 1;
    }
    if (strempty(dvr_entry_get_fanart_image(de))) {
      tvh_str_set(&de->de_fanart_image, url);
      used = 1;
    }
    tvhinfo(LS_DVR, "frame grab: artwork for \"%s\" created from \"%s\"",
            lang_str_get(de->de_title, NULL), filename);
    dvr_entry_changed(de);
  }
  tvh_mutex_unlock(&global_lock);
  if (!used)
    hts_settings_remove(FRAMEGRAB_FILE, uuid);

out:
  free(url);
  free(buf);
  htsmsg_destroy(files);
}

/*
 *
 */
static void *
framegrab_thread ( void *aux )
{
  char *uuid;

  tvh_mutex_lock(&framegrab_mutex);
  while (atomic_get(&framegrab_running)) {
    if ((uuid = string_list_remove_first(framegrab_queue)) == NULL) {
      tvh_cond_wait(&framegrab_cond, &framegrab_mutex);
      continue;
    }
    tvh_mutex_unlock(&framegrab_mutex);
    framegrab_process(uuid);
    free(uuid);
    tvh_mutex_lock(&framegrab_mutex);
  }
  tvh_mutex_unlock(&framegrab_mutex);
  return NULL;
}

/*
 * Called when a recording is finished
 */
void
dvr_framegrab_enqueue ( dvr_entry_t *de )
{
  char ubuf[UUID_HEX_SIZE];

  lock_assert(&global_lock);

  if (!atomic_get(&framegrab_running) || !framegrab_needed(de))
    return;
  tvh_mutex_lock(&framegrab_mutex);
  string_list_insert(framegrab_queue, idnode_uuid_as_str(&de->de_id, ubuf));
  tvh_cond_signal(&framegrab_cond, 0);
  tvh_mutex_unlock(&framegrab_mutex);
}

/*
 * Called when a DVR entry is deleted
 */
void
dvr_framegrab_remove ( dvr_entry_t *de )
{
  char ubuf[UUID_HEX_SIZE];

  hts_settings_remove(FRAMEGRAB_FILE, idnode_uuid_as_str(&de->de_id, ubuf));
}

/*
 *
 */
void
dvr_framegrab_init ( void )
{
  tvh_cond_init(&framegrab_cond, 1);
  framegrab_queue = string_list_create();
  atomic_set(&framegrab_running, 1);
  tvh_thread_create(&framegrab_tid, NULL, framegrab_thread, NULL, "framegrab");
}

/*
 * Must be called without global_lock
 */
void
dvr_framegrab_done ( void )
{
  tvh_mutex_lock(&framegrab_mutex);
  atomic_set(&framegrab_running, 0);
  tvh_cond_signal(&framegrab_cond, 0);
  tvh_mutex_unlock(&framegrab_mutex);
  pthread_join(framegrab_tid, NULL);
  string_list_destroy(framegrab_queue);
  framegrab_queue = NULL;
  tvh_cond_destroy(&framegrab_cond);
}
