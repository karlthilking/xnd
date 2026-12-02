/* thread_info.h */
#ifndef XND_THREAD_INFO_H
#define XND_THREAD_INFO_H

#include <mach/mach.h>
#include <ucontext.h>
#include <stdbool.h>
#include <signal.h>
#include <pthread.h>
#include <signal.h>
#include <sys/queue.h>

#include "xnd.h"
#include "xnd_lib.h"
#include "platform/signal.h"
#include "common/time.h"

extern void pthread_yield_np (void);
extern int __bsdthread_ctl (uintptr_t, uintptr_t, uintptr_t, uintptr_t);
extern int __pthread_workqueue_setkill (int);
extern int _pthread_workqueue_allow_send_signals (int);

enum thread_state
{
  TS_EMBRYO,     /* uninitialized thread */
  TS_RUNNABLE,   /* mostly initialized, but synchronizing with
                    creator/parent thread */
  TS_RUNNING,    /* initialized and running */
  TS_ZOMBIE,     /* was exiting, possibly a zombie now */
  TS_RECLAIMED,  /* joined or cancelled, all resources for
                    this thread can be freed */
  TS_ATFORK,     /* running atfork handlers */
  TS_SIGNALED,   /* signaled by checkpoint thread */
  TS_SUSPENDING, /* saving state in signal handler before suspension */
  TS_SUSPENDED,  /* fully suspended in signal handler */
  TS_UNSAFE,     /* shouldn't be interrupted by a checkpoint
                    until done with current critical section */
  TS_WQIDLE,     /* workqueue thread parked in the kernel */
};

struct thread_info
{
  /* Thread identity */
  pthread_t ti_self;
  mach_port_t ti_uport; /* userspace/virtual thread port */
  mach_port_t ti_kport; /* kernel thread port */
  uint64_t ti_tid;

  void *(*ti_start) (void *);
  void *ti_arg;

  /* Current execution context/state */
  enum thread_state ti_state;
  uint16_t ti_depth;
  uint16_t ti_refcnt;

  /* ti_wq_thread:
      Set to non-zero for all workqueue threads
     ti_wq_free:
      Indicates an unclaimed thread struct for a restored workqueue
      thread after restart
     ti_wq_type:
      One of (WQ_THREAD_WORKER, WQ_THREAD_KEVENT, WQ_THREAD_WORKLOOP)
      (defined in workq.h); set when the workqueue thread enters its
      callback function and changed from WQ_THREAD_KEVENT to
      WQ_THREAD_WORKER if the kevent thread unbinds; this value is only
      valid for the duration of the callback function and can change
      between schedules
     ti_wq_bucket:
      The kevent QoS bucket (thread QoS or WQ_BUCKET_MANAGER, defined in
      workq.h) from the priority passed to the callback function; it is
      not changed by pthread_set_qos_class_self_np
     ti_ckpt_thread:
      Set to non-zero for the checkpoint thread only

      ti_wq_free is protected by the thread list lock during restart. All
      other fields are only written by the owner thread. */
  uint8_t ti_wq_thread : 1,
    ti_wq_free : 1,
    ti_wq_type : 2,
    ti_wq_bucket : 3,
    ti_ckpt_thread : 1;

  /*
   * pthread_join context, ti_joinable is accessed atomically,
   * ti_joiner is protected by ti_lock.
   */
  bool ti_joinable;
  struct thread_info *ti_joiner;

  /* Saved user context */
  ucontext_t ti_uctx;

  /* Thread signal state
   ti_sigstk:  alternate signal stack information
   ti_sigmask: signal mask
   ti_siglist: pending signal set
   ti_sigcnt:  count of signals caught (excludes checkpoint signal) */
  stack_t ti_sigstk;
  sigset_t ti_sigmask;
  sigset_t ti_siglist;
  uint32_t ti_sigcnt;

  /* TLS related or TSD-relative fields */
  uintptr_t ti_tsdbase;
  struct __darwin_pthread_handler_rec *ti_cleanup;

