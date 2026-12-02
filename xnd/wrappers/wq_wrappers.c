/* wq_wrappers.c */
#include <errno.h>
#include <pthread/pthread.h>
#include <stdlib.h>
#include <sys/types.h>
#include <sys/event.h>
#include <sys/time.h>

#include "xnd/xnd.h"
#include "xnd/xnd_lib.h"
#include "xnd/interpose.h"
#include "xnd/thread_info.h"
#include "xnd/workq.h"
#include "xnd/util/env.h"
#include "xnd/util/io.h"
#include "pthread_wrappers.h"
#include "wq_wrappers.h"

/* wqops_string
   Convert __workq_kernreturn opcode (WQOPS_*) to a string */
const char *
wqops_string (int op)
{
  switch (op)
    {
    case WQOPS_THREAD_RETURN:
      return "WQOPS_THREAD_RETURN";
    case WQOPS_QUEUE_NEWSPISUPP:
      return "WQOPS_QUEUE_NEWSPISUPP";
    case WQOPS_QUEUE_REQTHREADS:
      return "WQOPS_QUEUE_REQTHREADS";
    case WQOPS_QUEUE_REQTHREADS2:
      return "WQOPS_QUEUE_REQTHREADS2";
    case WQOPS_THREAD_KEVENT_RETURN:
      return "WQOPS_THREAD_KEVENT_RETURN";
    case WQOPS_SET_EVENT_MANAGER_PRIORITY:
      return "WQOPS_SET_EVENT_MANAGER_PRIORITY";
    case WQOPS_THREAD_WORKLOOP_RETURN:
      return "WQOPS_THREAD_WORKLOOP_RETURN";
    case WQOPS_SHOULD_NARROW:
      return "WQOPS_SHOULD_NARROW";
    case WQOPS_SETUP_DISPATCH:
      return "WQOPS_SETUP_DISPATCH";
    default:
      return NULL;
    }
}

/*
 * Internal trampoline functions, allowing libxnd to get control of
 * a workqueue thread before (and after) passing control to the real
 * workqueue thread callback function.
 */
static void workq_tramp (pthread_priority_t);
static void kevent_tramp (struct kevent_qos_s **, int *);
static void workloop_tramp (uint64_t *, struct kevent_qos_s **, int *);

/* Saved function pointers to the real workqueue callback functions
   passed by libdispatch through pthread_workqueue_setup ().

   pthread_workqueue_setup_hook () changes the workqueue config to
   use our internal trampoline callbacks and sets libdispatch_*_cb
   to point to the original libdispatch workqueue callbacks. */

static WORKQ_CB (libdispatch_workq_cb) = NULL;
static KEVENT_CB (libdispatch_kevent_cb) = NULL;
static WORKLOOP_CB (libdispatch_workloop_cb) = NULL;

static void
workq_tramp (pthread_priority_t pp)
{
  workq_thread_prepare (WQ_THREAD_WORKER, pp, NULL, 0);
  (*libdispatch_workq_cb) (pp);
}

/* kevent and workloop callbacks aren't given a priority argument, but
   libpthread stores the priority in __TSD_THREAD_QOS_CLASS during setup
   in _pthread_wqthread. */

static void
kevent_tramp (struct kevent_qos_s **events, int *nevents)
{
  pthread_priority_t pp = tsd_getspecific (__TSD_THREAD_QOS_CLASS);

  workq_thread_prepare (WQ_THREAD_KEVENT, pp, *events, *nevents);
  (*libdispatch_kevent_cb) ((void **) events, nevents);
}

static void
workloop_tramp (kqueue_id_t *id, struct kevent_qos_s **events, int *nevents)
{
  pthread_priority_t pp = tsd_getspecific (__TSD_THREAD_QOS_CLASS);

  workq_thread_prepare (WQ_THREAD_WORKLOOP, pp, *events, *nevents);
  (*libdispatch_workloop_cb) (id, (void **) events, nevents);
}

