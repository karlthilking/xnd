/* workq.h */
#ifndef XND_WORKQ_H
#define XND_WORKQ_H

#include "xnd/xnd.h"
#include "thread_info.h"
#include "common/time.h"
#include "synch/xnd-sem.h"
#include "synch/xnd-ulock.h"
#include "wrappers/wq_wrappers.h"
#include "kevent-defs.h"
#include "workqueue-defs.h"

extern int __pthread_workqueue_setkill (int);
extern int _pthread_workqueue_allow_send_signals (int);

#ifndef TRACE_WORKQUEUE
# define TRACE_WORKQUEUE 0
#endif

#if TRACE_WORKQUEUE
# define trace_workq_thread_start(t)                            \
  ((void) xnd_printf ("%s: pthread=%p, kport=%u, tid=%llu\n",   \
                      __func__, (void *) (t)->ti_self,          \
                      (t)->ti_kport, (t)->ti_tid))
#else
# define trace_workq_thread_start(t)
#endif

#define workq_sysctl(type, name)                            \
  ({                                                        \
    int __ret;                                              \
    type __val;                                             \
    size_t __len = sizeof (__val);                          \
    __ret = sysctlbyname ((name), &__val, &__len, NULL, 0); \
    if (__xnd_unlikely (__ret == -1))                       \
      xnd_panic ("sysctlbyname: %s\n", strerror (errno));   \
    __val;                                                  \
  })

/* get the maximum number of workqueue threads created by the kernel
   when workqueue threads are requested as overcommit */
#define workq_max_threads() \
  workq_sysctl (uint32_t, "kern.wq_max_threads")

/* get the maximum number of workqueue threads created by the kernel
   when workqueue threads are requested without the overcommit flag */
#define workq_max_constrained_threads() \
  workq_sysctl (uint32_t, "kern.wq_max_constrained_threads")

/* get the maximum number of cooperative workqueue threads that the
   kernel will create (number of logical cpus) */
#define workq_max_cooperative_threads() \
  workq_sysctl (uint32_t, "hw.logicalcpu_max")

/* The workqueue gate (wq_gate) synchronizes access to shared workqueue
   state. During normal execution, the gate is open. When a checkpoint
   is pending, WQ_GATE_CLOSED is set. The top bit (31) indicates whether
   the gate is open or closed, while the low bits (30-0) indicate the
   count of threads inside the gate. */
#define WQ_GATE_OPEN				0x00000000u
#define WQ_GATE_CLOSED			0x80000000u
#define WQ_GATE_FLAGS_MASK	0x80000000u
#define WQ_GATE_COUNT_MASK	0x7FFFFFFFu

/* v is the value read via after an atomic load of the value stored in
   the workqueue gate; the workqueue gate's value is always accessed
   atomically */
#define _wq_gate_open(v) 		(((v) & WQ_GATE_FLAGS_MASK) == WQ_GATE_OPEN)
#define _wq_gate_closed(v) 	(((v) & WQ_GATE_FLAGS_MASK) == WQ_GATE_CLOSED)
#define _wq_gate_count(v)		((v) & WQ_GATE_COUNT_MASK)

#define WQ_GATE_ULOCK_OP (UL_COMPARE_AND_WAIT | ULF_NO_ERRNO)

/* Thread requests kinds: constrained, overcommit, cooperative */
#define WQ_TR_KIND_CONSTRAINED 	0u
#define WQ_TR_KIND_OVERCOMMIT		1u
#define WQ_TR_KIND_COOPERATIVE	2u
#define WQ_TR_KIND_COUNT				3u

/* WQ_TR_QOS_COUNT excludes THREAD_QOS_UNSPECIFIED
   (a request with THREAD_QOS_UNSPECIFIED is rejected with EINVAL) */
#define WQ_TR_QOS_COUNT			(THREAD_QOS_LAST - 1)
#define WQ_TR_BUCKET_COUNT	(WQ_TR_KIND_COUNT * WQ_TR_QOS_COUNT)

#define WQ_SETUP     	0x0001
#define WQ_SUSPENDING	0x0002
#define WQ_RESTORING 	0x0004

struct workq_gate
{
  /* Gate value; Contains flags (WQ_GATE_OPEN or WQ_GATE_CLOSED) and
     counts the number of threads in the gate. */
  uint32_t wg_val;

  /* Count of gate waiters at each combination of request kind (constrained,
     cooperative, or overcommit) and QoS, so it can be compared against
     wq_tr_active. */
  uint32_t wg_waiters[WQ_TR_BUCKET_COUNT];

  /* Counts for kevent and workloop gate waiters; wg_waiters only counts
     regular workers. */
  uint32_t wg_kev_nwaiters;
  uint32_t wg_wlp_nwaiters;

