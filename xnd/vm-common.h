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
  unsigned int pages_dirtied;
  unsigned int pages_swapped_out;
  bool dirty_only;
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
   XND_RESTART_VM_USER_TAG
    user_tag specified when mapping xnd_restart_internal's stack
   XND_RESTART_BEHAVIOR_FLAG
    sentinel VM behavior flag used to mark xnd_restart_internal regions
   XND_RESTART_INHERIT_FLAG
    sentinel VM inherit flag used to mark xnd_restart_internal regions */
#define XND_RESTART_VM_USER_TAG   240
#define XND_RESTART_BEHAVIOR_FLAG VM_BEHAVIOR_RSEQNTL
#define XND_RESTART_INHERIT_FLAG  VM_INHERIT_NONE

/* xnd_checkpoint buffer region user tag; Used to identify regions
   allocated by xnd_checkpoint as buffers for xnd_ckpt_entry's or
   xnd_vm_region's before writing the checkpoint file. */
#define XND_CKPT_BUF_USER_TAG 241

/* Evaluates to true if a memory address is located between the
   start and end of a VM range */
#define IN_VM_RANGE(ptr, start, end) \
  ((uintptr_t) (ptr) >= (uintptr_t) (start) \
   && (uintptr_t) (ptr) < (uintptr_t) (end))

/* TODO: change users of ONLY_{SAVE,RESTORE}_DIRTY_PAGES to use
   DIRTY_PAGE_ONLY_P */
/* Evalutes to true if saving/restoring only dirty pages for the
   given VM region should be considered. This includes regions in
   the dyld shared cache and libmalloc arena regions. */
#define DIRTY_PAGE_ONLY_P(region)                               \
  ((bool)                                                       \
   ({                                                           \
     struct xnd_vm_region *__region = (region);                 \
     DYLD_SHARED_CACHE_REGION (__region->addr, __region->size)  \
       || __region->user_tag == VM_MEMORY_MALLOC_NANO           \
       || __region->user_tag == VM_MEMORY_MALLOC_TINY           \
       || __region->user_tag == VM_MEMORY_MALLOC_SMALL          \
       || __region->user_tag == VM_MEMORY_MALLOC_MEDIUM         \
       || __region->user_tag == VM_MEMORY_MALLOC_LARGE;         \
   }))
#define ONLY_SAVE_DIRTY_PAGES    DIRTY_PAGE_ONLY_P
#define ONLY_RESTORE_DIRTY_PAGES DIRTY_PAGE_ONLY_P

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
#define vm_region_from_submap_info(info, region)              \
  ((void)                                                     \
   ({                                                         \
     struct vm_region_submap_info_64 *__info = (info);        \
     struct xnd_vm_region *__region = (region);               \
     __region->prot = __info->protection;                     \
     __region->max_prot = __info->max_protection;             \
     __region->inherit = __info->inheritance;                 \
     __region->behavior = __info->behavior;                   \
     __region->share_mode = __info->share_mode;               \
     __region->user_tag = __info->user_tag;                   \
     __region->pages_dirtied = __info->pages_dirtied;         \
     __region->pages_swapped_out = __info->pages_swapped_out; \
   }))

#define VM_PROT_STRING    vm_prot_string
#define VM_INHERIT_STRING vm_inherit_string

#define __XND_VM_ERROR(s)                                     \
  _Generic ((s),                                              \
            struct xnd_vm_region *: xnd_vm_region_error,      \
            struct xnd_vm_page *: xnd_vm_page_error)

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