static int
pthread_workqueue_setup_hook (struct pthread_workqueue_config *user_cfg,
                              size_t cfg_size)
{
  struct pthread_workqueue_config cfg = {0};

  if (user_cfg == NULL)
    return EINVAL;

  /* guard against re-entrant setup */
  if (libdispatch_workq_cb != NULL)
    return EBUSY;

  trace_pthread_workqueue_setup (cfg);

  /* Record the real workqueue callback functions passed by libdispatch,
     which will be called from our trampoline callbacks.

     Only set the config's function pointers to the trampoline functions
     if the caller provided them. If a kevent or workloop thread is
     scheduled without a registered callback, let libpthread handle
     the error. */
  if (user_cfg->kevent_cb != NULL)
    {
      libdispatch_kevent_cb = user_cfg->kevent_cb;
      cfg.kevent_cb = (__typeof__ (cfg.kevent_cb)) kevent_tramp;
    }
  if (user_cfg->workloop_cb != NULL)
    {
      libdispatch_workloop_cb = user_cfg->workloop_cb;
      cfg.workloop_cb = (__typeof__ (cfg.workloop_cb)) workloop_tramp;
    }
  if (user_cfg->workq_cb != NULL)
    {
      libdispatch_workq_cb = user_cfg->workq_cb;
      cfg.workq_cb = workq_tramp;
    }

  /* Copy the rest of the user workqueue config as is */
  cfg.flags = user_cfg->flags;
  cfg.version = user_cfg->version;
  cfg.queue_serialno_offs = user_cfg->queue_serialno_offs;
  cfg.queue_label_offs = user_cfg->queue_label_offs;

  return workq_setup_hook (&cfg, cfg_size);
}
INTERPOSE (pthread_workqueue_setup_hook, pthread_workqueue_setup);

static int
_pthread_workqueue_init_hook (WORKQ_CB (workq_cb), int offset, int flags)
{
  struct pthread_workqueue_config cfg =
    {
      .flags = flags,
      .version = PTHREAD_WORKQUEUE_CONFIG_VERSION,
      .kevent_cb = NULL,
      .workloop_cb = NULL,
      .workq_cb = workq_cb,
      .queue_serialno_offs = offset,
      .queue_label_offs = 0,
    };

  return pthread_workqueue_setup_hook (&cfg, sizeof (cfg));
}
INTERPOSE (_pthread_workqueue_init_hook, _pthread_workqueue_init);

static int
_pthread_workqueue_init_with_kevent_hook (WORKQ_CB (workq_cb),
                                          KEVENT_CB (kevent_cb),
                                          int offset, int flags)
{
  struct pthread_workqueue_config cfg =
    {
      .flags = flags,
      .version = PTHREAD_WORKQUEUE_CONFIG_VERSION,
      .kevent_cb = kevent_cb,
      .workloop_cb = NULL,
      .workq_cb = workq_cb,
      .queue_serialno_offs = offset,
      .queue_label_offs = 0,
    };

  return pthread_workqueue_setup_hook (&cfg, sizeof (cfg));
}
INTERPOSE (_pthread_workqueue_init_with_kevent_hook,
           _pthread_workqueue_init_with_kevent);

static int
_pthread_workqueue_init_with_workloop_hook (WORKQ_CB (workq_cb),
                                            KEVENT_CB (kevent_cb),
                                            WORKLOOP_CB (workloop_cb),
                                            int offset, int flags)
{
  struct pthread_workqueue_config cfg =
    {
      .flags = flags,
      .version = PTHREAD_WORKQUEUE_CONFIG_VERSION,
      .kevent_cb = kevent_cb,
      .workloop_cb = workloop_cb,
      .workq_cb = workq_cb,
      .queue_serialno_offs = offset,
      .queue_label_offs = 0,
    };

  return pthread_workqueue_setup_hook (&cfg, sizeof (cfg));
}
INTERPOSE (_pthread_workqueue_init_with_workloop_hook,
           _pthread_workqueue_init_with_workloop);

/* libpthread translates pthread_workqueue_setdispatch_np into
   pthread_workqueue_setup which sets __workq_newapi unconditionally;
   The legacy worker function isn't handled by libpthread. */
static int
pthread_workqueue_setdispatch_hook (void (*worker_cb) (int, int, void *))
{
  struct pthread_workqueue_config cfg =
    {
      .flags = 0,
      .version = PTHREAD_WORKQUEUE_CONFIG_VERSION,
      .kevent_cb = NULL,
      .workloop_cb = NULL,
      .workq_cb = (void (*) (pthread_priority_t)) worker_cb,
      .queue_serialno_offs = 0,
      .queue_label_offs = 0,
    };

  return pthread_workqueue_setup_hook (&cfg, sizeof (cfg));
}
INTERPOSE (pthread_workqueue_setdispatch_hook,
           pthread_workqueue_setdispatch_np);

