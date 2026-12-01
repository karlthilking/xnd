/* vm-checkpoint.h */
#ifndef XND_VM_CHECKPOINT_H
#define XND_VM_CHECKPOINT_H

#include "xnd/xnd.h"
#include "vm-common.h"
#include "ckptfile.h"
#include "common/compiler.h"

struct xnd_vm_range
{
  mach_vm_address_t addr;
  mach_vm_size_t size;
};

__BEGIN_DECLS

bool xnd_vm_next_ckpt_region (struct xnd_vm_map *, struct xnd_vm_region *);

enum xnd_ckpt_entry *xnd_vm_entry_buf_alloc (size_t);
enum xnd_ckpt_entry *xnd_vm_entry_buf_realloc (size_t);
void xnd_vm_entry_buf_free (void);

struct xnd_vm_region *xnd_vm_region_buf_alloc (size_t);
struct xnd_vm_region *xnd_vm_region_buf_realloc (size_t);
void xnd_vm_region_buf_free (void);

__END_DECLS

#endif /* XND_VM_CHECKPOINT_H */
