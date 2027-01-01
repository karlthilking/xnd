/* workq.c */
#include <errno.h>
#include <libproc.h>
#include <pthread.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/proc_info.h>

#include "xnd.h"
#include "workq.h"
#include "kevent.h"
#include "thread_info.h"
#include "tls.h"
#include "wrappers/wq_wrappers.h"
#include "xnd_lib.h"
#include "pid/pid.h"
#include "util/env.h"
#include "util/io.h"
#include "pid/pid_table.h"

static inline thread_qos_t _wq_tr_qos (pthread_priority_t);
static inline uint8_t _wq_tr_kind (pthread_priority_t, bool);
static inline uint8_t _wq_tr_index (thread_qos_t, uint8_t);
static inline thread_qos_t _wq_tr_index_qos (uint8_t);
static inline uint8_t _wq_tr_index_kind (uint8_t);

static inline void workq_threadreq_post (int, pthread_priority_t, bool);
static inline void workq_threadreq_consume (pthread_priority_t);
static void workq_threadreq_replay (void);

static inline void workq_lck_lock (void);
static inline void workq_lck_unlock (void);
static inline void workq_lck_assert_owner (void);

static void workq_reqthreads (int, pthread_priority_t, bool);
static void workq_setup (struct workq_dispatch_config *);
static inline void workq_allow_ckpt_signal (void);
static inline int workq_set_event_mgr_pri (int);
static void workq_worker_restore (void) __noreturn;
static void workq_kevent_thread_restore (struct thread_info *) __noreturn;
static void workq_restore_kevent_threads (void);
static uint32_t workq_mark_free_threads (uint8_t);
static struct thread_info *workq_claim_free_thread (uint8_t);

static inline void _wq_gate_wake_all (struct workq_gate *);
static inline void _wq_gate_wake_thread (struct workq_gate *, mach_port_t);
static inline void _wq_gate_enter (struct workq_gate *);

static void workq_gate_enter (uint8_t, pthread_priority_t);
static void workq_gate_exit (void);
static void workq_gate_close (void);
static void workq_gate_open (void);

static void workq_info_dump (struct workq_info *) __cold;
static void workq_info_proc_info (struct workq_info *);
static bool workq_preckpt_poll_once (struct workq_info *);

/* defined in thread_info.c */
extern pthread_key_t thread_self_key;

static struct workqueue workq =
  {
    .wq_cfg =
    {
      .wdc_version = WORKQ_DISPATCH_CONFIG_VERSION,
      .wdc_flags = 0,
      .wdc_queue_serialno_offs = 0,
      .wdc_queue_label_offs = 0,
    },
    .wq_lock = XND_ULOCK_INITIALIZER,
    .wq_flags = 0,
    .wq_gate = {0},
    .wq_max_threads = 0,
    .wq_max_constrained_threads = 0,
    .wq_tr_active = {0},
    .wq_tr_replay = {0},
    .wq_mgr_pri = WQ_EVENT_MGR_PRI_UNSPECIFIED,
  };

__attribute_const__
static inline thread_qos_t
_wq_tr_qos (pthread_priority_t pp)
{
  return _pthread_priority_thread_qos (pp);
}

/* Returns the kevent bucket from a pthread priority; The manager
   is given a unique bucket because its priority does not have a QoS. */
__attribute_const__
static inline uint8_t
_wq_bucket (pthread_priority_t pp)
{
  return (pp & _PTHREAD_PRIORITY_EVENT_MANAGER_FLAG) != 0
    ? WQ_BUCKET_MANAGER : _pthread_priority_thread_qos (pp);
}

__attribute_const__
static inline uint8_t
_wq_tr_kind (pthread_priority_t pp, bool cooperative)
{
  if (_pthread_priority_is_overcommit (pp))
    return WQ_TR_KIND_OVERCOMMIT;
  if (cooperative)
    return WQ_TR_KIND_COOPERATIVE;

  return WQ_TR_KIND_CONSTRAINED;
}

__attribute_const__
static inline uint8_t
_wq_tr_index (thread_qos_t qos, uint8_t kind)
{
  xnd_assert (qos > 0 && qos < THREAD_QOS_LAST);
  xnd_assert (kind < WQ_TR_KIND_COUNT);
  return (qos - 1) * WQ_TR_KIND_COUNT + kind;
}

__attribute_const__
static inline thread_qos_t
_wq_tr_index_qos (uint8_t index)
{
  xnd_assert (index < WQ_TR_BUCKET_COUNT);
  return (index / WQ_TR_KIND_COUNT) + 1;
}

__attribute_const__
static inline uint8_t
_wq_tr_index_kind (uint8_t index)
{
  xnd_assert (index < WQ_TR_BUCKET_COUNT);
  return index % WQ_TR_KIND_COUNT;
}

static inline void
workq_threadreq_post (int count, pthread_priority_t pp, bool cooperative)
{
  uint32_t *slot;
  uint8_t kind = _wq_tr_kind (pp, cooperative);

  slot = &workq.wq_tr_active[_wq_tr_index (_wq_tr_qos (pp), kind)];
  xnd_atomic_add_relaxed (slot, count);
}

