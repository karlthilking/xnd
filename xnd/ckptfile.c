/* ckptfile.c */
#include "xnd/xnd.h"
#include "xnd/ckptfile.h"
#include "xnd/pid/pid.h"
#include "xnd/util/io.h"
#include "xnd/util/path.h"
#include "xnd/util/compress.h"

#include <mach/mach.h>
#include <stdlib.h>
#include <stdio.h>
#include <unistd.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <dirent.h>
#include <time.h>
#include <limits.h>
#include <sys/stat.h>

extern mach_port_t task_self_trap (void);
extern mach_port_t host_self_trap (void);

void
xnd_ckptdir_name (char base[__atleast (XND_CKPT_BASEDIR_MAX)],
                  char sub[__atleast (XND_CKPT_SUBDIR_MAX)],
                  xnd_id_t id, uint64_t epoch)
{
  snprintf (base, XND_CKPT_BASEDIR_MAX, XND_CKPT_BASEDIR_FMT, id);
  snprintf (sub, XND_CKPT_SUBDIR_MAX, XND_CKPT_SUBDIR_FMT, epoch);
}

int
xnd_ckptdir_create (xnd_id_t id, uint64_t epoch)
{
  int fd;
  char base[XND_CKPT_BASEDIR_MAX], sub[XND_CKPT_SUBDIR_MAX];

  xnd_ckptdir_name (base, sub, id, epoch);
  if (mkdir (base, 0755) < 0 && errno != EEXIST)
    {
      xnd_error ("mkdir %s: %s\n", base, strerror (errno));
      return -1;
    }

  if ((fd = open (base, O_RDONLY | O_DIRECTORY)) < 0)
    {
      xnd_error ("open %s: %s\n", base, strerror (errno));
      return -1;
    }

  if (mkdirat (fd, sub, 0755) < 0)
    {
      xnd_error ("mkdirat %s, %s: %s\n", base, sub, strerror (errno));
      close (fd);
      return -1;
    }

  close (fd);
  return 0;
}

int
xnd_ckptdir_open (xnd_id_t id, uint64_t epoch)
{
  int rc, fd;
  char ckpt_dir[XND_CKPT_DIR_MAX];
  char base[XND_CKPT_BASEDIR_MAX], sub[XND_CKPT_SUBDIR_MAX];

  xnd_ckptdir_name (base, sub, id, epoch);
  rc = xnd_path_join (ckpt_dir, sizeof ckpt_dir, base, sub);
  xnd_assert (rc == 0);

  if ((fd = open (ckpt_dir, O_DIRECTORY | O_RDONLY)) < 0)
    xnd_error ("open %s: %s\n", ckpt_dir, strerror (errno));

  return fd;
}

int
xnd_ckptdir_unlink (xnd_id_t id, uint64_t epoch)
{
  int rc, dir_fd;
  DIR *dirp;
  struct dirent *d;
  char base[XND_CKPT_BASEDIR_MAX];
  char sub[XND_CKPT_SUBDIR_MAX];
  char ckpt_dir[XND_CKPT_DIR_MAX];

  xnd_ckptdir_name (base, sub, id, epoch);
  rc = xnd_path_join (ckpt_dir, sizeof ckpt_dir, base, sub);
  xnd_assert (rc == 0);

  /* Open inner checkpoint directory: xnd-<id>.d/ep-<epoch>.d */
  if ((dirp = opendir (ckpt_dir)) == NULL)
    {
      xnd_error ("opendir %s: %s\n", ckpt_dir, strerror (errno));
      return -1;
    }
  if ((dir_fd = dirfd (dirp)) < 0)
    {
      xnd_perror ("dirfd");
      return -1;
    }

  /* Unlink all files within the innermost checkpoint directory. */
  while ((d = readdir (dirp)) != NULL)
    {
      if (strcmp (d->d_name, ".") == 0 || strcmp (d->d_name, "..") == 0)
        continue;
      /* Should be a checkpoint file or the xnd manifest file. */
      if (unlinkat (dir_fd, d->d_name, 0) < 0)
        {
          xnd_error ("unlinkat error: %s, %s\n", ckpt_dir, d->d_name);
          closedir (dirp);
          return -1;
        }
    }

  closedir (dirp);

  /* Open top level checkpoint directory: xnd-<id>.d */
  if ((dir_fd = open (base, O_DIRECTORY | O_RDONLY)) < 0)
    {
      xnd_error ("open %s: %s\n", base, strerror (errno));
      return -1;
    }

  /* Unlink innermost checkpoint directory from top level directory. */
  if (unlinkat (dir_fd, sub, AT_REMOVEDIR) < 0)
    {
      xnd_error ("unlinkat %s, %s: %s\n", base, sub, strerror (errno));
      close (dir_fd);
      return -1;
    }

  close (dir_fd);
  return 0;
}

