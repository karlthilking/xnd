/* readckpt.h */
#ifndef XND_READCKPT_H
#define XND_READCKPT_H

#include <ucontext.h>

#include "xnd/xnd.h"
#include "xnd/vm-common.h"
#include "xnd/ckptfile.h"
#include "common/compiler.h"

__BEGIN_DECLS

int read_vm_region (int, struct xnd_vm_region *);
int read_context (int, ucontext_t *);
int read_ckpt (int, struct xnd_ckpt_header *, ucontext_t *);

__END_DECLS

#endif /* XND_READCKPT_H */