static inline void
workq_threadreq_consume (pthread_priority_t pp)
{
  uint32_t *slot;
  uint8_t kind = _wq_tr_kind (pp, _pthread_priority_is_cooperative (pp));

  slot = &workq.wq_tr_active[_wq_tr_index (_wq_tr_qos (pp), kind)];
  xnd_atomic_dec_relaxed (slot);
}

/* Replay pending thread requests after restart. wq_tr_replay[i] counts
   the number of requests that were posted, but not consumed for a given
   thread qos and request kind. */
static void
workq_threadreq_replay (void)
{
  int ret, op;
  uint8_t kind;
  thread_qos_t qos;
  bool cooperative;
  uint32_t reqcount;
  unsigned long flags;
  pthread_priority_t pp;

  workq_lck_lock ();

  for (uint8_t i = 0; i < WQ_TR_BUCKET_COUNT; i++)
    {
      reqcount = exchange (workq.wq_tr_replay[i], 0);
      if (reqcount == 0)
        /* No pending requests. */
        continue;

      qos = _wq_tr_index_qos (i);
      kind = _wq_tr_index_kind (i);

      /* Determine pthread priority flags and __workq_kernreturn opcode
         from request kind. */
      switch (kind)
        {
        case WQ_TR_KIND_CONSTRAINED:
          flags = 0;
          op = WQOPS_QUEUE_REQTHREADS;
          cooperative = false;
          break;
        case WQ_TR_KIND_OVERCOMMIT:
          flags = _PTHREAD_PRIORITY_OVERCOMMIT_FLAG;
          op = WQOPS_QUEUE_REQTHREADS;
          cooperative = false;
          break;
        case WQ_TR_KIND_COOPERATIVE:
          flags = 0;
          op = WQOPS_QUEUE_REQTHREADS2;
          cooperative = true;
          break;
        default:
          unreachable ();
        }

      pp = _pthread_priority_make_from_thread_qos (qos, 0, flags);
      ret = __workq_kernreturn (op, NULL, reqcount, pp);

      if (ret == 0)
        workq_threadreq_post (reqcount, pp, cooperative);
      else
        xnd_warn ("%s: %s\n", wqops_string (op), strerror (errno));
    }

  workq_lck_unlock ();
}

static inline void
workq_lck_lock (void)
{
  xnd_ulock_lock (&workq.wq_lock);
}

static inline void
workq_lck_unlock (void)
{
  xnd_ulock_unlock (&workq.wq_lock);
}

static inline void
workq_lck_assert_owner (void)
{
  xnd_ulock_assert_owner (&workq.wq_lock);
}

static void
workq_reqthreads (int nthreads, pthread_priority_t pp, bool cooperative)
{
  int op, ret;

  op = (cooperative ? WQOPS_QUEUE_REQTHREADS2 : WQOPS_QUEUE_REQTHREADS);
  ret = __workq_kernreturn (op, NULL, nthreads, (int) pp);

  if (__xnd_unlikely (ret != 0))
    xnd_panic ("Failed to request %d workers: %s\n",
               nthreads, strerror (errno));
}

/* Register workqueue internals with the kernel and prepare the kernel
   before requesting workqueue threads. */
static void
workq_setup (struct workq_dispatch_config *cfg)
{
  int ret;

  ret = __workq_kernreturn (WQOPS_SETUP_DISPATCH, cfg, sizeof (*cfg), 0);
  if (ret != 0)
    {
      xnd_perror ("__workq_kernreturn");
      xnd_abort ();
    }

  if (__workq_open () != 0)
    {
      xnd_perror ("__workq_open");
      xnd_abort ();
    }
}

static inline void
workq_allow_ckpt_signal (void)
{
  int ret;
  sigset_t mask;

  mask = sigmask (env_get_ckpt_signal ());
  ret = __bsdthread_ctl (BSDTHREAD_CTL_WORKQ_ALLOW_SIGMASK, mask, 0, 0);
  if (ret != 0)
    {
      xnd_perror ("__bsdthread_ctl");
      xnd_abort ();
    }
}

static inline int
workq_set_event_mgr_pri (int pri)
{
  return __workq_kernreturn (WQOPS_SET_EVENT_MANAGER_PRIORITY,
                             NULL, pri, 0);
}

static inline void
_wq_gate_wake_all (struct workq_gate *gate)
{
  int err;
  uint32_t op = WQ_GATE_ULOCK_OP | ULF_WAKE_ALL;
  
  do
    {
      err = __ulock_wake (op, &gate->wg_val, 0);
      if (__xnd_unlikely (err < 0))
        {
          if (err != -EINTR && err != -ENOENT)
            {
              xnd_perror ("__ulock_wake");
              xnd_abort ();
            }
        }
    }
  while (__xnd_unlikely (err == -EINTR));
}

static inline void
_wq_gate_wake_thread (struct workq_gate *gate, mach_port_t port)
{
  int err;
  uint32_t op = WQ_GATE_ULOCK_OP | ULF_WAKE_THREAD;

  do
    {
      err = __ulock_wake (op, &gate->wg_val, port);
      if (__xnd_unlikely (err < 0))
        {
          if (err != -EINTR && err != -ENOENT && err != -EALREADY)
            {
              xnd_perror ("__ulock_wake");
              xnd_abort ();
            }
        }
    }
  while (__xnd_unlikely (err == -EINTR));
}

