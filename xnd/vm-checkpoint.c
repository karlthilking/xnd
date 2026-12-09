/* vm-checkpoint.c */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <mach/vm_page_size.h>
#include <mach/vm_statistics.h>

#include "util/io.h"
#include "vm-common.h"
#include "vm-checkpoint.h"

#define CKPT_ENTRY_BUF_SIZE(n) \
  ((mach_vm_size_t) round_page ((n) * sizeof (enum xnd_ckpt_entry)))
#define CKPT_REGION_BUF_SIZE(n) \
  ((mach_vm_size_t) round_page ((n) * sizeof (struct xnd_vm_region)))

static bool xnd_vm_region_is_ckpt_buf (struct xnd_vm_region *);
static bool xnd_vm_region_from_restart (struct xnd_vm_region *);
static bool xnd_vm_should_ckpt_region (struct xnd_vm_region *);

static int ckpt_buf_alloc (struct xnd_vm_range *) __nonnull__ ((1));
static int ckpt_buf_free (struct xnd_vm_range *) __nonnull__ ((1));
static int ckpt_buf_realloc (struct xnd_vm_range *, struct xnd_vm_range *)
  __nonnull__ ((1, 2));

static struct xnd_vm_range ckpt_entry_buf;
static struct xnd_vm_range ckpt_region_buf;

/* Return true if the vm region is the allocation used for
   ckpt_entry_buf or ckpt_region_buf. The checkpoint buffers are
   allocated with user_tag = XND_VM_USER_TAG. */
static bool
xnd_vm_region_is_ckpt_buf (struct xnd_vm_region *region)
{
  if (region->user_tag == XND_VM_USER_TAG)
    {
      /* Return true if region is within the address range of
         ckpt_entry_buf or ckpt_region_buf. */
      mach_vm_address_t region_end = region->addr + region->size;
      if (region->addr >= ckpt_entry_buf.addr
          && region_end <= ckpt_entry_buf.addr + ckpt_entry_buf.size)
        return true;
      if (region->addr >= ckpt_region_buf.addr
          && region_end <= ckpt_region_buf.addr + ckpt_region_buf.size)
        return true;
    }

  return false;
}

/* Determine if a vm region belonged to xnd_restart_internal, and
   should be skipped during checkpoint. */
static bool
xnd_vm_region_from_restart (struct xnd_vm_region *region)
{
  static const struct xnd_vm_range rst_ranges[] =
    {
      { XND_RESTART_TEXT_ADDR, XND_RESTART_TEXT_SIZE },
      { XND_RESTART_DATA_CONST_ADDR, XND_RESTART_DATA_CONST_SIZE },
      { XND_RESTART_DATA_ADDR, XND_RESTART_DATA_SIZE },
      { XND_RESTART_LINKEDIT_ADDR, XND_RESTART_LINKEDIT_SIZE },
      { XND_RESTART_DYLD_ADDR, XND_RESTART_DYLD_SIZE },
    };

  const struct xnd_vm_range *range = NULL;
  mach_vm_address_t range_end, region_end = region->addr + region->size;

  /* Check to see if the region is from xnd_restart_internal,
     but could be missed if the inheritance or behavior attributes
     were not persisted by the kernel. */
  if (region->inherit == XND_RESTART_INHERIT_FLAG
      && region->behavior == XND_RESTART_BEHAVIOR_FLAG)
    return true;

  /* Check if the vm region is the temporary stack used by
     xnd_restart_internal. */
  if (region->addr >= XND_RESTART_STACK_ADDR
      && region_end <= XND_RESTART_STACK_ADDR + XND_RESTART_STACK_SIZE)
    {
      /* The region's user tag should always be XND_VM_USER_TAG
         unless the kernel modified the user tag. */
      xnd_assert (region->user_tag == XND_VM_USER_TAG);
      return true;
    }

  for (size_t i = 0; i < countof (rst_ranges); i++)
    {
      range = &rst_ranges[i];
      range_end = range->addr + range->size;
      if (range->addr <= region->addr && range_end >= region_end)
        return true;
    }

  return false;
}