/* Verify that the given directory has a valid checkpoint manifest file
   and that the directory's contents agree with the manifest. */
int
xnd_ckptdir_read_manifest (const char *dir, struct xnd_manifest *mf)
{
  int fd, dir_fd;
  struct stat st;
  struct xnd_manifest mf_buf;

  if ((dir_fd = open (dir, O_DIRECTORY | O_RDONLY)) < 0)
    return -1;

  if ((fd = openat (dir_fd, XND_MF_NAME, O_RDONLY)) < 0)
    {
      /* No manifest file in the given directory. */
      close (dir_fd);
      return -1;
    }
  if (fstat (fd, &st) < 0)
    {
      close (fd);
      close (dir_fd);
      return -1;
    }

  /* Check that the first XND_MF_MAGIC_LEN bytes of the manifest
     file match XND_MF_MAGIC. */
  if (st.st_size != sizeof mf_buf
      || readall (fd, &mf_buf, sizeof mf_buf) != sizeof mf_buf
      || memcmp (mf_buf.magic, XND_MF_MAGIC, XND_MF_MAGIC_LEN) != 0)
    {
      close (fd);
      close (dir_fd);
      return -1;
    }

  close (fd);
  if (mf_buf.entry_count == 0 || mf_buf.entry_count > XND_MF_ENTRY_MAX)
    {
      /* Manifest file is corrupt if entry_count is greater than
         XND_MF_ENTRY_MAX. */
      close (dir_fd);
      return -1;
    }

  /* Check that each checkpoint entry recorded in the manifest file
     exists in the checkpoint directory. */
  for (uint32_t i = 0; i < mf_buf.entry_count; i++)
    {
      if (xnd_ckptfile_exists (dir_fd, mf_buf.xnd_pids[i])
          || xnd_compressed_ckpt_exists (dir_fd, mf_buf.xnd_pids[i]))
        continue;
      else
        {
          close (dir_fd);
          return -1;
        }
    }

  close (dir_fd);
  memcpy (mf, &mf_buf, sizeof mf_buf);
  return 0;
}

int
xnd_ckptfile_create (int dir_fd, char file[__atleast (XND_CKPT_FILE_MAX)])
{
  int fd, oflag = O_CREAT | O_WRONLY | O_EXCL;

  if ((fd = openat (dir_fd, file, oflag, 0644)) < 0)
    xnd_error ("openat %s: %s\n", file, strerror (errno));

  return fd;
}

int
xnd_ckptfile_openat (int dir_fd, uint32_t xnd_pid)
{
  int fd;
  char ckpt_file[XND_CKPT_FILE_MAX];

  snprintf (ckpt_file, XND_CKPT_FILE_MAX, XND_CKPT_FILE_FMT, xnd_pid);
  if ((fd = openat (dir_fd, ckpt_file, O_RDONLY)) < 0)
    xnd_error ("openat %s: %s\n", ckpt_file, strerror (errno));

  return fd;
}

bool
xnd_ckptfile_exists (int dir_fd, uint32_t xnd_pid)
{
  char ckpt_file[XND_CKPT_FILE_MAX];

  snprintf (ckpt_file, XND_CKPT_FILE_MAX, XND_CKPT_FILE_FMT, xnd_pid);
  return faccessat (dir_fd, ckpt_file, F_OK, 0) == 0;
}

bool
xnd_compressed_ckpt_exists (int dir_fd, uint32_t xnd_pid)
{
  char ckpt_file[XND_CKPT_FILE_MAX];

  snprintf (ckpt_file, XND_CKPT_FILE_MAX, XND_CKPT_FILE_Z_FMT, xnd_pid);
  return faccessat (dir_fd, ckpt_file, F_OK, 0) == 0;
}

