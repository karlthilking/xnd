/* ckptfile.h */
#ifndef XND_CKPTFILE_H
#define XND_CKPTFILE_H

#include <mach/mach.h>
#include <sys/types.h>

#include "xnd/xnd.h"
#include "xnd/xnd-id.h"
#include "xnd/shared_cache.h"
#include "common/compiler.h"

#define XND_Z_SUFFIX      ".zz"      /* compressed checkpoint suffix */
#define XND_CKPT_SUFFIX   ".ckpt"    /* regular checkpoint file */
#define XND_CKPT_Z_SUFFIX ".ckpt.zz" /* compressed checkpoint */

#define XND_CKPT_FILE_FMT   "xnd-%u.ckpt"
#define XND_CKPT_FILE_Z_FMT "xnd-%u.ckpt.zz"

#define XND_CKPT_FILE_LEN   22 /* xnd-[0-9]{1,10}\.ckpt(\.zz)? */
#define XND_CKPT_FILE_MAX   23 /* XND_CKPT_FILE_LEN + 1 */
static_assert (sizeof ("xnd-4294967295.ckpt") < XND_CKPT_FILE_MAX);
static_assert (sizeof ("xnd-4294967295.ckpt.zz") == XND_CKPT_FILE_MAX);

#define XND_CKPT_BASEDIR_FMT "xnd-%s.d"
#define XND_CKPT_BASEDIR_LEN 14 /* xnd-[0-9A-F]{8}\.d */
#define XND_CKPT_BASEDIR_MAX 15 /* XND_CKPT_BASEDIR_LEN + 1 */
static_assert (sizeof ("xnd-D796E11D.d") == XND_CKPT_BASEDIR_MAX);

#define XND_CKPT_SUBDIR_FMT  "ep-%llu.d"
#define XND_CKPT_SUBDIR_LEN  25 /* ep-[0-9]{1,20}\.d */
#define XND_CKPT_SUBDIR_MAX  26 /* XND_CKPT_SUBDIR_LEN + 1 */
static_assert (sizeof ("ep-8469474372100947255.d") < XND_CKPT_SUBDIR_MAX);
static_assert (sizeof ("ep-18446744073709551615.d") == XND_CKPT_SUBDIR_MAX);

#define XND_CKPT_DIR_LEN 40 /* xnd-[0-9A-F]{8}\.d/ep-[0-9]{1,20}\.d */
#define XND_CKPT_DIR_MAX 41 /* XND_CKPT_DIR_LEN + 1 */
static_assert (sizeof ("xnd-D796E11D.d/ep-18446744073709551615.d")
               == XND_CKPT_DIR_MAX);

#define XND_CKPT_PATH_FMT   "xnd-%s.d/ep-%llu.d/xnd-%u.ckpt"
#define XND_CKPT_PATH_Z_FMT "xnd-%s.d/ep-%llu.d/xnd-%u.ckpt.zz"
#define XND_CKPT_PATH_MAX   64
static_assert (sizeof ("xnd-D796E11D.d/ep-18446744073709551615.d/"
                       "xnd-4294967295.ckpt.zz") == XND_CKPT_PATH_MAX);

/* XND checkpoint manifest file, "xnd-manifest.dat". Contains a serialized
   struct xnd_manifest. */
#define XND_MF_NAME      "xnd-manifest.dat"
#define XND_MF_ENTRY_MAX 256
#define XND_MF_PATH_MAX  58
static_assert (sizeof ("xnd-D796E11D.d/ep-18446744073709551615.d/"
                       "xnd-manifest.dat") == XND_MF_PATH_MAX);

#define XND_HDR_MAGIC     "xnd-ckptfile-0.0"
#define XND_HDR_MAGIC_LEN sizeof (XND_HDR_MAGIC)

struct xnd_ckpt_header
{
  char magic[XND_HDR_MAGIC_LEN];

  xnd_id_t xnd_id;
  uint32_t xnd_pid;
  uint32_t xnd_ppid;
  uint32_t xnd_pgid;

  pid_t pid;
  pid_t ppid;
  pid_t pgid;
  pid_t sid;

  mach_port_t task_self;
  mach_port_t host_self;

  uint32_t num_peers;
  uint32_t is_root_of_tree;

  uint32_t entry_count;
  uint32_t region_count;
  struct shared_cache_info shared_cache_info;
};

enum xnd_ckpt_entry
{
  XND_VM_REGION_ENTRY,
  XND_VM_PAGE_ENTRY,
  XND_UCONTEXT_ENTRY
};

#define XND_MF_MAGIC     "xnd-manifest-0.0"
#define XND_MF_MAGIC_LEN sizeof (XND_MF_MAGIC)

struct xnd_manifest
{
  char magic[XND_MF_MAGIC_LEN];
  uint32_t entry_count;
  uint32_t xnd_pids[XND_MF_ENTRY_MAX];
};

__BEGIN_DECLS

void xnd_ckptdir_name (char [__atleast (XND_CKPT_BASEDIR_MAX)],
                       char [__atleast (XND_CKPT_SUBDIR_MAX)],
                       xnd_id_t, uint64_t);
int xnd_ckptdir_create (xnd_id_t, uint64_t);
int xnd_ckptdir_open (xnd_id_t, uint64_t);
int xnd_ckptdir_unlink (xnd_id_t, uint64_t);
int xnd_ckptdir_read_manifest (const char *, struct xnd_manifest *);

int xnd_ckptfile_create (int, char [__atleast (XND_CKPT_FILE_MAX)]);
int xnd_ckptfile_openat (int, uint32_t);
bool xnd_ckptfile_exists (int, uint32_t);
bool xnd_compressed_ckpt_exists (int, uint32_t);
int xnd_ckptfile_unlinkat (int, uint32_t);

int xnd_ckptfile_create_manifest (int);
int xnd_ckptfile_write_manifest (uint32_t, uint32_t, uint32_t,
                                 xnd_id_t, uint64_t);
int xnd_ckptfile_extract_manifest (const char *, struct xnd_manifest *);

int xnd_ckptfile_name (char [__atleast (XND_CKPT_FILE_MAX)], uint32_t);
void xnd_ckptfile_write_header (struct xnd_ckpt_header *);

__END_DECLS
#endif /* XND_CKPTFILE_H */
