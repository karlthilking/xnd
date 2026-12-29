/* vm-common.h */
#ifndef XND_VM_COMMON_H
#define XND_VM_COMMON_H

#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach/vm_region.h>
#include <mach/vm_statistics.h>
#include <mach/shared_region.h>
#include <mach/vm_prot.h>
#include <mach/vm_inherit.h>
#include <mach/vm_behavior.h>
#include <mach/vm_param.h>

#include "xnd/xnd.h"
#include "common/compiler.h"

struct xnd_vm_map
{
  mach_vm_address_t vmm_addr;
  mach_vm_size_t vmm_size;
  natural_t vmm_depth;
};

struct xnd_vm_region
{
  mach_vm_address_t addr;
  mach_vm_size_t size;
  vm_prot_t prot;
  vm_prot_t max_prot;
  vm_inherit_t inherit;
  vm_behavior_t behavior;
  unsigned char share_mode;
  unsigned int user_tag;
  unsigned int pages_resident;
  unsigned int pages_dirtied;
  unsigned int pages_swapped_out;
  uint8_t dirty_only : 1,
    zero_filled : 1,
    file_backed : 1,
    unused : 5;
};

struct xnd_vm_page
{
  mach_vm_address_t addr; /* absolute address */
  mach_vm_size_t offset;  /* offset from start of region */
};

/* Mach-o zero page, __PAGEZERO */
#define __PAGEZERO_ADDR 0x0000000000000000ull
#define __PAGEZERO_SIZE 0x0000000100000000ull
#define __PAGEZERO_END  (__PAGEZERO_ADDR + __PAGEZERO_SIZE)
/* Evalutes to true if region specified by addr and size is in
   the __PAGEZERO segment */
#define __PAGEZERO_REGION(addr, size) \
  ((addr) >= __PAGEZERO_ADDR && (addr) + (size) <= __PAGEZERO_END)

/* dyld shared cache region */
#define DYLD_SHARED_CACHE_ADDR SHARED_REGION_BASE_ARM64
#define DYLD_SHARED_CACHE_SIZE SHARED_REGION_SIZE_ARM64
#define DYLD_SHARED_CACHE_END \
  (DYLD_SHARED_CACHE_ADDR + DYLD_SHARED_CACHE_SIZE)
/* Evaluates to true if VM region specified by addr and size is
   in dyld's shared cache region */
#define DYLD_SHARED_CACHE_REGION(addr, size) \
  ((addr) >= DYLD_SHARED_CACHE_ADDR \
   && (addr) + (size) <= DYLD_SHARED_CACHE_END)

/* xnd_restart_internal VM definitions
   XND_RESTART_BEHAVIOR_FLAG
    sentinel VM behavior flag used to mark xnd_restart_internal regions
   XND_RESTART_INHERIT_FLAG
    sentinel VM inherit flag used to mark xnd_restart_internal regions */
#define XND_RESTART_BEHAVIOR_FLAG VM_BEHAVIOR_RSEQNTL
#define XND_RESTART_INHERIT_FLAG  VM_INHERIT_NONE

/* xnd-specific user tag for tagging memory regions that should
   be skipped during checkpoint. */
#define XND_VM_USER_TAG 240

/* Evaluates to true if a memory address is located between the
   start and end of a VM range */
#define IN_VM_RANGE(ptr, start, end) \
  ((uintptr_t) (ptr) >= (uintptr_t) (start) \
   && (uintptr_t) (ptr) < (uintptr_t) (end))

/* Returns true if it is safe to only save/restore dirty pages from the
   given region, in order to optimize checkpoint file size. */
static inline bool
dirty_page_only_p (struct xnd_vm_region *region)
{
  /* dyld shared cache regions will be mapped by dyld when the restart
     program is loaded, so only dirty pages need to be restored. */
  if (DYLD_SHARED_CACHE_REGION (region->addr, region->size))
    return true;

  if (region->user_tag == VM_MEMORY_REALLOC)
    return true;

  /* Non-dirty pages in libmalloc arena regions can come back as
     zero-filled memory on restart. */
  if (region->user_tag == VM_MEMORY_MALLOC_NANO
      || region->user_tag == VM_MEMORY_MALLOC_TINY
      || region->user_tag == VM_MEMORY_MALLOC_SMALL
      || region->user_tag == VM_MEMORY_MALLOC_MEDIUM
      || region->user_tag == VM_MEMORY_MALLOC_LARGE
      || region->user_tag == VM_MEMORY_MALLOC_LARGE_REUSABLE
      || region->user_tag == VM_MEMORY_MALLOC_LARGE_REUSED
      || region->user_tag == VM_MEMORY_MALLOC_HUGE)
    return true;

  /* For libmalloc memory regions used for metadata/bookkeeping, it is
     only necessary to restore dirty pages as long as the region
     writable. */
  if (region->user_tag == VM_MEMORY_MALLOC
      && (region->prot & VM_PROT_WRITE) != 0)
    return true;

  /* Only dirty pages need to be restored for anonymous, user-allocated
     memory regions (from mmap, mach_vm_allocate, etc.).

     region->file_backed == 0 --> anonymous
     region->user_tag == VM_MEMORY_DEFAULT --> user allocation
     (region->prot & VM_PROT_WRITE) != 0 --> writable */
  if (region->file_backed == 0 && region->user_tag == 0
      && (region->prot & VM_PROT_WRITE) != 0)
    return true;

  return false;
}