static inline void
_wq_gate_enter (struct workq_gate *gate)
{
  uint32_t val;

  for (;;)
    {
      val = xnd_atomic_load_acquire (&gate->wg_val);
      if (_wq_gate_closed (val))
        {
          /* Block at the gate if it was closed. */
          __ulock_wait (WQ_GATE_ULOCK_OP, &gate->wg_val, val, 0);
          continue;
        }
      /* Try to increment gate value. */
      if (xnd_atomic_cmpxchg_weak_acq_rel (&gate->wg_val, val, val + 1))
        break;
    }
}

static void
workq_gate_enter (uint8_t type, pthread_priority_t pp)
{
  uint8_t kind;
  uint32_t *slot = NULL;
  struct workq_gate *gate = &workq.wq_gate;

  /* Find word to increment/decrement for gate waiter accounting. */
  switch (type)
    {
    case WQ_THREAD_WORKER:
      kind = _wq_tr_kind (pp, _pthread_priority_is_cooperative (pp));
      slot = &gate->wg_waiters[_wq_tr_index (_wq_tr_qos (pp), kind)];
      break;
    case WQ_THREAD_KEVENT:
      slot = &gate->wg_kev_nwaiters;
      break;
    case WQ_THREAD_WORKLOOP:
      slot = &gate->wg_wlp_nwaiters;
      break;
    default:
      unreachable ();
    }

  /* Increment waiter count before _wq_gate_enter. */
  xnd_atomic_inc_relaxed (slot);

  /* Blocks waiting if the gate is closed, otherwise increments the gate
     value and returns. */
  _wq_gate_enter (gate);

  /* Decrement waiter count once through _wq_gate_enter. */
  xnd_atomic_dec_release (slot);
}

static void
workq_gate_exit (void)
{
  uint32_t val;
  mach_port_t port;
  struct workq_gate *gate = &workq.wq_gate;

  /* Load with acquire semantics to guarantee that wg_wake_port holds
     the right thread port if the workq gate is closed. */
  val = xnd_atomic_dec_acq_rel (&gate->wg_val);
  if (_wq_gate_closed (val) && _wq_gate_count (val) == 0)
    {
      /* Wake the gate arbitrator (the checkpoint thread). */
      port = xnd_atomic_load_relaxed (&gate->wg_wake_port);
      _wq_gate_wake_thread (gate, port);
    }
}

static void
workq_gate_close (void)
{
  uint32_t val;
  struct workq_gate *gate = &workq.wq_gate;
  struct thread_info *self = thread_self ();

  /* Store thread port in wake_port and close the gate. */
  xnd_atomic_store_relaxed (&gate->wg_wake_port, self->ti_kport);
  val = xnd_atomic_or_acq_rel (&gate->wg_val, WQ_GATE_CLOSED);

  /* Wait until all threads have exited the gate. */
  while (_wq_gate_count (val) != 0)
    {
      __ulock_wait (WQ_GATE_ULOCK_OP, &gate->wg_val, val, 0);
      val = xnd_atomic_load_acquire (&gate->wg_val);
    }
}

static void
workq_gate_open (void)
{
  struct workq_gate *gate = &workq.wq_gate;

  /* Remove WQ_GATE_CLOSED and wake all waiters. */
  xnd_atomic_and_release (&gate->wg_val, ~WQ_GATE_CLOSED);
  _wq_gate_wake_all (gate);
}

static inline bool
workq_kevent_thread_do_restore (const struct kevent_qos_s *events,
                                int nevents, struct thread_info **self)
{
  bool restore = false;

  /* workq kevent thread restore event is identified by
     <EVFILT_USER, workq.wq_kevent_restore_ident>. The thread struct
     to restore with is pointed to by udata. */
  if (nevents == 1 && events[0].filter == EVFILT_USER
      && events[0].ident == workq.wq_kevent_restore_ident)
    {
      restore = true;
      *self = (struct thread_info *) (uintptr_t) events[0].udata;
    }

  return restore;
}