static int
__workq_kernreturn_hook (int op, void *arg2, int arg3, int arg4)
{
  int ret;

  switch (op)
    {
    case WQOPS_THREAD_RETURN:
    case WQOPS_THREAD_KEVENT_RETURN:
    case WQOPS_THREAD_WORKLOOP_RETURN:
      trace_workq_thread_return (op, arg2, arg3);
      workq_thread_return_hook (op, arg2, arg3, arg4);
      /* workq thread return should never return */
      unreachable ();
    case WQOPS_QUEUE_REQTHREADS:
    case WQOPS_QUEUE_REQTHREADS2:
      /* arg3 = nthreads, arg4 = priority (pthread_priority_t) */
      trace_workq_reqthreads (op, arg3, arg4);
      ret = workq_reqthreads_hook (op, arg3, arg4);
      break;
    case WQOPS_SET_EVENT_MANAGER_PRIORITY:
      /* arg3 = event manager priority */
      trace_workq_set_event_mgr_pri (op, arg3);
      ret = workq_set_event_mgr_pri_hook (arg3);
      break;
    default:
      trace_workq_kernreturn (op, arg2, arg3, arg4);
      ret = __workq_kernreturn (op, arg2, arg3, arg4);
      break;
    }

  return ret;
}
INTERPOSE (__workq_kernreturn_hook, __workq_kernreturn);

/* Translate the thread port (arg1) of the QoS override commands, which
   libdispatch and libpthread read from __TSD_MACH_THREAD_SELF. Returns
   false if the call should be skipped. */
static bool
bsdthread_ctl_translate_port (uintptr_t cmd, uintptr_t *arg1, uintptr_t *arg3)
{
  mach_port_t uport, kport;
  uint32_t owner;

  switch (cmd)
    {
    case BSDTHREAD_CTL_QOS_OVERRIDE_START:
    case BSDTHREAD_CTL_QOS_OVERRIDE_END:
    case BSDTHREAD_CTL_QOS_DISPATCH_ASYNCHRONOUS_OVERRIDE_ADD:
      *arg1 = thread_user_to_kern ((mach_port_t) *arg1);
      break;
    case BSDTHREAD_CTL_QOS_OVERRIDE_DISPATCH:
      /* arg3 = optional address of a lock word; the kernel only applies
         the override if the lock word's owner is still arg1. The lock
         word holds uport, so check it here instead of in the kernel. */
      uport = (mach_port_t) *arg1;
      kport = thread_user_to_kern (uport);
      if (kport != uport && *arg3 != 0)
        {
          owner = xnd_atomic_load_relaxed ((uint32_t *) *arg3);
          if ((owner | 0x3) != uport)
            return false;
          *arg3 = 0;
        }
      *arg1 = kport;
      break;
    default:
      break;
    }

  return true;
}

static int
__bsdthread_ctl_hook (uintptr_t cmd, uintptr_t arg1, uintptr_t arg2,
                      uintptr_t arg3)
{
  /* Port translation doesn't use TLS, so do it before checking
     XND_SKIP_INTERPOSE */
  if (!bsdthread_ctl_translate_port (cmd, &arg1, &arg3))
    return 0;

  if (XND_SKIP_INTERPOSE ())
    return __bsdthread_ctl (cmd, arg1, arg2, arg3);

  switch (cmd)
    {
    case BSDTHREAD_CTL_SET_SELF:
      /* arg1 = priority, arg2 = voucher, arg3 = flags */
      if ((arg3 & _PTHREAD_SET_SELF_WQ_KEVENT_UNBIND) != 0)
        return workq_kevent_unbind_hook (arg1, arg2, arg3);
      break;
    case BSDTHREAD_CTL_WORKQ_ALLOW_KILL:
      /* arg1 = enable; Signaling workqueue threads is already enabled
         process-wide by workq_allow_ckpt_signal in workq.c, and shouldn't
         be disabled because of libxnd's checkpoint handler, so simply
         return 0 and don't make the real syscall. */
      return 0;
    default:
      break;
    }

  return __bsdthread_ctl (cmd, arg1, arg2, arg3);
}
INTERPOSE (__bsdthread_ctl_hook, __bsdthread_ctl);
