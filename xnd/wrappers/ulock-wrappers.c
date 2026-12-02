/* ulock-wrappers.c */
#include <mach/mach.h>

#include "xnd/interpose.h"
#include "xnd/thread_info.h"
#include "xnd/synch/ulock-defs.h"

static int ulock_wait_hook (uint32_t, void *, uint64_t, uint32_t);
static int ulock_wait2_hook (uint32_t, void *, uint64_t, uint64_t, uint64_t);
static int ulock_wake_hook (uint32_t, void *, uint64_t);

/* __ulock_wait timeout is in microseconds; __ulock_wait2 expects
   timeout to be in nanoseconds. */
static int
ulock_wait_hook (uint32_t op, void *addr, uint64_t val, uint32_t timeout)
{
  uint64_t nsec = (uint64_t) timeout * NSEC_PER_USEC;
  return ulock_wait2_hook (op, addr, val, nsec, 0);
}
INTERPOSE (ulock_wait_hook, __ulock_wait);

static int
ulock_wait2_hook (uint32_t op, void *addr, uint64_t val,
                  uint64_t timeout, uint64_t val2)
{
  uint32_t flags;

  if ((op & UL_OPCODE_MASK) == UL_UNFAIR_LOCK)
    {
      flags = (op & UL_FLAGS_MASK);
      op = UL_COMPARE_AND_WAIT | flags;
    }

  return __ulock_wait2 (op, addr, val, timeout, val2);
}
INTERPOSE (ulock_wait2_hook, __ulock_wait2);

static int
ulock_wake_hook (uint32_t op, void *addr, uint64_t val)
{
  uint32_t flags = (op & UL_FLAGS_MASK);

  if ((op & UL_OPCODE_MASK) == UL_UNFAIR_LOCK)
    {
      /* Translate UL_UNFAIR_LOCK to UL_COMPARE_AND_WAIT. Mask off
         ULF_WAKE_ALLOW_NON_OWNER as it can only be used with
         UL_UNFAIR_LOCK. */
      flags &= ~ULF_WAKE_ALLOW_NON_OWNER;
      op = UL_COMPARE_AND_WAIT | flags;
    }
  else if ((flags & ULF_WAKE_THREAD) != 0)
    /* val is the port name of the thread to wake; Translate user
       thread port to kernel thread port. */
    val = (uint64_t) thread_user_to_kern ((mach_port_t) val);

  return __ulock_wake (op, addr, val);
}
INTERPOSE (ulock_wake_hook, __ulock_wake);