void
workq_thread_prepare (uint8_t type, pthread_priority_t pp,
                      const struct kevent_qos_s *kevents, int nkevents)
{
  sigset_t mask;
  uint32_t wq_flags;
  struct thread_info *self = NULL;

  /* During restore, workers take the restore path, and so does a
     kevent thread whose event list is exactly the restore event (the
     event is not passed on to libdispatch). Other kevent threads and
     workloop threads wait at the closed gate until restore is done. */
  wq_flags = xnd_atomic_load_acquire (&workq.wq_flags);
  if ((wq_flags & WQ_RESTORING) != 0)
    {
      switch (type)
        {
        case WQ_THREAD_WORKER:
          workq_worker_restore ();
          unreachable ();
        case WQ_THREAD_KEVENT:
          if (workq_kevent_thread_do_restore (kevents, nkevents, &self))
            {
              workq_kevent_thread_restore (self);
              unreachable ();
            }
          break;
        default:
          break;
        }
    }

  xnd_assert ((wq_flags & WQ_SETUP) != 0);

  workq_gate_enter (type, pp);

  self = thread_self ();
  if (__xnd_likely (self != NULL))
    {
      xnd_assert (self->ti_state == TS_WQIDLE);
      xnd_atomic_store_release (&self->ti_state, TS_RUNNING);
      goto out;
    }

  self = thread_init (NULL, NULL);
  self->ti_self = pthread_self ();
  self->ti_uport = self->ti_kport = mach_thread_self ();
  self->ti_tid = __thread_selfid ();

  self->ti_wq_thread = 1;
  self->ti_joinable = false;

  /* Ensure that checkpoint signal is not being masked and enable
     sending signals to the current workqueue thread */
  mask = sigmask (env_get_ckpt_signal ());
  xpthread_sigmask (SIG_UNBLOCK, &mask, NULL);

  xpthread_setspecific (thread_self_key, self);
  thread_list_add_self (self);
  xnd_atomic_store_release (&self->ti_state, TS_RUNNING);

  trace_workq_thread_start (self);

 out:
  /* Store the thread type (worker, kevent, or workloop) and the bucket
     it was given in this thread's thread_info */
  xnd_assert (type <= WQ_THREAD_WORKLOOP);
  self->ti_wq_bucket = _wq_bucket (pp);
  switch ((self->ti_wq_type = type))
    {
    case WQ_THREAD_WORKER:
      /* Consume one thread request indexed by the current thread's
         qos and kind (cooperative, constrained, or overcommit) */
      workq_threadreq_consume (pp);
      break;
    case WQ_THREAD_KEVENT:
      /* Record delivered kevents; knotes for EV_ONESHOT events are
         removed */
      if (nkevents > 0 && kevents != NULL)
        xnd_kqueue_eventlist (workq.wq_kqueue, kevents, nkevents);
      break;
    case WQ_THREAD_WORKLOOP:
      /* TODO */
      {
        static bool warn_once = true;
        if (xnd_atomic_xchg_relaxed (&warn_once, false))
          xnd_warn ("Workloop thread: %p\n", (void *) self->ti_self);
      }
      break;
    default:
      unreachable ();
    }

  workq_gate_exit ();
}

/* Mark the thread structs of workqueue threads of the given type as
   free and return the number marked. Idle workqueue threads were
   already removed from the thread list by restore_threads. */
static uint32_t
workq_mark_free_threads (uint8_t type)
{
  uint32_t count = 0;
  struct thread_info *t;

  thread_list_acquire ();
  THREAD_LIST_FOREACH (t)
    {
      if (t->ti_wq_thread && t->ti_wq_type == type)
        {
          t->ti_wq_free = 1;
          count++;
        }
    }
  thread_list_release ();

  return count;
}

/* Claim a free thread struct of the given type, or return NULL if
   there are none left */
static struct thread_info *
workq_claim_free_thread (uint8_t type)
{
  struct thread_info *t;

  thread_list_acquire ();
  THREAD_LIST_FOREACH (t)
    {
      if (t->ti_wq_thread && t->ti_wq_free && t->ti_wq_type == type)
        {
          t->ti_wq_free = 0;
          break;
        }
    }
  thread_list_release ();

  return t;
}

static void
workq_worker_restore (void)
{
  struct thread_info *self = NULL;

  self = workq_claim_free_thread (WQ_THREAD_WORKER);
  if (__xnd_unlikely (self == NULL))
    {
      xnd_error ("Too many workqueue threads were restored\n");
      xnd_abort ();
    }

  /* Set tsd[thread_self_key] = self before calling thread_restart.
     The kernel passes the thread's pthread descriptor directly to
     _pthread_wqthread when the kernel has the thread exit, so the
     thread_self_key has to be set in the thread's current TLS for
     thread_self_key's destructor to run on exit. */
  xpthread_setspecific (thread_self_key, self);

  thread_restart (self);
  unreachable ();
}

/* The restore event names the thread struct to restore (udata). Claim
   it, then let workq_restore_kevent_threads trigger the next one. */
static void
workq_kevent_thread_restore (struct thread_info *self)
{
  /* Acquire the thread list lock before setting self->ti_wq_free = 0. */
  thread_list_acquire ();

  /* self should have ti_wq_thread = 1, ti_wq_free = 1, and
     ti_wq_type == WQ_THREAD_KEVENT. */
  xnd_assert (self->ti_wq_thread && self->ti_wq_free);
  xnd_assert (self->ti_wq_type == WQ_THREAD_KEVENT);

  self->ti_wq_free = 0;
  thread_list_release ();

  /* Set tsd[thread_self_key] = self (see workq_worker_restore). */
  xpthread_setspecific (thread_self_key, self);

  xnd_sem_post (&workq.wq_sem_kevent_restore);
  thread_restart (self);
  unreachable ();
}

/* The kevent bucket's priority, for a kevent's qos */
static inline pthread_priority_t
workq_bucket_pp (uint8_t bucket)
{
  if (bucket == WQ_BUCKET_MANAGER)
    return _PTHREAD_PRIORITY_EVENT_MANAGER_FLAG;
  return _pthread_priority_make_from_thread_qos (bucket, 0, 0);
}