static bool
xnd_vm_should_ckpt_region (struct xnd_vm_region *region)
{
  /* Region is in __PAGEZERO segment. */
  if (__PAGEZERO_REGION (region->addr, region->size))
    return false;

  /* Skip permanent, kernel-managed guard regions. */
  if (region->user_tag == VM_MEMORY_GUARD
      || region->max_prot == VM_PROT_NONE)
    return false;

  /* VM region is from xnd_restart_internal; Should be skipped. */
  if (xnd_vm_region_from_restart (region))
    return false;

  /* VM region was allocated by the checkpoint thread as a buffer
     for checkpoint file contents; Should be skipped. */
  if (xnd_vm_region_is_ckpt_buf (region))
    return false;

  if (DYLD_SHARED_CACHE_REGION (region->addr, region->size))
    /* Return true iff the region has dirty pages. If pages_swapped_out
       is non-zero, it is possible that those pages were dirty as well. */
    return region->pages_dirtied != 0 || region->pages_swapped_out != 0;

  switch (region->user_tag)
    {
    case VM_MEMORY_SHARED_PMAP:
    case VM_MEMORY_UNSHARED_PMAP:
      return false;
    case VM_MEMORY_DYLD:
    case VM_MEMORY_DYLD_MALLOC:
      /* Same condition as for a shared cache region. */
      return region->pages_dirtied != 0 || region->pages_swapped_out != 0;
    case VM_MEMORY_VM_RECLAIM:
      /* xnd_launch sets MallocLargeCache=0, so this region should
         never be present. */
      xnd_panic ("Encountered VM_MEMORY_VM_RECLAIM region\n");
      unreachable ();
    default:
      break;
    }

  /* Return true for all other regions (thread stacks, malloc arenas,
     dylibs, main executable etc.) */
  return true;
}

/* Wrapper around xnd_vm_next_region that only copies out valid regions,
   which is determined by ckpt_vm_valid_region. */
bool
xnd_vm_next_ckpt_region (struct xnd_vm_map *vmm,
                         struct xnd_vm_region *out)
{
  bool ret = false;
  struct xnd_vm_region region;

  while (xnd_vm_next_region (vmm, &region))
    {
      if (xnd_vm_should_ckpt_region (&region))
        {
          ret = true;
          memcpy (out, &region, sizeof (region));
          break;
        }
    }

  return ret;
}

static int
ckpt_buf_alloc (struct xnd_vm_range *range)
{
  kern_return_t kr;

  /* Allocations are tagged with XND_VM_USER_TAG so they will be
     skipped during checkpoint. */
  kr = mach_vm_allocate (mach_task_self (), &range->addr, range->size,
                         VM_FLAGS_ANYWHERE
                         | VM_MAKE_TAG (XND_VM_USER_TAG));
  if (kr != KERN_SUCCESS)
    {
      xnd_error ("mach_vm_allocate: %s\n", mach_error_string (kr));
      return -1;
    }

  return 0;
}

static int
ckpt_buf_realloc (struct xnd_vm_range *dst, struct xnd_vm_range *src)
{
  kern_return_t kr;

  kr = mach_vm_reallocate (mach_task_self (), src->addr, src->size,
                           &dst->addr, dst->size, 0,
                           VM_REALLOCATE_DEALLOCATE_SOURCE,
                           VM_FLAGS_ANYWHERE
                           | VM_MAKE_TAG (XND_VM_USER_TAG));
  if (kr != KERN_SUCCESS)
    {
      xnd_error ("mach_vm_reallocate: %s\n", mach_error_string (kr));
      return -1;
    }

  return 0;
}

