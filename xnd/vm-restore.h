/* vm-restore.h */
#ifndef XND_VM_RESTORE_H
#define XND_VM_RESTORE_H

#include "xnd/xnd.h"
#include "xnd/vm-common.h"
#include "common/compiler.h"

__BEGIN_DECLS

int xnd_vm_restore_region (int, struct xnd_vm_region *);
int xnd_vm_mark_restart_regions (void);

__END_DECLS

#endif /* XND_VM_RESTORE_H */