/* Restore each kevent thread that was bound at the time of
   checkpoint. The thread is bound to the same bucket when restored
   with a one-shot EVFILT_USER event. */
static void
workq_restore_kevent_threads (void)
{
  int ret;
  struct thread_info *t;
  struct kevent_qos_s kev;
  struct xnd_kqueue *kq = workq.wq_kqueue;
  const uint64_t timeout = WQ_KEVENT_RESTORE_TIMEOUT;

  xnd_sem_init (&workq.wq_sem_kevent_restore, 0);

  /* Find unique ident to use with EVFILT_USER to guarantee that the
     restore kevent does not conflict with existing kevents. */
  workq.wq_kevent_restore_ident = xnd_kqueue_unique_ident (kq);

  thread_list_acquire ();
  THREAD_LIST_FOREACH (t)
    {
      if (t->ti_wq_thread == 0 || t->ti_wq_free == 0
          || t->ti_wq_type != WQ_THREAD_KEVENT)
        continue;

      thread_list_release ();
      kev = (struct kevent_qos_s)
        {
          .ident = workq.wq_kevent_restore_ident,
          .filter = EVFILT_USER,
          .flags = EV_ADD | EV_ONESHOT,
          .fflags = NOTE_TRIGGER,
          .qos = (int32_t) workq_bucket_pp (t->ti_wq_bucket),
          .udata = (uint64_t) (uintptr_t) t,
        };

      ret = xnd_kqueue_submit (kq, &kev, 1);
      if (__xnd_unlikely (ret != 0))
        xnd_panic ("Failed to submit kevent restore event\n");

      ret = xnd_sem_timedwait (&workq.wq_sem_kevent_restore, timeout);
      if (__xnd_unlikely (ret != 0))
        {
          xnd_strerror ("Restored kevent thread did not arrive", ret);
          xnd_abort ();
        }

      thread_list_acquire ();
    }
  thread_list_release ();
}

/* pthread_workqueue_setup_hook will save the workqueue config's
   function pointers and prepares a modified workqueue config
   that points to the workqueue trampoline function in wq_wrappers.c.

   workq_setup_hook will save other config parameters and do any
   necessary preparation for checkpointing working threads before
   pthread_workqueue_setup is called. */
int
workq_setup_hook (struct pthread_workqueue_config *cfg, size_t size)
{
  int err;

  workq_lck_lock ();
  err = pthread_workqueue_setup (cfg, size);
  if (err != 0)
    {
      workq_lck_unlock ();
      return err;
    }

  workq.wq_kqueue = xnd_kqueue_workq ();

  /* Save workqueue config parameters for use when re-registering the
     workqueue at restart (via WQOPS_SETUP_DISPATCH) */
  workq.wq_cfg.wdc_queue_serialno_offs = cfg->queue_serialno_offs;
  workq.wq_cfg.wdc_queue_label_offs = cfg->queue_label_offs;

  workq_allow_ckpt_signal ();

  /* Initialize workq sysctl variables */
  workq.wq_max_threads = workq_max_threads ();
  workq.wq_max_constrained_threads = workq_max_constrained_threads ();

  /* set WQ_SETUP to signal that the workqueue has been setup */
  xnd_atomic_or_release (&workq.wq_flags, WQ_SETUP);

  workq_lck_unlock ();
  return 0;
}

int
workq_reqthreads_hook (int op, int nthreads, int prio)
{
  int ret;
  thread_qos_t qos;
  pthread_priority_t pp = (uint32_t) prio;
  const bool cooperative = (op == WQOPS_QUEUE_REQTHREADS2);

  qos = _wq_tr_qos (pp);
  if ((qos == THREAD_QOS_UNSPECIFIED) || (nthreads <= 0))
    {
      errno = EINVAL;
      return -1;
    }

  /* It should not be possible for the event manager flag to be set,
     as a pthread_priority_t with the event manager flag does not
     contain a thread qos */
  xnd_assert ((pp & _PTHREAD_PRIORITY_EVENT_MANAGER_FLAG) == 0);
  xnd_assert ((qos != 0) && (qos < THREAD_QOS_LAST));

  workq_lck_lock ();
  ret = __workq_kernreturn (op, NULL, nthreads, prio);
  if (ret == 0)
    workq_threadreq_post (nthreads, pp, cooperative);

  workq_lck_unlock ();
  return ret;
}

void
workq_thread_return_hook (int op, void *arg2, int arg3, int arg4 __unused)
{
  static bool warned = false;
  struct thread_info *self = thread_self ();

  if (op == WQOPS_THREAD_KEVENT_RETURN)
    {
      /* Submit the changelist to the workqueue's kqueue and record it
         (under the kqueue lock, which a checkpoint holds throughout).

         The changelist is submitted via kevent_qos rather than through
         __workq_kernreturn so that the records match the kernel's
         result for each change. Submitting the changelist explicitly
         is always valid. A checkpoint after this point restores the
         thread before its return, and the changes are not submitted
         again. */
      xnd_kqueue_changelist (workq.wq_kqueue,
                             (const struct kevent_qos_s *) arg2, arg3);
      arg2 = NULL;
      arg3 = 0;
    }
  else if (op == WQOPS_THREAD_WORKLOOP_RETURN && arg3 > 0
           && !xnd_atomic_xchg_relaxed (&warned, true))
    /* A workloop's changelist belongs to the workloop, not to the
       workqueue kqueue. It still goes to the kernel with the return,
       but is not recorded. */
    xnd_warn ("workloop changelists are not restored\n");

  xnd_assert ((self->ti_state == TS_RUNNING
               || self->ti_state == TS_SIGNALED)
              && self->ti_depth == 0);

  /* Transition from running to idle before preparing to return. */
  xnd_atomic_cmpxchg_spin_acq_rel (&self->ti_state, TS_RUNNING, TS_WQIDLE);
  __workq_kernreturn (op, arg2, arg3, 0);

  xnd_perror ("__workq_kernreturn fallthrough");
  xnd_abort ();
}