  pthread_mutex_t ti_lock;
  pthread_cond_t ti_cond;
  TAILQ_ENTRY (thread_info) ti_entry;
};

TAILQ_HEAD (thread_list, thread_info);

void thread_list_init (void);
void thread_list_destroy (void);
void thread_list_acquire (void);
void thread_list_release (void);
void thread_list_add_self (struct thread_info *);
struct thread_info *thread_list_first (void);

/* Iterate over the thread list; the caller must hold the thread list
   lock (thread_list_acquire) */
#define THREAD_LIST_FOREACH(t)                                          \
  for ((t) = thread_list_first (); (t) != NULL;                         \
       (t) = TAILQ_NEXT ((t), ti_entry))

void thread_list_atfork_prepare (void);
void thread_list_atfork_child (void);
void thread_list_atfork_parent (void);
void thread_list_atfork_failed (void);

void *thread_start (void *) __noreturn;
void *thread_restart (void *) __noreturn;
void thread_reap (struct thread_info *);
void thread_exit (void *) __noreturn;
void thread_sighandler (int, siginfo_t *, void *);

struct thread_info *thread_init (void *(*) (void *), void *);
struct thread_info *thread_self (void);
struct thread_info *thread_from_pthread_acquire_ref (pthread_t);

mach_port_t thread_user_to_kern (mach_port_t);

const char *const thread_state_string (enum thread_state) __cold;

/*
 * unsafe_enter_internal
 *  Try performing cmpxchg from TS_RUNNING to TS_UNSAFE in order to
 *  prevent a checkpoint during a critical section.
 *
 *  unsafe_enter_internal returns true if the cmpxchg succeeded before
 *  the next checkpoint. If the cmpxchg did not succeed until after
 *  restarting or resuming after a checkpoint, false is returned.
 */
static inline bool
unsafe_enter_internal (struct thread_info *t)
{
  enum thread_state state;
  uint64_t epoch = READ_ONCE (xnd_epoch);

  state = xnd_atomic_load_relaxed (&t->ti_state);
  if ((t->ti_depth++ == 0) && (state != TS_EMBRYO))
    {
      xnd_assert (state == TS_RUNNING || state == TS_SIGNALED);
      xnd_atomic_cmpxchg_spin_acquire (&t->ti_state,
                                       TS_RUNNING, TS_UNSAFE);
    }

  return (READ_ONCE (xnd_epoch) == epoch);
}

static inline void
unsafe_exit_internal (struct thread_info *t)
{
  enum thread_state state;

  state = xnd_atomic_load_relaxed (&t->ti_state);
  if ((--t->ti_depth == 0) && (state != TS_EMBRYO))
    {
      state = xnd_atomic_xchg_release (&t->ti_state, TS_RUNNING);
      if (__xnd_unlikely (state != TS_UNSAFE))
        xnd_panic ("unexpected state: %s\n", thread_state_string (state));
    }
}

#define thread_unsafe_enter(t)                   \
  ({                                             \
    bool __r = true;                             \
    struct thread_info *__t = (t);               \
    xnd_compiler_barrier_acquire ();             \
    if (__t != NULL && __t->ti_ckpt_thread == 0) \
      __r = unsafe_enter_internal (__t);         \
    xnd_compiler_barrier_release ();             \
    __r;                                         \
  })

#define thread_unsafe_exit(t)                      \
  do                                               \
    {                                              \
      struct thread_info *__t = (t);               \
      xnd_compiler_barrier_acquire ();             \
      if (__t != NULL && __t->ti_ckpt_thread == 0) \
        unsafe_exit_internal (__t);                \
      xnd_compiler_barrier_release ();             \
    }                                              \
  while (0)

#define unsafe_enter() thread_unsafe_enter (thread_self ())
#define unsafe_exit()  thread_unsafe_exit (thread_self ())

#endif /* XND_THREAD_INFO_H  */