int
xnd_ckptfile_unlinkat (int dir_fd, uint32_t xnd_pid)
{
  char ckpt_file[XND_CKPT_FILE_MAX];

  snprintf (ckpt_file, XND_CKPT_FILE_MAX, XND_CKPT_FILE_FMT, xnd_pid);
  if (unlinkat (dir_fd, ckpt_file, 0) < 0)
    {
      xnd_warn ("unlinkat %s: %s\n", ckpt_file, strerror (errno));
      return -1;
    }

  return 0;
}

int
xnd_ckptfile_create_manifest (int dir_fd)
{
  int fd, oflag;

  oflag = O_CREAT | O_EXCL | O_WRONLY;
  if ((fd = openat (dir_fd, XND_MF_NAME, oflag, 0644)) < 0)
    xnd_error ("openat %s: %s\n", XND_MF_NAME, strerror (errno));

  return fd;
}

int
xnd_ckptfile_write_manifest (uint32_t nckpt, uint32_t min_xnd_pid,
                             uint32_t max_xnd_pid, xnd_id_t id,
                             uint64_t epoch)
{
  uint32_t count = 0;
  int rc = 0, dir_fd = -1, fd = -1;
  struct xnd_manifest mf = {0};

  if ((dir_fd = xnd_ckptdir_open (id, epoch)) < 0)
    {
      xnd_error ("Failed to open checkpoint directory\n");
      return -1;
    }

  if ((fd = xnd_ckptfile_create_manifest (dir_fd)) < 0)
    {
      xnd_error ("Failed to create checkpoint manifest\n");
      rc = -1;
      goto out;
    }

  /* Write magic bytes to start of manifest. */
  memcpy (mf.magic, XND_MF_MAGIC, XND_MF_MAGIC_LEN);

  /* Find all checkpoints identified by xnd_pid to leave an entry for
     in the manifest file. */
  for (uint32_t i = min_xnd_pid; i <= max_xnd_pid; i++)
    if (xnd_ckptfile_exists (dir_fd, i)
        || xnd_compressed_ckpt_exists (dir_fd, i))
      mf.xnd_pids[count++] = i;

  if (count != nckpt)
    {
      xnd_error ("Expected %u checkpoints (got %u)\n", nckpt, count);
      rc = -1;
      goto out;
    }

  mf.entry_count = count;
  if (writeall (fd, &mf, sizeof mf) != sizeof mf)
    {
      xnd_error ("Failed to write checkpoint manifest\n");
      rc = -1;
    }

 out:
  if (dir_fd != -1)
    close (dir_fd);
  if (fd != -1)
    close (fd);

  return rc;
}

int
xnd_ckptfile_extract_manifest (const char *path, struct xnd_manifest *manifest)
{
  ssize_t bytes;
  int fd = -1;

  if ((fd = open (path, O_RDONLY)) < 0)
    {
      xnd_error ("open %s: %s\n", path, strerror (errno));
      goto fail;
    }

  bytes = readall (fd, manifest, sizeof (*manifest));
  if (bytes != sizeof (*manifest))
    goto fail;

  close (fd);
  return 0;

fail:
  if (fd != -1)
    close (fd);

  return -1;
}

int
xnd_ckptfile_name (char buf[__atleast (XND_CKPT_FILE_MAX)], uint32_t xnd_pid)
{
  snprintf (buf, XND_CKPT_FILE_MAX, XND_CKPT_FILE_FMT, xnd_pid);
  return 0;
}

/* Write checkpoint header magic, process identity fields, and mach port
   information. Other xnd_ckpt_header fields should be handled by the
   caller (xnd_lib.c:xnd_checkpoint). */
void
xnd_ckptfile_write_header (struct xnd_ckpt_header *header)
{
  strcpy (header->magic, XND_HDR_MAGIC);

  if (shared_cache_get_info (&header->shared_cache_info) != 0)
    xnd_panic ("shared_cache_get_info error\n");

  header->pid = _real_getpid ();
  header->ppid = _real_getppid ();
  header->sid = _real_getsid (0);
  header->pgid = _real_getpgid (0);

  header->task_self = mach_task_self ();
  header->host_self = mach_host_self ();
}