/* When the kernel shrinks the idle thread pool, it tells a parked
   thread to exit (WORKQ_EXIT_THREAD_NKEVENT) and libpthread exits the
   thread without calling the callback, so no trampoline runs. The
   TSD destructors then call thread_fini while ti_state is still
   TS_WQIDLE.

   Move the thread back to TS_RUNNING inside the gate, so that a
   checkpoint never sees the transition halfway done, and so that
   thread_fini can move the thread to TS_ZOMBIE.

   The hook can't run any earlier: the kernel enters the thread at
   start_wqthread, which branches directly to _pthread_wqthread, so
   neither can be interposed. Running earlier would not help anyway,
   since _pthread_exit first disables signal delivery to the thread
   (__disable_threadsignal), after which pthread_kill returns ESRCH.
   Like any exiting thread, it can't be suspended from that point on,
   and try_suspend_threads drops it from the thread list. */
void
workq_thread_exit_hook (struct thread_info *self)
{
  if (xnd_atomic_load_relaxed (&self->ti_state) != TS_WQIDLE)
    return;

  /* Enter workqueue gate, but bypass thread request accounting. If the
     gate is closed, the thread blocks in _wq_gate_enter and stays with
     ti_state = TS_WQIDLE until the checkpoint completes. */
  _wq_gate_enter (&workq.wq_gate);

  xnd_atomic_store_release (&self->ti_state, TS_RUNNING);
  workq_gate_exit ();
}

/* Hook for __bsdthread_ctl with cmd = BSDTHREAD_CTL_SET_SELF and
   (flags & _PTHREAD_SET_SELF_WQ_KEVENT_UNBIND) != 0. With this call,
   a kevent thread unbinds itself for its kevent bucket, turning itself
   into a normal workqueue worker.

   Submit the BSDTHREAD_CTL_SET_SELF call with only the unbind flag
   first, then submit another BSDTHREAD_CTL_SET_SELF call with the
   remaining flags. If the unbind call succeeds, change the thread's
   type to WQ_THREAD_WORKER. */
int
workq_kevent_unbind_hook (uintptr_t pp, uintptr_t voucher, uintptr_t flags)
{
  struct thread_info *self;
  int ret, err = 0, unbind_err = 0;
  const uintptr_t unbind = _PTHREAD_SET_SELF_WQ_KEVENT_UNBIND;

  self = thread_self ();
  if (self == NULL)
    return __bsdthread_ctl (BSDTHREAD_CTL_SET_SELF, pp, voucher, flags);

  unsafe_enter ();
  ret = __bsdthread_ctl (BSDTHREAD_CTL_SET_SELF, pp, voucher, unbind);
  if (ret != 0)
    unbind_err = errno;
  if (ret == 0 || unbind_err == EALREADY)
    /* Unbind succeeded or the thread was already unbound. Change workqueue
       thread type from kevent to worker thread. */
    self->ti_wq_type = WQ_THREAD_WORKER;
  unsafe_exit ();

  /* Call SET_SELF with any remaining flags (other than unbind). */
  flags &= ~unbind;
  if (flags != 0)
    {
      ret = __bsdthread_ctl (BSDTHREAD_CTL_SET_SELF, pp, voucher, flags);
      if (ret != 0)
        err = errno;
    }

  /* Kernel's precedence of error to return from bsdthread_set_self
     1. EBADMSG if qos and voucher failed
     2. unbind
     3. qos
     4. voucher
     5. fixedpri
     Set errno to the unbind error iff EBADMSG was not returned and the
     unbind call failed. Otherwise set errno to err if non-zero. */
  if (err != EBADMSG && unbind_err != 0)
    err = unbind_err;
  if (err != 0)
    {
      errno = err;
      return -1;
    }

  return 0;
}

int
workq_set_event_mgr_pri_hook (int pri)
{
  int ret;

  workq_lck_lock ();
  ret = workq_set_event_mgr_pri (pri);
  if (ret == 0)
    workq.wq_mgr_pri = pri;

  workq_lck_unlock ();
  return ret;
}

static void
workq_info_dump (struct workq_info *info)
{
  xnd_dprintf (STDERR_FILENO,
               "workqueue info:\n"
               "   wq_nthreads: %u (total)\n"
               "    wq_nactive: %u (running)\n"
               " wq_nscheduled: %u (running + blocked)\n"
               " wq_nsuspended: %u (in thread_barrier)\n"
               "   wq_nwaiters: %u (in workq_gate_enter)\n"
               "      wq_state: %x\n",
               info->wq_nthreads, info->wq_nactive,
               info->wq_nscheduled, info->wq_nsuspended,
               info->wq_nwaiters, info->wq_state);
}

