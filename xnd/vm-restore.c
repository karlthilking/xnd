/* vm-restore.c */
#include "xnd/xnd.h"
#include "xnd/vm-restore.h"
#include "xnd/readckpt.h"
#include "xnd/syscall.h"
#include <dlfcn.h>
#include <errno.h>

extern mach_port_t mach_task_self_;
extern mach_port_t task_self_trap (void);

static inline int xnd_vm_refresh_page (struct xnd_vm_region *,
                                       struct xnd_vm_page *);
static inline int xnd_vm_map_page (struct xnd_vm_region *,
                                   struct xnd_vm_page *);
static int xnd_vm_page_restore (int, struct xnd_vm_region *,
                                struct xnd_vm_page *);

static inline int xnd_vm_map_region (struct xnd_vm_region *);
static inline int xnd_vm_refresh_region (struct xnd_vm_region *);
static int xnd_vm_restore_pages (int, struct xnd_vm_region *);
static int xnd_vm_restore_region_pages (int, struct xnd_vm_region *);

static inline int
mark_restart_region (struct xnd_vm_region *region)
{
  if (xnd_vm_region_behavior_set (region, XND_RESTART_BEHAVIOR_FLAG) != 0
      || xnd_vm_region_inherit (region, XND_RESTART_INHERIT_FLAG) != 0)
    return -1;

  return 0;
}

int
xnd_vm_mark_restart_regions (void)
{
  int ret = 0;
  struct xnd_vm_map vmm;
  struct xnd_vm_region region;

  xnd_vm_map_init (&vmm);
  while (xnd_vm_next_region (&vmm, &region))
    {
      /* Zero page regions and regions in the dyld shared cache should
         not be marked as "restart regions" */
      if (__PAGEZERO_REGION (region.addr, region.size)
          || DYLD_SHARED_CACHE_REGION (region.addr, region.size))
        continue;
      /* Mark as restart region, ret = -1 if mach vm calls failed */
      if (mark_restart_region (&region) != 0)
        ret = -1;
    }

  return ret;
}

/* For memory protection, inheritance, and behavior attributes,
   explicitly set each attribute if the restored page originally
   had attributes other than the defaults. */
static inline int
xnd_vm_refresh_page (struct xnd_vm_region *region,
                     struct xnd_vm_page *page)
{
  if (region->prot != VM_PROT_DEFAULT)
    if (xnd_vm_page_protect (page, false, region->prot) != 0)
      return -1;

  if (region->max_prot != VM_PROT_ALL)
    if (xnd_vm_page_protect (page, true, region->max_prot) != 0)
      return -1;

  if (region->inherit != VM_INHERIT_DEFAULT)
    if (xnd_vm_page_inherit (page, region->inherit) != 0)
      return -1;

  if (region->behavior != VM_BEHAVIOR_DEFAULT)
    if (xnd_vm_page_behavior_set (page, region->behavior) != 0)
      return -1;

  return 0;
}

static inline int
xnd_vm_map_page (struct xnd_vm_region *region, struct xnd_vm_page *page)
{
  kern_return_t kr;
  mach_vm_address_t addr = page->addr;

  kr = mach_vm_map (mach_task_self (), &addr, VM_PAGE_SIZE, 0,
                    VM_FLAGS_FIXED | VM_MAKE_TAG (region->user_tag),
                    MEMORY_OBJECT_NULL, 0, FALSE, VM_PROT_DEFAULT,
                    VM_PROT_ALL, VM_INHERIT_DEFAULT);

  if (kr != KERN_SUCCESS)
    {
      MACH_VM_ERROR ("mach_vm_map", kr, page);
      return -1;
    }

  xnd_assert (page->addr == addr);
  return 0;
}

static int
xnd_vm_page_restore (int fd, struct xnd_vm_region *region,
                     struct xnd_vm_page *page)
{
  ssize_t bytes;
  void *addr = (void *) page->addr;

  bytes = sys_readall (fd, addr, VM_PAGE_SIZE);
  if (bytes == VM_PAGE_SIZE)
    return 0;

  /* If errno == EFAULT, try to recover the failed read by mapping
     the page. If errno != EFAULT, the read error in not handled. */
  if (errno != EFAULT)
    {
      xnd_perror ("read");
      return -1;
    }

  /* If errno == EFAULT after attempting to restore the current page,
     it should not be possible for a partial read to have completed. */
  xnd_assert (bytes == 0);

  /* Try to map the page. */
  if (xnd_vm_map_page (region, page) != 0)
    return -1;

  bytes = sys_readall (fd, addr, VM_PAGE_SIZE);
  if (bytes != VM_PAGE_SIZE)
    {
      xnd_perror ("read");
      return -1;
    }

  if (xnd_vm_refresh_page (region, page) != 0)
   xnd_warn ("Failed to restore page attributes\n");

  return 0;
}

