/* readckpt.c */
#include <ucontext.h>
#include <unistd.h>

#include "xnd/xnd.h"
#include "xnd/readckpt.h"
#include "xnd/xnd_lib.h"
#include "xnd/vm-common.h"
#include "xnd/vm-restore.h"
#include "xnd/syscall.h"

int
read_vm_region (int fd, struct xnd_vm_region *region)
{
  ssize_t bytes;

  bytes = sys_readall (fd, region, sizeof (*region));
  if (bytes != sizeof (*region))
    {
      xnd_error ("Failed to read xnd_vm_region\n");
      return -1;
    }

  if (xnd_vm_restore_region (fd, region) < 0)
    {
      XND_VM_ERROR ("vm region restore failed", region);
      return -1;
    }

  return 0;
}

int
read_context (int fd, ucontext_t *uctx)
{
  ssize_t bytes;

  bytes = sys_readall (fd, uctx, sizeof (*uctx));
  if (bytes != sizeof (*uctx))
    {
      xnd_error ("Failed to read ucontext_t\n");
      return -1;
    }

  uctx->uc_mcontext = (mcontext_t) &uctx->__mcontext_data;
  return 0;
}

int
read_ckpt (int fd, struct xnd_ckpt_header *header, ucontext_t *uctx)
{
  ssize_t bytes;
  enum xnd_ckpt_entry entry;
  struct xnd_vm_region region;

  for (uint32_t i = 0; i < header->entry_count; i++)
    {
      bytes = sys_readall (fd, &entry, sizeof (entry));
      if (bytes != sizeof (entry))
        {
          xnd_error ("Failed to read checkpoint entry\n");
          goto fail;
        }

      switch (entry)
        {
        case XND_VM_REGION_ENTRY:
          if (read_vm_region (fd, &region) != 0)
            goto fail;
          break;
        case XND_UCONTEXT_ENTRY:
          if (read_context (fd, uctx) != 0)
            goto fail;
          break;
        default:
          xnd_error ("Unrecognized checkpoint entry\n");
          goto fail;
        }
    }

  close (fd);
  return 0;

fail:
  close (fd);
  return -1;
}