static void
workq_info_proc_info (struct workq_info *info)
{
  size_t ret;
  pid_t pid = _real_pid;
  int flavor = PROC_PIDWORKQUEUEINFO;
  struct proc_workqueueinfo pwq;

  do
    {
      ret = (size_t) proc_pidinfo (pid, flavor, 0, &pwq, sizeof (pwq));
      if (ret != sizeof (pwq))
        {
          if (__xnd_unlikely (errno != ESRCH))
            {
              xnd_perror ("proc_pidinfo");
              xnd_abort ();
            }
        }
    }
  while (ret != sizeof (pwq));

  /* Copy pwq_nthreads, pwq_runthreads, and pwq_state from the
     proc_workqueueinfo struct. pwq_blockedthreads is not directly
     copied, but instead used to calculate the number of scheduled
     threads (counts all threads in userspace, including running and
     blocked threads). */
  info->wq_nthreads = pwq.pwq_nthreads;
  info->wq_nactive = pwq.pwq_runthreads;
  info->wq_nscheduled = pwq.pwq_runthreads + pwq.pwq_blockedthreads;
  info->wq_state = pwq.pwq_state;
}

/* The poll is complete once:

   1. wq_tr_active[i] - wq_gate.wg_waiters[i] == 0 for each index
   i in [0, WQ_TR_BUCKET_COUNT) where the request kind of i is not
   subject to a thread limit that has been exceeded.

   2. wq_nscheduled == wq_nsuspended + wq_nwaiters
    - All scheduled workqueue threads are either suspended in
      thread_sighandler or waiting in workq_gate_enter. */
static bool
workq_preckpt_poll_once (struct workq_info *info)
{
  bool again = false;
  uint8_t kind;
  uint32_t nwaiters, nactive;
  struct workq_gate *gate = &workq.wq_gate;

  info->wq_nwaiters = 0;
  for (uint8_t index = 0; index < WQ_TR_BUCKET_COUNT; index++)
    {
      nwaiters = xnd_atomic_load_acquire (&gate->wg_waiters[index]);
      info->wq_nwaiters += nwaiters;

      /* Get request kind from index. */
      kind = _wq_tr_index_kind (index);

      if ((info->wq_state & WQ_EXCEEDED_TOTAL_THREAD_LIMIT) != 0
          || ((info->wq_state & WQ_EXCEEDED_CONSTRAINED_THREAD_LIMIT) != 0
              && kind == WQ_TR_KIND_CONSTRAINED)
          || ((info->wq_state & WQ_EXCEEDED_COOPERATIVE_THREAD_LIMIT) != 0
              && kind == WQ_TR_KIND_COOPERATIVE))
        /* Don't enforce that 0 thread requests are pending if the
           current request kind is subject to a kernel limit that has
           already been exceeded. */
        continue;

      nactive = xnd_atomic_load_relaxed (&workq.wq_tr_active[index]);
      /* 1. wq_tr_active[i] - wg_waiters[i] == 0 */
      if (nactive - nwaiters != 0)
        /* Requests are still pending for <request kind, thread QoS> */
        again = true;
    }

  /* Account for kevent and workloop threads waiting at the gate. */
  info->wq_nwaiters += xnd_atomic_load_acquire (&gate->wg_kev_nwaiters);
  info->wq_nwaiters += xnd_atomic_load_relaxed (&gate->wg_wlp_nwaiters);

  /* 2. Check that all workqueue threads are either suspended or
     waiting at the gate (nscheduled == nsuspended + nwaiters). */
  if (info->wq_nscheduled != info->wq_nsuspended + info->wq_nwaiters)
    again = true;

  return again;
}

/* Must be called once all threads have been suspended and are waiting
   in thread_barrier in thread_sighandler.

   Wait until all scheduled threads are either suspended or waiting
   in workq_gate_enter. */
bool
workq_preckpt (void)
{
  bool retry;
  uint32_t wq_flags;
  uint64_t now, timeout;
  struct thread_info *t;
  struct workq_info info = {0};

  wq_flags = xnd_atomic_load_relaxed (&workq.wq_flags);
  if ((wq_flags & WQ_SETUP) == 0)
    /* No workqueue activity (return true to indicate no error). */
    return true;

  /* Count the number of threads suspended in thread_sighandler. */
  thread_list_acquire ();
  THREAD_LIST_FOREACH (t)
    {
      if (t->ti_wq_thread)
        if (xnd_atomic_load_relaxed (&t->ti_state) == TS_SUSPENDED)
          info.wq_nsuspended++;
    }
  thread_list_release ();

  /* Calculate absolute timeout to prevent waiting forever if a
     workqueue thread deadlocks (e.g. waiting for _pthread_list_lock
     held by a suspended user thread). */
  now = clock_gettime_nsec_np (CLOCK_UPTIME_RAW);
  timeout = now + WQ_PRECKPT_TIMEOUT;

  do
    {
      /* Populates wq_nthreads, wq_nactive, wq_nscheduled, and
         wq_state from proc_pidinfo with PROC_PIDWORKQUEUEINFO. */
      workq_info_proc_info (&info);
      retry = workq_preckpt_poll_once (&info);
      if (retry)
        {
          now = clock_gettime_nsec_np (CLOCK_UPTIME_RAW);
          if (__xnd_unlikely (now >= timeout))
            {
              /* Return false to indicate workq_preckpt failed. */
              xnd_warn ("%s timeout expired\n", __func__);
              workq_info_dump (&info);
              return false;
            }
          usleep (50);
        }
    }
  while (retry);

  return true;
}