  /* Kernel thread port of the checkpoint thread; set when the checkpoint
     thread waits for all workqueue threads to exit the gate. */
  mach_port_t wg_wake_port;
};

struct workqueue
{
  struct workq_dispatch_config wq_cfg;
  struct xnd_ulock wq_lock;

  /* Pointer to the workqueue's default kqueue; workq.c treats it as
     opaque, but the pointer is used when calling into kevent.c. */
  struct xnd_kqueue *wq_kqueue;

  uint32_t wq_flags;
  struct workq_gate wq_gate;

  /* workq sysctl variables
     kern.wq_max_threads
     kern.wq_max_constrained_threads */
  uint32_t wq_max_threads;
  uint32_t wq_max_constrained_threads;

  /* wq_tr_active: Count of posted thread requests that have not yet been
     consumed by a workqueue thread arriving in userspace (and past the
     workqueue gate).

     wq_tr_replay: Thread requests to replay after restore; copied from
     wq_tr_active during restore. */
  uint32_t wq_tr_active[WQ_TR_BUCKET_COUNT];
  uint32_t wq_tr_replay[WQ_TR_BUCKET_COUNT];

  /* Event manager priority set by the most recent __workq_kernreturn
     with WQOPS_SET_EVENT_MANAGER_PRIORITY (or -1 if the event manager
     priority was never set) */
  int wq_mgr_pri;

  /* Unique ident for filter = EVFILT_USER used to restore kevent
   threads by firing the event. Each restored kevent thread posts
   to wq_sem_kevent_restore once it has claimed its thread struct. */
  uint64_t wq_kevent_restore_ident;
  struct xnd_sem wq_sem_kevent_restore;
};

struct workq_info
{
  uint32_t wq_nthreads;   /* total number of workqueue threads */
  uint32_t wq_nactive;    /* pwq_runthreads */
  uint32_t wq_nscheduled; /* pwq_runthreads + pwq_blockedthreads */
  uint32_t wq_nsuspended; /* threads suspended in thread_sighandler */
  uint32_t wq_nwaiters;   /* threads waiting in workq_gate_enter */

  /* wq_state: Copied from pwq_state in struct proc_workqueueinfo
     WQ_EXCEEDED_CONSTRAINED_THREAD_LIMIT:
     - wq_contrained_threads_scheduled >= kern.wq_max_constrained_threads
     WQ_EXCEEDED_TOTAL_THREAD_LIMIT:
     - wq_nthreads >= kern.wq_max_threads
     WQ_EXCEEDED_COOPERATIVE_THREAD_LIMIT:
     - wq has scheduled up to the cooperative limit and there is still
     additional pending cooperative requests
     WQ_EXCEEDED_ACTIVE_CONSTRAINED_THREAD_LIMIT:
     - wq has pending constrained thread requests but has exceeded the
     active thread limit */
  uint32_t wq_state;
};

/* Timeout for workq_preckpt. */
#ifndef WQ_PRECKPT_TIMEOUT
# define WQ_PRECKPT_TIMEOUT (1500 * NSEC_PER_MSEC)
#endif

/* How long restore waits for each kevent thread (nanoseconds) */
#define WQ_KEVENT_RESTORE_TIMEOUT (5 * NSEC_PER_SEC)

/* The event manager priority has not been set with
   __workq_kernreturn (WQOPS_SET_EVENT_MANAGER_PRIORITY, ...) */
#define WQ_EVENT_MGR_PRI_UNSPECIFIED (-1)

/* Workqueue thread type (worker, kevent thread, workloop thread) passed
   to workq_thread_prepare */
#define WQ_THREAD_WORKER 		0u
#define WQ_THREAD_KEVENT		1u
#define WQ_THREAD_WORKLOOP	2u

/* ti_wq_bucket of a kevent thread bound to the event manager bucket;
   every other bucket is the thread QoS of the callback's priority */
#define WQ_BUCKET_MANAGER	THREAD_QOS_LAST

void workq_thread_prepare (uint8_t, pthread_priority_t,
                           const struct kevent_qos_s *, int);
void workq_thread_exit_hook (struct thread_info *);

int workq_setup_hook (struct pthread_workqueue_config *, size_t);
int workq_reqthreads_hook (int, int, int);
void workq_thread_return_hook (int, void *, int, int) __noreturn;
int workq_set_event_mgr_pri_hook (int);
int workq_kevent_unbind_hook (uintptr_t, uintptr_t, uintptr_t);

void workq_suspend (void);
void workq_resume_after_suspend (void);
void workq_preckpt (void);

void workq_restore (void);
void workq_resume_after_restore (void);

void workq_replay (void);

void workq_free (void);

#endif /* XND_WORKQ_H */
