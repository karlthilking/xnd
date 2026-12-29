/* vm-common.c */
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach/mach_init.h>
#include <stdio.h>

#include "xnd/xnd.h"
#include "xnd/vm-common.h"
#include "util/io.h"

/* Virtual memory routines are only run by the checkpoint thread, so
   this buffer does not need to be thread-local. */
static char vm_error_buf[512];

static inline kern_return_t _vm_protect (mach_vm_address_t, mach_vm_size_t,
                                         bool, vm_prot_t);
static inline kern_return_t _vm_inherit (mach_vm_address_t, mach_vm_size_t,
                                         vm_inherit_t);
static inline kern_return_t _vm_behavior_set (mach_vm_address_t,
                                              mach_vm_size_t,
                                              vm_behavior_t);

static inline kern_return_t
_vm_protect (mach_vm_address_t addr, mach_vm_size_t size,
             bool set_max, vm_prot_t prot)
{
  return mach_vm_protect (mach_task_self (), addr, size, set_max, prot);
}

static inline kern_return_t
_vm_inherit (mach_vm_address_t addr, mach_vm_size_t size,
             vm_inherit_t inherit)
{
  return mach_vm_inherit (mach_task_self (), addr, size, inherit);
}

static inline kern_return_t
_vm_behavior_set (mach_vm_address_t addr, mach_vm_size_t size,
                  vm_behavior_t behavior)
{
  return mach_vm_behavior_set (mach_task_self (), addr, size, behavior);
}

/* Fill in information about next virtual memory region to the
   struct xnd_vm_region out parameter. The 'next' virtual memory
   region depends on the context of vmm, which contains a virtual
   address to begin searching from. */
bool
xnd_vm_next_region (struct xnd_vm_map *vmm, struct xnd_vm_region *region)
{
  kern_return_t kr;
  mach_msg_type_number_t count;
  struct vm_region_submap_info_64 info;

  do
    {
      count = VM_REGION_SUBMAP_INFO_COUNT_64;
      kr = mach_vm_region_recurse (mach_task_self (), &vmm->vmm_addr,
                                   &vmm->vmm_size, &vmm->vmm_depth,
                                   (vm_region_recurse_info_t) &info,
                                   &count);
      if (kr != KERN_SUCCESS)
        /* No remaining regions. */
        return false;
      if (info.is_submap)
        vmm->vmm_depth++;
    }
  while (info.is_submap);

  /* Zero the region structure. */
  bzero (region, sizeof (*region));

  /* Fill in region info (address, size, submap info fields) */
  region->addr = vmm->vmm_addr;
  region->size = vmm->vmm_size;
  vm_region_from_submap_info (&info, region);

  /* Advance vmm_addr so the next call to xnd_vm_next_region will
     start its search past the current region. */
  vmm->vmm_addr += vmm->vmm_size;

  return true;
}

int
xnd_vm_region_protect (struct xnd_vm_region *region, bool set_max,
                       vm_prot_t prot)
{
  kern_return_t kr;

  kr = _vm_protect (region->addr, region->size, set_max, prot);
  if (kr != KERN_SUCCESS)
    {
      MACH_VM_ERROR ("mach_vm_protect", kr, region);
      return -1;
    }

  return 0;
}

int
xnd_vm_region_inherit (struct xnd_vm_region *region,
                       vm_inherit_t inherit)
{
  kern_return_t kr;

  kr = _vm_inherit (region->addr, region->size, inherit);
  if (kr != KERN_SUCCESS)
    {
      MACH_VM_ERROR ("mach_vm_inherit", kr, region);
      return -1;
    }

  return 0;
}

int
xnd_vm_region_behavior_set (struct xnd_vm_region *region,
                            vm_behavior_t behavior)
{
  kern_return_t kr;

  kr = _vm_behavior_set (region->addr, region->size, behavior);
  if (kr != KERN_SUCCESS)
    {
      MACH_VM_ERROR ("mach_vm_behavior_set", kr, region);
      return -1;
    }

  return 0;
}

int
xnd_vm_page_protect (struct xnd_vm_page *page, bool set_max,
                     vm_prot_t prot)
{
  kern_return_t kr;

  kr = _vm_protect (page->addr, VM_PAGE_SIZE, set_max, prot);
  if (kr != KERN_SUCCESS)
    {
      MACH_VM_ERROR ("mach_vm_protect", kr, page);
      return -1;
    }

  return 0;
}