void
workq_suspend (void)
{
  uint32_t wq_flags;

  workq_lck_lock ();
  wq_flags = xnd_atomic_or_acq_rel (&workq.wq_flags, WQ_SUSPENDING);
  if ((wq_flags & WQ_SETUP) != 0)
    {
      workq_gate_close ();
      /* Suspend workqueue kqueue after the gate is closed. Should
         only be called when the workqueue is setup, otherwise
         xnd_kqueue_suspend aborts on workq.wq_kqueue = NULL. */
      xnd_kqueue_suspend (workq.wq_kqueue);
    }
}

void
workq_resume_after_suspend (void)
{
  uint32_t wq_flags;

  wq_flags = xnd_atomic_and_release (&workq.wq_flags, ~WQ_SUSPENDING);
  if ((wq_flags & WQ_SETUP) != 0)
    {
      xnd_kqueue_resume_after_suspend (workq.wq_kqueue);
      workq_gate_open ();
    }

  workq_lck_assert_owner ();
  workq_lck_unlock ();
}

/* Copy pending thread requests (wq_tr_active) to wq_tr_replay to
   be replayed by workq_replay.

   Restore bound kevent threads, restore knotes that can be registered
   without firing spuriously (volatile knotes are registered by
   workq_replay), and request worker threads for all checkpointed
   workqueue workers. */
void
workq_restore (void)
{
  uint32_t wq_flags, count;
  pthread_priority_t pp;
  unsigned long flags = 0;
  thread_qos_t qos = THREAD_QOS_USER_INITIATED;

  wq_flags = xnd_atomic_or_release (&workq.wq_flags, WQ_RESTORING);
  if ((wq_flags & WQ_SETUP) == 0)
    /* Nothing to restore */
    return;

  /* Zero out workqueue gate waiter counts. */
  bzero (&workq.wq_gate.wg_waiters, sizeof (workq.wq_gate.wg_waiters));
  workq.wq_gate.wg_kev_nwaiters = 0;
  workq.wq_gate.wg_wlp_nwaiters = 0;

  /* Copy thread request counts from active list to replay list to
     be resubmitted in workq_replay. Request counts in the active
     list are zeroed. */
  for (uint8_t i = 0; i < WQ_TR_BUCKET_COUNT; i++)
    {
      workq.wq_tr_replay[i] = workq.wq_tr_active[i];
      workq.wq_tr_active[i] = 0;
    }

  workq_setup (&workq.wq_cfg);
  workq_allow_ckpt_signal ();
  if (workq.wq_mgr_pri != WQ_EVENT_MGR_PRI_UNSPECIFIED)
    workq_set_event_mgr_pri (workq.wq_mgr_pri);

  if (workq_mark_free_threads (WQ_THREAD_KEVENT) != 0)
    workq_restore_kevent_threads ();

  xnd_kqueue_restore (workq.wq_kqueue);

  count = workq_mark_free_threads (WQ_THREAD_WORKER);
  if (count != 0)
    {
      if (count > workq.wq_max_constrained_threads)
        {
          xnd_assert (count <= workq.wq_max_threads);
          flags |= _PTHREAD_PRIORITY_OVERCOMMIT_FLAG;
        }
      pp = _pthread_priority_make_from_thread_qos (qos, 0, flags);
      workq_reqthreads (count, pp, false);
    }
}

void
workq_resume_after_restore (void)
{
  uint32_t wq_flags;

  wq_flags = xnd_atomic_and_release (&workq.wq_flags, ~WQ_RESTORING);
  if ((wq_flags & WQ_SETUP) != 0)
    {
      /* xnd_kqueue_resume_after_restore only releases the kqueue lock
         that is held by the checkpoint thread. All knotes were
         already re-registered by xnd_kqueue_restore. */
      xnd_kqueue_resume_after_restore (workq.wq_kqueue);
      workq_gate_open ();
    }

  workq_lck_assert_owner ();
  workq_lck_unlock ();
}

/* Replay workqueue thread requests and kevents. */
void
workq_replay (void)
{
  uint32_t wq_flags;

  wq_flags = xnd_atomic_load_relaxed (&workq.wq_flags);
  if ((wq_flags & WQ_SETUP) != 0)
    {
      workq_threadreq_replay ();
      xnd_kqueue_replay (workq.wq_kqueue);
    }
}

void
workq_free (void)
{
  xnd_assert (get_xnd_state () == XND_EXITING);
  if ((workq.wq_flags & WQ_SETUP) != 0)
    xnd_kqueue_free (workq.wq_kqueue);
}