/* Returns true if the region is zero-filled, including guard regions. */
static inline bool
zerofill_region_p (struct xnd_vm_region *region)
{
  /* Any region with no data in memory, no data swapped out, and no
     data on-disk from a backing file can only be zerofill. */
  return region->file_backed == 0 && region->pages_resident == 0
    && region->pages_swapped_out == 0;
}

/* Exported symbol specifying the architecture-specific page size
   for the current process. */
extern vm_size_t vm_page_size;
#undef VM_PAGE_SIZE
#define VM_PAGE_SIZE ((mach_vm_size_t) vm_page_size)

/* User tag for libmalloc's deferred reclaim ring */
#ifndef VM_MEMORY_VM_RECLAIM
# define VM_MEMORY_VM_RECLAIM 22
#endif

#define xnd_vm_map_init(vmm)                    \
  ((void)                                       \
   ({                                           \
     struct xnd_vm_map *__vmm = (vmm);          \
     __vmm->vmm_addr = 0;                       \
     __vmm->vmm_size = 0;                       \
     __vmm->vmm_depth = 0;                      \
   }))

/* Fill in struct xnd_vm_region with Mach's vm_region_submap_info_64
   (current and maximum protection, inheritance, behavior flags,
   share mode, user tag, count of dirty and swapped pages)*/
static inline void
vm_region_from_submap_info (const struct vm_region_submap_info_64 *info,
                            struct xnd_vm_region *region)
{
  region->prot = info->protection;
  region->max_prot = info->max_protection;
  region->inherit = info->inheritance;
  region->behavior = info->behavior;
  region->share_mode = info->share_mode;
  region->user_tag = info->user_tag;

  region->pages_resident = info->pages_resident;
  region->pages_dirtied = info->pages_dirtied;
  region->pages_swapped_out = info->pages_swapped_out;

  region->file_backed = info->external_pager != 0;
  /* Depends on pages_resident, pages_swapped_out, and file_backed
     being set, so zero_filled must be computed after the dependent
     fields have been initialized. */
  region->zero_filled = zerofill_region_p (region);
}

#define VM_PROT_STRING    vm_prot_string
#define VM_INHERIT_STRING vm_inherit_string

#define __XND_VM_ERROR(s)                                       \
  _Generic ((s),                                                \
            struct xnd_vm_region *: xnd_vm_region_error,        \
            const struct xnd_vm_region *: xnd_vm_region_error,  \
            struct xnd_vm_page *: xnd_vm_page_error,            \
            const struct xnd_vm_page *: xnd_vm_page_error)

#define MACH_VM_ERROR(msg, kr, s) \
  __XND_VM_ERROR (s) ((msg), mach_error_string (kr), (s))
#define POSIX_VM_ERROR(msg, errnum, s) \
  __XND_VM_ERROR (s) ((msg), strerror (errnum), (s))
#define XND_VM_ERROR(msg, s) \
  __XND_VM_ERROR (s) ((msg), NULL, (s))

__BEGIN_DECLS

bool xnd_vm_next_region (struct xnd_vm_map *, struct xnd_vm_region *);

int xnd_vm_region_protect (struct xnd_vm_region *, bool, vm_prot_t);
int xnd_vm_region_inherit (struct xnd_vm_region *, vm_inherit_t);
int xnd_vm_region_behavior_set (struct xnd_vm_region *, vm_behavior_t);

int xnd_vm_page_protect (struct xnd_vm_page *, bool, vm_prot_t);
int xnd_vm_page_inherit (struct xnd_vm_page *, vm_inherit_t);
int xnd_vm_page_behavior_set (struct xnd_vm_page *, vm_behavior_t);

const char *vm_page_string (struct xnd_vm_page *);
const char *vm_region_string (struct xnd_vm_region *);
const char *vm_prot_string (vm_prot_t);
const char *vm_inherit_string (vm_inherit_t);

void xnd_vm_region_error (const char *, const char *,
                          struct xnd_vm_region *) __cold;
void xnd_vm_page_error (const char *, const char *,
                        struct xnd_vm_page *) __cold;

__END_DECLS

#endif /* XND_VM_COMMON_H */