static int
xnd_vm_restore_pages (int fd, struct xnd_vm_region *region)
{
  ssize_t bytes;
  size_t npages;
  struct xnd_vm_page page;

  /* In addition to dirty pages, swapped out pages were potentially
     dirty at checkpoint so it should be assumed that swapped pages
     also need to be restored. */
  npages = region->pages_dirtied + region->pages_swapped_out;
  for (size_t i = 0; i < npages; i++)
    {
      bytes = sys_readall (fd, &page, sizeof (page));
      if (bytes != sizeof (page))
        {
          xnd_perror ("read");
          return -1;
        }
      if (xnd_vm_page_restore (fd, region, &page) != 0)
        return -1;
    }

  return 0;
}

static int
xnd_vm_restore_region_pages (int fd, struct xnd_vm_region *region)
{
  int ret;
  mach_vm_address_t region_end = region->addr + region->size;

  if (DYLD_SHARED_CACHE_REGION (region->addr, region->size))
    {
      /* If region is in the dyld shared cache, it is already present
         in the current address space. Ensure that the region is
         writable in order to restore dirty pages. VM_PROT_COPY allows
         us to get a private copy if the region is shared in order to
         make the region writable. */
      vm_prot_t prot = VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY;
      ret = xnd_vm_region_protect (region, false, prot);
    }
  else
    /* Region is not mapped in the current address space, call
       xnd_vm_map_region to map in the region. */
    ret = xnd_vm_map_region (region);

  if (ret != 0)
    return -1;

  /* Restore dirty pages from checkpoint file. */
  if (xnd_vm_restore_pages (fd, region) != 0)
    return -1;

  /* Refresh cached task port if it was overwritten by
     xnd_vm_restore_pages. */
  if (IN_VM_RANGE (&mach_task_self_, region->addr, region_end))
    {
      mach_task_self_ = task_self_trap ();
      xnd_assert (mach_task_self () == task_self_trap ());
    }

  if (DYLD_SHARED_CACHE_REGION (region->addr, region->size))
    {
      /* Change region's protection back to original protection
         if necessary (i.e. region->prot != rw-). */
      if (region->prot != VM_PROT_DEFAULT)
        ret = xnd_vm_region_protect (region, false, region->prot);
    }
  else
    ret = xnd_vm_refresh_region (region);

  return ret;
}

static inline int
xnd_vm_map_region (struct xnd_vm_region *region)
{
  kern_return_t kr;
  mach_vm_address_t addr = region->addr;
  int vm_flags = VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE;

  kr = mach_vm_map (mach_task_self (), &addr, region->size, 0,
                    vm_flags | VM_MAKE_TAG (region->user_tag),
                    MEMORY_OBJECT_NULL, 0, FALSE, VM_PROT_DEFAULT,
                    VM_PROT_ALL, VM_INHERIT_DEFAULT);

  if (kr != KERN_SUCCESS)
    {
      MACH_VM_ERROR ("mach_vm_map", kr, region);
      return -1;
    }

  xnd_assert (region->addr == addr);
  return 0;
}

/* Refresh region protection and inheritance attributes to reflect
   their values from the time of checkpoint. xnd_vm_map_region maps
   regions with protection = rw-/rwx and inheritance = default. If
   xnd_vm_map_region's default protection and inheritance doesn't reflect
   the region's real attributes, they will be refreshed. */
static inline int
xnd_vm_refresh_region (struct xnd_vm_region *region)
{
  if (region->prot != VM_PROT_DEFAULT)
    if (xnd_vm_region_protect (region, false, region->prot) != 0)
      return -1;

  if (region->max_prot != VM_PROT_ALL)
    if (xnd_vm_region_protect (region, true, region->max_prot) != 0)
      return -1;

  if (region->inherit != VM_INHERIT_DEFAULT)
    if (xnd_vm_region_inherit (region, region->inherit) != 0)
      return -1;

  if (region->behavior != VM_BEHAVIOR_DEFAULT)
    if (xnd_vm_region_behavior_set (region, region->behavior) != 0)
      return -1;

  return 0;
}

int
xnd_vm_restore_region (int fd, struct xnd_vm_region *region)
{
  ssize_t bytes;
  uintptr_t region_end = region->addr + region->size;

  if (region->zero_filled)
    {
      /* For zero-filled regions, it suffices to allocate the region and
         setup its attributes; It is not necessary to restore any data. */
      if (xnd_vm_map_region (region) != 0
          || xnd_vm_refresh_region (region) != 0)
        return -1;
      return 0;
    }

  if (region->dirty_only)
    /* Restore this region from the dirty pages that were serialized. */
    return xnd_vm_restore_region_pages (fd, region);

  if (xnd_vm_map_region (region) != 0)
    return -1;

  bytes = sys_readall (fd, (void *) region->addr, region->size);
  if (bytes != region->size)
    return -1;

  /* Refresh cached task port (mach_task_self_) if overwritten. */
  if (IN_VM_RANGE (&mach_task_self_, region->addr, region_end))
    mach_task_self_ = task_self_trap ();

  if (xnd_vm_refresh_region (region) != 0)
    return -1;

  return 0;
}