int
xnd_vm_page_inherit (struct xnd_vm_page *page, vm_inherit_t inherit)
{
  kern_return_t kr;

  kr = _vm_inherit (page->addr, VM_PAGE_SIZE, inherit);
  if (kr != KERN_SUCCESS)
    {
      MACH_VM_ERROR ("mach_vm_inherit", kr, page);
      return -1;
    }

  return 0;
}

int
xnd_vm_page_behavior_set (struct xnd_vm_page *page, vm_behavior_t behavior)
{
  kern_return_t kr;

  kr = _vm_behavior_set (page->addr, VM_PAGE_SIZE, behavior);
  if (kr != KERN_SUCCESS)
    {
      MACH_VM_ERROR ("mach_vm_behavior_set", kr, page);
      return -1;
    }

  return 0;
}

const char *
vm_page_string (struct xnd_vm_page *page)
{
  xnd_snprintf (vm_error_buf, sizeof (vm_error_buf),
                "0x%llx-0x%llx %llu\n",
                page->addr, page->addr + VM_PAGE_SIZE, VM_PAGE_SIZE);

  return vm_error_buf;
}

const char *
vm_region_string (struct xnd_vm_region *region)
{
  xnd_snprintf (vm_error_buf, sizeof (vm_error_buf),
                "0x%llx-0x%llx %llu %s/%s\n",
                region->addr, region->addr + region->size,
                region->size, VM_PROT_STRING (region->prot),
                VM_PROT_STRING (region->max_prot));

  return vm_error_buf;
}

const char *
vm_prot_string (vm_prot_t prot)
{
  /* VM_PROT_NONE = 0x0
     VM_PROT_READ = 0x1
     VM_PROT_WRITE = 0x2
     VM_PROT_EXECUTE = 0x4 */
  static const char *vm_prot_str_list[] =
    {
      [VM_PROT_NONE] = "---",                    /* 0b000 = 0 */
      [VM_PROT_READ] = "r--",                    /* 0b001 = 1 */
      [VM_PROT_WRITE] = "-w-",                   /* 0b010 = 2 */
      [VM_PROT_READ | VM_PROT_WRITE] = "rw-",    /* 0b011 = 3 */
      [VM_PROT_EXECUTE] = "--x",                 /* 0b100 = 4 */
      [VM_PROT_READ | VM_PROT_EXECUTE] = "r-x",  /* 0b101 = 5 */
      [VM_PROT_WRITE | VM_PROT_EXECUTE] = "-wx", /* 0b110 = 6 */
      [VM_PROT_ALL] = "rwx",                     /* 0b111 = 7 */
    };

  return prot >= VM_PROT_NONE && prot <= VM_PROT_ALL
    ? vm_prot_str_list[prot] : NULL;
}

const char *
vm_inherit_string (vm_inherit_t inherit)
{
  /* VM_INHERIT_SHARE = 0
     VM_INHERIT_COPY = 1
     VM_INHERIT_NONE = 2
     VM_INHERIT_DONATE_COPY = 3 */
  static const char *vm_inherit_str_list[] =
    {
      [VM_INHERIT_SHARE] = "VM_INHERIT_SHARE",
      [VM_INHERIT_COPY] = "VM_INHERIT_COPY",
      [VM_INHERIT_NONE] = "VM_INHERIT_NONE",
      [VM_INHERIT_DONATE_COPY] = "VM_INHERIT_DONATE_COPY",
    };

  return inherit >= VM_INHERIT_SHARE && inherit <= VM_INHERIT_DONATE_COPY
    ? vm_inherit_str_list[inherit] : NULL;
}

void
xnd_vm_region_error (const char *msg, const char *err,
                     struct xnd_vm_region *region)
{
  err != NULL
    ? xnd_error ("%s: %s (%s)\n", msg, err, vm_region_string (region))
    : xnd_error ("%s (%s)\n", msg, vm_region_string (region));
}

void
xnd_vm_page_error (const char *msg, const char *err,
                   struct xnd_vm_page *page)
{
  err != NULL
    ? xnd_error ("%s: %s (%s)\n", msg, err, vm_page_string (page))
    : xnd_error ("%s (%s)\n", msg, vm_page_string (page));
}