static int
ckpt_buf_free (struct xnd_vm_range *range)
{
  kern_return_t kr;

  kr = mach_vm_deallocate (mach_task_self (), range->addr, range->size);
  if (kr != KERN_SUCCESS)
    {
      xnd_error ("mach_vm_deallocate: %s\n", mach_error_string (kr));
      return -1;
    }

  return 0;
}

enum xnd_ckpt_entry *
xnd_vm_entry_buf_alloc (size_t nentries)
{
  int ret;

  ckpt_entry_buf.size = CKPT_ENTRY_BUF_SIZE (nentries);

  /* ckpt_buf_alloc calls mach_vm_allocate which updates
     ckpt_entry_buf.addr with the allocation address on success. */
  ret = ckpt_buf_alloc (&ckpt_entry_buf);
  if (ret != 0)
    xnd_panic ("Failed to allocate ckpt_entry buffer\n");

  return (enum xnd_ckpt_entry *) ckpt_entry_buf.addr;
}

enum xnd_ckpt_entry *
xnd_vm_entry_buf_realloc (size_t nentries)
{
  int ret;
  struct xnd_vm_range src =
    {
      .addr = ckpt_entry_buf.addr,
      .size = ckpt_entry_buf.size,
    };

  /* Update ckpt_entry_buf.size with desired new size. */
  ckpt_entry_buf.size = CKPT_ENTRY_BUF_SIZE (nentries);

  /* Previous buffer should be allocated with its size strictly less
     than or equal to the new desired buffer size. An equal size is
     possible due to ckpt_entry_buf_size using round_page. */
  xnd_assert (src.addr != 0 && src.size != 0);
  xnd_assert (src.size <= ckpt_entry_buf.size);

  if (src.size < ckpt_entry_buf.size)
    {
      ret = ckpt_buf_realloc (&ckpt_entry_buf, &src);
      if (ret != 0)
        xnd_panic ("Failed to reallocate ckpt_entry buffer\n");
    }

  return (enum xnd_ckpt_entry *) ckpt_entry_buf.addr;
}

void
xnd_vm_entry_buf_free (void)
{
  int ret;

  ret = ckpt_buf_free (&ckpt_entry_buf);
  if (ret != 0)
    xnd_panic ("Failed to free ckpt_entry buffer\n");

  ckpt_entry_buf.addr = 0;
  ckpt_entry_buf.size = 0;
}

struct xnd_vm_region *
xnd_vm_region_buf_alloc (size_t nregions)
{
  int ret;

  ckpt_region_buf.size = CKPT_REGION_BUF_SIZE (nregions);
  ret = ckpt_buf_alloc (&ckpt_region_buf);
  if (ret != 0)
    xnd_panic ("Failed to allocate vm_region buffer\n");

  return (struct xnd_vm_region *) ckpt_region_buf.addr;
}

struct xnd_vm_region *
xnd_vm_region_buf_realloc (size_t nregions)
{
  int ret;
  struct xnd_vm_range src =
    {
      .addr = ckpt_region_buf.addr,
      .size = ckpt_region_buf.size,
    };

  ckpt_region_buf.size = CKPT_REGION_BUF_SIZE (nregions);

  xnd_assert (src.addr != 0 && src.size != 0);
  xnd_assert (src.size <= ckpt_region_buf.size);

  if (src.size < ckpt_region_buf.size)
    {
      ret = ckpt_buf_realloc (&ckpt_region_buf, &src);
      if (ret != 0)
        xnd_panic ("Failed to reallocate vm_region buffer\n");
    }

  return (struct xnd_vm_region *) ckpt_region_buf.addr;
}

void
xnd_vm_region_buf_free (void)
{
  int ret;

  ret = ckpt_buf_free (&ckpt_region_buf);
  if (ret != 0)
    xnd_panic ("Failed to free vm_region buffer\n");

  ckpt_region_buf.addr = 0;
  ckpt_region_buf.size = 0;
}
