/* wq_wrappers.h */
#ifndef WQ_WRAPPERS_H
#define WQ_WRAPPERS_H

#include "xnd/xnd.h"
#include "xnd/workqueue-defs.h"
#include "xnd/kevent-defs.h"
#include <pthread.h>
#include <sys/qos.h>
#include <pthread/qos.h>

#ifndef TRACE_WORKQUEUE
# define TRACE_WORKQUEUE 0
#endif

#if TRACE_WORKQUEUE

/* For kevent and workloop threads, arg2 is the event list and arg3 is
   the number of events; arg4 is unused. For normal worker threads, all
   arguments, apart from the opcode are unused. */
# define trace_workq_thread_return(op, events, nevents)         \
  ((void)                                                       \
   ((op) == WQOPS_THREAD_RETURN                                 \
    ? xnd_printf ("%p: __workq_kernreturn (%s, 0x0, 0, 0)\n",   \
                  (void *) pthread_self (), wqops_string (op))  \
    : xnd_printf ("%p: __workq_kernreturn (%s, %p, %d, 0)\n",   \
                  (void *) pthread_self (), wqops_string (op),  \
                  events, nevents)))

/* arg3 = number of threads requested, arg3 = priority for threads
   as a pthread_priority_t value (unsigned long) */
# define trace_workq_reqthreads(op, reqcount, pp)                 \
  ((void)                                                         \
   xnd_printf ("%p: __workq_kernreturn (%s, 0x0, %d, 0x%lx)\n",   \
               (void *) pthread_self (), wqops_string (op),       \
               reqcount, (pthread_priority_t) (pp)))

#define trace_workq_set_event_mgr_pri(op, pp)                     \
  ((void)                                                         \
   xnd_printf ("%p: __workq_kernreturn (%s, 0x0, 0x%lx, 0x0)\n",  \
               (void *) pthread_self (), wqops_string (op),       \
               (pthread_priority_t) (pp)))

# define trace_workq_kernreturn(op, arg2, arg3, arg4)       \
  ((void)                                                   \
   xnd_printf ("%p: __workq_kernreturn (%s, %p, %d, %d)\n", \
               (void *) pthread_self (), wqops_string (op), \
               arg2, arg3, arg4))

# define trace_pthread_workqueue_setup(cfg)                       \
  ((void) xnd_printf ("%p: pthread_workqueue_setup (version=%d, " \
                      "flags=%d, queue_serialno_offs=%llu, "      \
                      "queue_label_offs=%llu)\n",                 \
                      (void *) pthread_self (), (cfg)->version,   \
                      (cfg)->flags, (cfg)->queue_serialno_offs,   \
                      (cfg)->queue_label_offs))
#else
# define trace_workq_thread_return(op, events, nevents) ((void) 0)
# define trace_workq_reqthreads(op, reqcount, pp)       ((void) 0)
# define trace_workq_set_event_mgr_pri(op, pp)          ((void) 0)
# define trace_workq_kernreturn(op, arg2, arg3, arg4)   ((void) 0)
# define trace_pthread_workqueue_setup(cfg)             ((void) 0)
#endif

#define WORKQ_CB_ARGS    (pthread_priority_t)
#define KEVENT_CB_ARGS   (void **, int *)
#define WORKLOOP_CB_ARGS (kqueue_id_t *, void **, int *)

#define WORKQ_CB(name)    void (*name) WORKQ_CB_ARGS
#define KEVENT_CB(name)   void (*name) KEVENT_CB_ARGS
#define WORKLOOP_CB(name) void (*name) WORKLOOP_CB_ARGS

/* Entry point for workqueue thread entering userspace */
extern int _pthread_wqthread (pthread_t thread, mach_port_t kport,
                              void *stackbottom, void *events,
                              int flags, int nevents);

extern int pthread_workqueue_setup (struct pthread_workqueue_config *,
                                    size_t);

/* Initialize workqueue with a worker function only */
extern int _pthread_workqueue_init (WORKQ_CB (), int, int);

/* Initialize workqueue with a worker function and kevent function */
extern int _pthread_workqueue_init_with_kevent (WORKQ_CB (), KEVENT_CB (),
                                                int, int);

/* Initialize workqueue with worker, kevent, and workloop function */
extern int _pthread_workqueue_init_with_workloop (WORKQ_CB (),
                                                  KEVENT_CB (),
                                                  WORKLOOP_CB (),
                                                  int, int);
/* Legacy workqueue API */
extern int pthread_workqueue_setdispatch_np (void (*) (int, int, void *));

__BEGIN_DECLS
const char *wqops_string (int);
__END_DECLS

#endif /* WQ_WRAPPERS_H */
