/* libckpt.c */
#include "xnd.h"
#include "xnd_lib.h"
#include "writeckpt.h"
#include "ckptfile.h"
#include "vm-common.h"
#include "vm-checkpoint.h"
#include "pac.h"
#include "tls.h"
#include "thread_info.h"
#include "workq.h"
#include "shared_cache.h"
#include "pid/pid.h"
#include "util/debug.h"
#include "util/env.h"
#include "util/io.h"
#include "util/log.h"
#include "platform/signal.h"
#include "pid/pid_table.h"
#include "pid/pid_table_common.h"
#include "wrappers/file_wrappers.h"
#include "wrappers/signal_wrappers.h"
#include "coordinator/xnd_coord_api.h"
#include "coordinator/xnd_coord_client.h"

#include <mach/mach.h>
#include <ucontext.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <signal.h>

static void xnd_setup (void) __attribute__ ((__constructor__ (101)));
static void xnd_cleanup (void) __attribute__ ((__destructor__));

__private_extern enum xnd_state libxnd_state = XND_UNINITIALIZED;

__private_extern u32 xnd_pid;
__private_extern u32 xnd_ppid;
__private_extern u32 xnd_pgid;
__private_extern uuid_t xnd_uuid;

__private_extern u64 xnd_epoch = 0;
__private_extern u32 num_peers = 0;
__private_extern bool is_root_of_tree = false;

enum xnd_state
get_xnd_state (void)
{
  return xnd_atomic_load_acquire (&libxnd_state);
}

void
set_xnd_state (enum xnd_state state)
{
  xnd_atomic_store_release (&libxnd_state, state);
}

void
xnd_precheckpoint (void)
{
  /* Wait for the workqueue to reach a quiescent point. */
  workq_preckpt ();

  sig_state_save ();
  fd_table_save ();
  pthread_ptr_munge_save ();
}

void
xnd_postcheckpoint (void)
{
  xnd_atomic_inc_relaxed (&xnd_epoch);
}

/*
 * xnd_postrestart_early:
 *  Re-connect and re-register with the coordinator, and restore
 *  any auxiliary state (signals, open files, etc.).
 */
void
xnd_postrestart_early (void)
{
  int dirfd;
  uint64_t epoch;

  pthread_ptr_munge_restore ();
  epoch = xnd_atomic_fetch_inc_relaxed (&xnd_epoch);
  connect_to_coord_on_restart ();
  enter_coord_barrier (COORD_BARRIER_POSTRESTART);

  fd_table_restore ();
  sig_state_restore ();

  /*
   * If using compressed checkpoints, then we had to inflate
   * the most recent checkpoint when we restarted. This is safe
   * to remove now as the compressed version is still on disk.
   */
  if (env_use_zlib_compression ())
    {
      dirfd = xnd_ckptdir_open (xnd_uuid, epoch);
      if (dirfd != -1)
        xnd_ckptfile_unlinkat (dirfd, xnd_pid);
    }
}

/*
 * xnd_postrestart_late:
 *  Finish any post-restart tasks that should happen after
 *  the checkpoint thread has done some other preparation, but
 *  before user threads are resumed.
 *
 *  Any functions that may call into libpthread or access thread
 *  local-variables should be put here, as the checkpoint thread
 *  does not restore/fixup its TCB and thread-local storage until
 *  after xnd_postrestart_early is called.
 */
void
xnd_postrestart_late (void)
{
  pid_table_postrestart ();
}

void
xnd_checkpoint (ucontext_t *uctx)
{
  int ret;
  uint32_t nregions = 0, nentries = 0;
  struct xnd_vm_map vmm;
  struct xnd_ckpt_header header;
  enum xnd_ckpt_entry *entry_buf;
  struct xnd_vm_region region, *region_buf;
  size_t entry_bufsize = 256, region_bufsize = 256;

  /* Initialize checkpoint header fields. */
  uuid_copy (header.xnd_uuid, xnd_uuid);
  header.xnd_pid = xnd_pid;
  header.xnd_ppid = xnd_ppid;
  header.xnd_pgid = xnd_pgid;
  header.num_peers = num_peers;
  header.is_root_of_tree = is_root_of_tree;

  entry_buf = xnd_vm_entry_buf_alloc (entry_bufsize);
  region_buf = xnd_vm_region_buf_alloc (region_bufsize);

  xnd_vm_map_init (&vmm);
  while (xnd_vm_next_ckpt_region (&vmm, &region))
    {
      if (nentries >= entry_bufsize)
        {
          entry_bufsize *= 2;
          entry_buf = xnd_vm_entry_buf_realloc (entry_bufsize);
        }
      if (nregions >= region_bufsize)
        {
          region_bufsize *= 2;
          region_buf = xnd_vm_region_buf_realloc (region_bufsize);
        }
      *(entry_buf + nentries++) = XND_VM_REGION_ENTRY;
      *(region_buf + nregions++) = region;
    }

  if (nentries >= entry_bufsize)
    {
      entry_bufsize = nentries + 1;
      entry_buf = xnd_vm_entry_buf_realloc (entry_bufsize);
    }
  *(entry_buf + nentries++) = XND_UCONTEXT_ENTRY;

  header.entry_count = nentries;
  header.region_count = nregions;

  xnd_ckptfile_write_header (&header);
  ret = write_ckpt (&header, entry_buf, region_buf, uctx);
  if (ret != 0)
    xnd_error ("Failed to write checkpoint file\n");

  xnd_vm_entry_buf_free ();
  xnd_vm_region_buf_free ();
}

