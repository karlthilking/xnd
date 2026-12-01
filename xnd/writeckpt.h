/* writeckpt.h */
#ifndef XND_WRITECKPT_H
#define XND_WRITECKPT_H

#include <ucontext.h>

#include "xnd/xnd.h"
#include "xnd/vm-common.h"
#include "xnd/ckptfile.h"
#include "common/compiler.h"

__BEGIN_DECLS

int write_vm_region (int, struct xnd_vm_region *);
int write_context (int, ucontext_t *);
int write_ckpt (struct xnd_ckpt_header *, enum xnd_ckpt_entry *,
                struct xnd_vm_region *, ucontext_t *);

__END_DECLS

#endif /* XND_WRITECKPT_H */
