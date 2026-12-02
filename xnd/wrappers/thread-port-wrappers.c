/* thread-port-wrappers.c */
#include <mach/mach.h>
#include <stddef.h>

#include "xnd/interpose.h"
#include "xnd/thread_info.h"
#include "xnd/thread-port.h"

extern int __bsdthread_terminate (void *, size_t, mach_port_t, mach_port_t);
extern int __pthread_markcancel (mach_port_t);

/* _pthread_terminate calls __bsdthread_terminate, which will deallocate
   the port name passed by libpthread. Translate the user port in
   __TSD_MACH_THREAD_SELF to the kernel port before calling
   __bsdthread_terminate. */
static int
__bsdthread_terminate_hook (void *freeaddr, size_t freesize,
                            mach_port_t port, mach_port_t sema)
{
  mach_port_t kport;

  kport = tport_tbl_user_to_kern (port);
  if (kport != MACH_PORT_NULL)
    {
      tport_tbl_delete (port);
      port = (kport == MACH_PORT_DEAD ? MACH_PORT_NULL : kport);
    }

  return __bsdthread_terminate (freeaddr, freesize, port, sema);
}
INTERPOSE (__bsdthread_terminate_hook, __bsdthread_terminate);

/* pthread_cancel */
static int
__pthread_markcancel_hook (mach_port_t port)
{
  return __pthread_markcancel (thread_user_to_kern (port));
}
INTERPOSE (__pthread_markcancel_hook, __pthread_markcancel);