void
xnd_atfork_prepare (void)
{
  set_xnd_state (XND_ATFORK);
  coord_client_atfork_prepare ();
  pid_table_atfork_prepare ();
  thread_list_atfork_prepare ();

  if (env_get_dyld_shared_region ())
    env_unset_dyld_shared_region ();
}

void
xnd_atfork_child (void)
{
  xnd_log_atfork_child ();
  coord_client_atfork_child ();
  pid_table_atfork_child ();
  thread_list_atfork_child ();
  set_xnd_state (XND_RUNNING);
}

void
xnd_atfork_parent (void)
{
  coord_client_atfork_parent ();
  pid_table_atfork_parent ();
  thread_list_atfork_parent ();
  set_xnd_state (XND_RUNNING);
}

void
xnd_atfork_failed (void)
{
  coord_client_atfork_failed ();
  pid_table_atfork_failed ();
  thread_list_atfork_failed ();
  set_xnd_state (XND_RUNNING);
}

void
xnd_register_fork_handlers (void)
{
  static bool xnd_atfork_registered = false;
  int err;

  if (xnd_atfork_registered)
    return;

  err = pthread_atfork (xnd_atfork_prepare, xnd_atfork_parent,
                        xnd_atfork_child);
  if (err != 0)
    {
      xnd_strerror ("pthread_atfork", err);
      xnd_abort ();
    }

  xnd_atfork_registered = true;
}

static void
xnd_setup (void)
{
  int ret, sig;
  char *tmp, *opt;
  struct sigaction sa;
  const struct xnd_error_ops ops =
    {
      .vdprintf = xnd_vdprintf,
      .vsnprintf = xnd_vsnprintf,
    };

  /* libxnd cannot use libc stdio (allocating, takes locks) to report
     errors, so use the stack-based routines instead */
  xnd_error_set_io (&ops);

  /* initialize fd table before xnd_log_setup registers its opened
     log file with the fd table, and set up the log before anything
     else so it records the coordinator registration */
  fd_table_init ();
  xnd_log_setup ();
  connect_to_coord_on_launch ();

  if (do_tsd_runtime_checks () != true)
    {
      xnd_error ("tsd runtime checks failed\n");
      xnd_abort ();
    }

  sigfillset (&sa.sa_mask);
  sa.sa_flags = SA_SIGINFO | SA_RESTART;
  sa.sa_sigaction = thread_sighandler;

  sig = env_get_ckpt_signal ();
  ret = xnd_sigaction (sig, &sa, NULL);
  if (ret != 0)
    {
      xnd_perror ("xnd_sigaction");
      xnd_abort ();
    }

  thread_list_init ();
  pid_table_init ();
  pid_table_init_pid_info ();

  /* If libxnd was loaded into a temporary arm64 executable and
     xnd_launch was executed with "--unlink-tmp init", unlink the
     temporary executable now */
  tmp = env_get_tmp_binary ();
  if (tmp != NULL)
    {
      opt = env_get_unlink_tmp ();
      if (opt != NULL && strcmp (opt, "init") == 0)
        unlink (tmp);
    }

#if DEBUG || DEVELOPMENT
  dump_debug_info ();
#endif
      
  set_xnd_state (XND_RUNNING);
}

static void
xnd_cleanup (void)
{
  char *tmp, *opt;

  set_xnd_state (XND_EXITING);
  disconnect_from_coord ();

  xnd_log_cleanup ();
  fd_table_destroy ();
  workq_free ();
  thread_list_destroy ();

  /* If libxnd was loaded into a temporary arm64 executable, unlink the 
     temporary executable now if the unlink option is specified as exit
     ("--unlink-tmp exit") or no option was given (unlink at exit is the
     default behavior) */
  tmp = env_get_tmp_binary ();
  if (tmp != NULL)
    {
      opt = env_get_unlink_tmp ();
      if (opt == NULL || strcmp (opt, "exit") == 0)
        unlink (tmp);
    }
}
