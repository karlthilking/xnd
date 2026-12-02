/* kevent.c */
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "xnd/xnd.h"
#include "kevent.h"
#include "thread_info.h"
#include "workqueue-defs.h"

/* Change flags that are never stored in a record */
#define KN_FLAGS_TRANSIENT                                              \
  (EV_ADD | EV_DELETE | EV_ENABLE | EV_DISABLE | EV_RECEIPT | EV_ERROR  \
   | EV_VANISHED)

/* Number of kernel outputs that fit in the on-stack buffer; larger
   changelists allocate the buffer. A kevent thread's changelist is at
   most the kernel's event list length, so the return hook never
   allocates. */
#define KQ_OUT_STACK_COUNT WQ_KEVENT_LIST_LEN

/* Per-filter operations. A filter with no entry is not recorded. */
struct xnd_kfilter_ops
{
  /* fflags bits that are input-only and never stored in a record */
  uint32_t fflags_transient;
  /* filter-specific attach operation */
  void (*attach) (struct xnd_knote *, const struct kevent_qos_s *);
  /* apply the filter part of a touch to an existing record */
  void (*touch) (struct xnd_knote *, const struct kevent_qos_s *);
  /* phase 1: fill a change that re-adds the knote without firing;
     return false if the filter has nothing to do in phase 1 */
  bool (*restore) (const struct xnd_knote *, struct kevent_qos_s *);
  /* phase 2: fill a change that re-adds or fires the knote */
  bool (*replay) (const struct xnd_knote *, struct kevent_qos_s *);
  /* optional: filter-specific update after a delivery */
  void (*deliver) (struct xnd_knote *, const struct kevent_qos_s *);
};

static void kevent_change_error (const struct kevent_qos_s *) __cold;

static inline void kqueue_lock (struct xnd_kqueue *);
static inline void kqueue_unlock (struct xnd_kqueue *);
static inline void kqueue_assert_owner (struct xnd_kqueue *);

static struct xnd_knote *knote_alloc (void);
static void knote_free (struct xnd_knote *);
static struct xnd_knote *knote_from_kevent (const struct kevent_qos_s *,
                                            const struct xnd_kfilter_ops *);
static void knote_to_kevent (const struct xnd_knote *,
                             struct kevent_qos_s *);

static const struct xnd_kfilter_ops *kfilter_ops (int16_t);

static struct xnd_knote *klist_find (struct xnd_klist *,
                                     const struct kevent_qos_s *);
static void klist_insert (struct xnd_klist *, struct xnd_knote *);
static void klist_remove (struct xnd_klist *, struct xnd_knote *);

static struct xnd_kqueue *kqueue_lookup (int, unsigned int);
static int kqueue_syscall (struct xnd_kqueue *,
                           const struct kevent_qos_s *, int,
                           struct kevent_qos_s *, int, void *,
                           size_t *, unsigned int);
static void kqueue_record_change (struct xnd_kqueue *,
                                  const struct kevent_qos_s *);
static void kqueue_record_changes (struct xnd_kqueue *,
                                   const struct kevent_qos_s *, int,
                                   const struct kevent_qos_s *, int);
static int kqueue_kevent_locked (struct xnd_kqueue *,
                                 const struct kevent_qos_s *, int,
                                 struct kevent_qos_s *, unsigned int);
static int kqueue_kevent_qos (struct xnd_kqueue *,
                              const struct kevent_qos_s *, int,
                              struct kevent_qos_s *, int, void *, size_t *,
                              unsigned int);
static int kqueue_submit_locked (struct xnd_kqueue *,
                                 const struct kevent_qos_s *, int);
static void kqueue_resubmit_locked (struct xnd_kqueue *, bool);
static void kqueue_toggle_locked (struct xnd_kqueue *, bool);
static int kqueue_copyout (const struct kevent_qos_s *, int,
                           struct kevent_qos_s *, int, unsigned int);

static struct xnd_kqueue kq_workq =
  {
    .kq_klist = TAILQ_HEAD_INITIALIZER (kq_workq.kq_klist),
    .kq_lock = XND_ULOCK_INITIALIZER,
    .kq_handle = { .fd = KQFD_WORKQ },
    .kq_type = KQ_TYPE_WORKQ,
  };

static void
kevent_change_error (const struct kevent_qos_s *change)
{
  char buf[64];

  strerror_r (change->data, buf, sizeof (buf));
  xnd_warn ("kevent change error (ident %llu, filter %hd): %s\n",
            change->ident, change->filter, buf);
}

/* The checkpoint thread holds the kqueue lock for the whole checkpoint
   (xnd_kqueue_suspend), and takes it before any thread is signaled. So
   no thread is ever checkpointed while holding the lock, and the lock
   alone keeps the records and the kernel consistent.

   No unsafe region: a thread waiting for the lock must stay
   suspendable, or the checkpoint thread (holding the lock) would wait
   forever for it to leave the unsafe region. */
static inline void
kqueue_lock (struct xnd_kqueue *kq)
{
  xnd_ulock_lock (&kq->kq_lock);
}

static inline void
kqueue_unlock (struct xnd_kqueue *kq)
{
  xnd_ulock_unlock (&kq->kq_lock);
}

static inline void
kqueue_assert_owner (struct xnd_kqueue *kq)
{
  xnd_ulock_assert_owner (&kq->kq_lock);
}

/* All knote allocations go through knote_alloc and knote_free so that
   a specialized allocator (e.g. a pool of knotes) can be added later */
static struct xnd_knote *
knote_alloc (void)
{
  return malloc (sizeof (struct xnd_knote));
}

static void
knote_free (struct xnd_knote *kn)
{
  free (kn);
}

/* Allocate a record for a change that added a knote. Input-only flags
   and fflags are not stored. */
static struct xnd_knote *
knote_from_kevent (const struct kevent_qos_s *kev,
                   const struct xnd_kfilter_ops *ops)
{
  struct xnd_knote *kn = knote_alloc ();

  if (__xnd_unlikely (kn == NULL))
    {
      xnd_perror ("Failed to allocate knote");
      xnd_abort ();
    }

  kn->kn_ident = kev->ident;
  kn->kn_filter = kev->filter;
  kn->kn_flags = kev->flags & ~KN_FLAGS_TRANSIENT;
  kn->kn_qos = kev->qos;
  kn->kn_udata = kev->udata;
  kn->kn_fflags = kev->fflags & ~ops->fflags_transient;
  kn->kn_data = kev->data;
  memcpy (kn->kn_ext, kev->ext, sizeof (kn->kn_ext));

  /* kn_disabled is set if the event is registered with EV_DISABLE. */
  kn->kn_disabled = (kev->flags & EV_DISABLE) != 0;

  /* kqueue_record_change calls ops->attach to handle kn_triggered
     for EVFILT_USER kevents. */
  kn->kn_triggered = 0;

  return kn;
}

/* Translate a record to an EV_ADD change that re-adds the knote
   exactly as recorded */
static void
knote_to_kevent (const struct xnd_knote *kn, struct kevent_qos_s *kev)
{
  bzero (kev, sizeof (*kev));

  kev->ident = kn->kn_ident;
  kev->filter = kn->kn_filter;
  kev->flags = EV_ADD | kn->kn_flags;

  /* If knote was disabled, set EV_DISABLE in flags. */
  if (kn->kn_disabled)
    kev->flags |= EV_DISABLE;

  kev->qos = kn->kn_qos;
  kev->udata = kn->kn_udata;
  kev->fflags = kn->kn_fflags;
  kev->data = kn->kn_data;
  memcpy (kev->ext, kn->kn_ext, sizeof (kev->ext));
}

static void
kfilter_user_attach (struct xnd_knote *kn, const struct kevent_qos_s *kev)
{
  kn->kn_triggered = (kev->fflags & NOTE_TRIGGER) != 0;
}

/* EVFILT_USER (filt_usertouch in kern_event.c) */
static void
kfilter_user_touch (struct xnd_knote *kn, const struct kevent_qos_s *kev)
{
  uint32_t fflags = kev->fflags & NOTE_FFLAGSMASK;

  switch (kev->fflags & NOTE_FFCTRLMASK)
    {
    case NOTE_FFAND:
      kn->kn_fflags &= fflags;
      break;
    case NOTE_FFOR:
      kn->kn_fflags |= fflags;
      break;
    case NOTE_FFCOPY:
      kn->kn_fflags = fflags;
      break;
    default:
      break;
    }
  kn->kn_data = kev->data;

  /* Set kn_triggered if NOTE_TRIGGER was set. */
  if ((kev->fflags & NOTE_TRIGGER) != 0)
    kn->kn_triggered = 1;
}

/* Registering a user knote without NOTE_TRIGGER never fires it */
static bool
kfilter_user_restore (const struct xnd_knote *kn, struct kevent_qos_s *kev)
{
  knote_to_kevent (kn, kev);
  return true;
}

/* Trigger the knote re-added in phase 1. The touch overwrites data, so
   data is the recorded value. A disabled knote stays pending until it
   is enabled. */
static bool
kfilter_user_replay (const struct xnd_knote *kn, struct kevent_qos_s *kev)
{
  bool replay = false;

  bzero (kev, sizeof (*kev));

  kev->ident = kn->kn_ident;
  kev->filter = kn->kn_filter;
  kev->flags = kn->kn_flags & EV_UDATA_SPECIFIC;
  kev->udata = kn->kn_udata;
  kev->data = kn->kn_data;

  /* kfilter_user_restore registered the kevent with EV_DISABLE if
     kn->kn_disabled is non-zero, so kn->kn_disabled can be ignored. */

  /* If the knote was triggered, set NOTE_TRIGGER in kevent flags and
     return true to indicate that the knote should be submitted. */
  if (kn->kn_triggered)
    {
      kev->fflags = NOTE_TRIGGER;
      replay = true;
    }

  return replay;
}

static void
kfilter_user_deliver (struct xnd_knote *kn, const struct kevent_qos_s *kev)
{
  /* Clear kn_triggered if knote has EV_CLEAR. */
  if ((kn->kn_flags & EV_CLEAR) != 0)
    kn->kn_triggered = 0;
}

/* EVFILT_TIMER (filt_timertouch in kern_event.c) */
static void
kfilter_timer_touch (struct xnd_knote *kn, const struct kevent_qos_s *kev)
{
  kn->kn_fflags = kev->fflags;
  kn->kn_data = kev->data;
  memcpy (kn->kn_ext, kev->ext, sizeof (kn->kn_ext));
  if (kev->qos != 0)
    kn->kn_qos = kev->qos;
}

/* A re-added timer can fire, so timers are only re-added in phase 2 */
static bool
kfilter_timer_restore (const struct xnd_knote *kn __unused,
                       struct kevent_qos_s *kev __unused)
{
  return false;
}

/* One-shot and absolute timers fire as soon as possible (data = 1 is a
   past deadline on every clock); repeating relative timers are
   re-added as recorded. fflags, including NOTE_ABSOLUTE, are never
   changed: a touch that changes NOTE_ABSOLUTE fails with EINVAL. */
static bool
kfilter_timer_replay (const struct xnd_knote *kn, struct kevent_qos_s *kev)
{
  knote_to_kevent (kn, kev);
  if ((kn->kn_flags & EV_ONESHOT) != 0
      || (kn->kn_fflags & NOTE_ABSOLUTE) != 0)
    {
      kev->data = 1;   /* deadline */
      kev->ext[1] = 0; /* leeway */
    }
  return true;
}

static const struct xnd_kfilter_ops kfilter_user =
  {
    .fflags_transient = NOTE_TRIGGER | NOTE_FFCTRLMASK,
    .attach = kfilter_user_attach,
    .touch = kfilter_user_touch,
    .restore = kfilter_user_restore,
    .replay = kfilter_user_replay,
    .deliver = kfilter_user_deliver,
  };

static const struct xnd_kfilter_ops kfilter_timer =
  {
    .fflags_transient = 0,
    .attach = NULL,
    .touch = kfilter_timer_touch,
    .restore = kfilter_timer_restore,
    .replay = kfilter_timer_replay,
    .deliver = NULL,
  };

static const struct xnd_kfilter_ops *const kfilter_table[EVFILT_SYSCOUNT] =
  {
    [~EVFILT_USER] = &kfilter_user,
    [~EVFILT_TIMER] = &kfilter_timer,
  };

static const struct xnd_kfilter_ops *
kfilter_ops (int16_t filter)
{
  if (filter >= 0 || filter + EVFILT_SYSCOUNT < 0)
    return NULL;

  return kfilter_table[~filter];
}

/* Search the klist for the record of a change or a delivered event,
   following knote_fdfind in kern_event.c: <ident, filter>, plus udata
   if kev is EV_UDATA_SPECIFIC. A delivered event's flags are its
   knote's flags (knote_fill_kevent), so EV_UDATA_SPECIFIC is set in a
   delivery exactly when the knote is udata-specific. */
static struct xnd_knote *
klist_find (struct xnd_klist *klist, const struct kevent_qos_s *kev)
{
  struct xnd_knote *kn;

  TAILQ_FOREACH (kn, klist, kn_link)
    {
      if (kn->kn_ident == kev->ident && kn->kn_filter == kev->filter)
        {
          if ((kev->flags & EV_UDATA_SPECIFIC) != 0)
            {
              if ((kn->kn_flags & EV_UDATA_SPECIFIC) != 0
                  && kn->kn_udata == kev->udata)
                return kn; /* matching udata-specific knote */
            }
          else if ((kn->kn_flags & EV_UDATA_SPECIFIC) == 0)
            return kn; /* matching non-udata-specific knote */
        }
    }

  return NULL;
}

/* klist_insert and klist_remove only link and unlink; the caller owns
   the knote's allocation (knote_from_kevent, knote_free) */
static void
klist_insert (struct xnd_klist *klist, struct xnd_knote *kn)
{
  TAILQ_INSERT_TAIL (klist, kn, kn_link);
}

static void
klist_remove (struct xnd_klist *klist, struct xnd_knote *kn)
{
  TAILQ_REMOVE (klist, kn, kn_link);
}

/* Find the kqueue that a kevent_qos or kevent64 call addresses, or
   NULL if its calls are not recorded. KEVENT_FLAG_WORKQ addresses the
   workqueue kqueue whatever the descriptor (the kernel ignores it). */
static struct xnd_kqueue *
kqueue_lookup (int fd __unused, unsigned int flags)
{
  if ((flags & KEVENT_FLAG_WORKQ) != 0)
    return &kq_workq;

  /* TODO: file kqueues */
  return NULL;
}

static int
kqueue_syscall (struct xnd_kqueue *kq, const struct kevent_qos_s *changes,
                int nchanges, struct kevent_qos_s *events, int nevents,
                void *data_out, size_t *data_size, unsigned int flags)
{
  /* TODO: file kqueues and workloops */
  xnd_assert (kq->kq_type == KQ_TYPE_WORKQ);
  return kevent_qos (kq->kq_handle.fd, changes, nchanges, events, nevents,
                     data_out, data_size, flags | KEVENT_FLAG_WORKQ);
}

/* Apply one successful change to the records, following
   kevent_register in kern_event.c */
static void
kqueue_record_change (struct xnd_kqueue *kq,
                      const struct kevent_qos_s *kev)
{
  struct xnd_knote *kn;
  const struct xnd_kfilter_ops *ops;

  kqueue_assert_owner (kq);
  ops = kfilter_ops (kev->filter);
  if (ops == NULL)
    /* TODO: other filters */
    return;

  kn = klist_find (&kq->kq_klist, kev);

  /* EV_DELETE overrules EV_ADD */
  if ((kev->flags & EV_DELETE) != 0)
    {
      if (kn != NULL)
        {
          klist_remove (&kq->kq_klist, kn);
          knote_free (kn);
        }
      return;
    }

  /* A change to an existing record is a touch, with or without
     EV_ADD. Behavior flags are never changed after creation. */
  if (kn != NULL)
    {
      if ((kn->kn_flags & EV_UDATA_SPECIFIC) == 0)
        kn->kn_udata = kev->udata;
      if ((kev->flags & EV_DISABLE) != 0)
        kn->kn_disabled = 1;
      else if ((kev->flags & EV_ENABLE) != 0)
        kn->kn_disabled = 0;
      ops->touch (kn, kev);
      return;
    }

  /* With no record and no EV_ADD, the kernel failed the change with
     ENOENT, so it never reaches this function */
  if ((kev->flags & EV_ADD) == 0)
    return;

  kn = knote_from_kevent (kev, ops);
  if (ops->attach != NULL)
    /* Execute filter-specific attach. */
    ops->attach (kn, kev);

  klist_insert (&kq->kq_klist, kn);
}

/* An output is a copy of its change with EV_ERROR set in flags and the
   error in data. Compare only fields that the kernel copies unchanged
   and that tell changes apart. */
static inline bool
kevent_key_equal (const struct kevent_qos_s *a,
                  const struct kevent_qos_s *b)
{
  return a->ident == b->ident && a->filter == b->filter
         && a->udata == b->udata;
}

/* The kernel processes changes in order and writes an output (an
   EV_ERROR event) only for a failed change or an EV_RECEIPT change, in
   the same order. Match each output to the next change with the same
   <ident, filter, udata>; data != 0 is a failure and data == 0 is a
   receipt. Every change that did not fail is applied.

   Two consecutive changes with the same key, where only the second
   produces an output, are matched incorrectly (the output is attributed
   to the first change). */
static void
kqueue_record_changes (struct xnd_kqueue *kq,
                       const struct kevent_qos_s *changes, int nchanges,
                       const struct kevent_qos_s *events, int nevents)
{
  const struct kevent_qos_s *kev = events, *end = events + nevents;

  kqueue_assert_owner (kq);
  for (int i = 0; i < nchanges; i++)
    {
      if (kev != end && kevent_key_equal (kev, &changes[i]))
        {
          /* kev->data == 0 means the change was successful */
          if (kev->data == 0)
            kqueue_record_change (kq, &changes[i]);
          kev++;
        }
      else
        /* A change with no output was successful */
        kqueue_record_change (kq, &changes[i]);
    }

  if (__xnd_unlikely (kev != end))
    xnd_warn ("%td kevent outputs did not match a change\n", end - kev);
}

/* Submit a changelist with KEVENT_FLAG_ERROR_EVENTS forced on, writing
   the kernel's outputs to out (which has room for nchanges outputs),
   and record every change that succeeded. Returns the number of
   outputs, or -1 with errno set if the whole call failed.

   The kqueue lock is held across the system call and the record
   update, so a one-shot knote that fires right away can't be delivered
   and forgotten (xnd_kqueue_eventlist) before it is recorded. */
static int
kqueue_kevent_locked (struct xnd_kqueue *kq,
                      const struct kevent_qos_s *changes, int nchanges,
                      struct kevent_qos_s *out, unsigned int flags)
{
  int ret;

  kqueue_assert_owner (kq);
  flags |= KEVENT_FLAG_ERROR_EVENTS;

  ret = kqueue_syscall (kq, changes, nchanges, out, nchanges,
                        NULL, NULL, flags);

  /* -1 if kevent_qos failed, otherwise the number of events copied
     out from the kernel is returned. With KEVENT_FLAG_ERROR_EVENTS
     this is the number of changes that failed. */
  if (ret >= 0)
    kqueue_record_changes (kq, changes, nchanges, out, ret);

  return ret;
}

/* Copy the outputs out to the caller as the kernel would have:

   - with KEVENT_FLAG_ERROR_EVENTS, copy up to nevents outputs and
     return the count, or return -1 with errno set to the first
     failure that did not fit;
   - without it, drop receipts and return 0, or -1 with errno set to
     the first failure.

   Unlike the kernel, which stops at a failure that does not fit, every
   change has already been processed. */
static int
kqueue_copyout (const struct kevent_qos_s *out, int nout,
                struct kevent_qos_s *events, int nevents,
                unsigned int flags)
{
  int count = 0;

  for (int i = 0; i < nout; i++)
    {
      /* Caller is requesting error events; copy to the output list as
         long as the output list capacity has not been exceeded. */
      if ((flags & KEVENT_FLAG_ERROR_EVENTS) != 0 && count < nevents)
        {
          events[count++] = out[i];
          continue;
        }
      /* Return -1 with errno set to the first error (regardless of whether
         or not the caller specified KEVENT_FLAG_ERROR_EVENTS). */
      if (out[i].data != 0)
        {
          errno = (int) out[i].data;
          return -1;
        }
    }

  return count;
}

struct xnd_kqueue *
xnd_kqueue_workq (void)
{
  return &kq_workq;
}

/* The kevent_qos semantics of 2.5 on a recorded kqueue; shared by
   xnd_kqueue_kevent_qos and xnd_kqueue_kevent64 */
static int
kqueue_kevent_qos (struct xnd_kqueue *kq,
                   const struct kevent_qos_s *changes, int nchanges,
                   struct kevent_qos_s *events, int nevents,
                   void *data_out, size_t *data_size, unsigned int flags)
{
  int ret, nout, saved_errno = errno;
  struct kevent_qos_s out_buf[KQ_OUT_STACK_COUNT], *out = out_buf;

  /* Asking for events (nevents > 0 without KEVENT_FLAG_ERROR_EVENTS)
     is refused by the workqueue kqueue (kevent_get_kqwq) */
  if ((flags & KEVENT_FLAG_ERROR_EVENTS) == 0 && nevents > 0)
    {
      errno = EINVAL;
      return -1;
    }

  /* Nothing to record */
  if (nchanges <= 0)
    return kqueue_syscall (kq, changes, nchanges, events, nevents,
                           data_out, data_size, flags);

  kqueue_lock (kq);
  if (nchanges > KQ_OUT_STACK_COUNT)
    {
      out = malloc (nchanges * sizeof (*out));
      if (__xnd_unlikely (out == NULL))
        {
          kqueue_unlock (kq);
          errno = ENOMEM;
          return -1;
        }
    }

  nout = kqueue_kevent_locked (kq, changes, nchanges, out, flags);
  if (nout < 0)
    {
      ret = -1;
      saved_errno = errno;
    }
  else
    {
      ret = kqueue_copyout (out, nout, events, nevents, flags);
      if (ret < 0)
        saved_errno = errno;
    }

  if (out != out_buf)
    free (out);

  kqueue_unlock (kq);
  errno = saved_errno;

  return ret;
}

int
xnd_kqueue_kevent_qos (int fd, const struct kevent_qos_s *changes,
                       int nchanges, struct kevent_qos_s *events,
                       int nevents, void *data_out, size_t *data_size,
                       unsigned int flags)
{
  struct xnd_kqueue *kq = kqueue_lookup (fd, flags);

  if (kq == NULL)
    return kevent_qos (fd, changes, nchanges, events, nevents,
                       data_out, data_size, flags);

  return kqueue_kevent_qos (kq, changes, nchanges, events, nevents,
                            data_out, data_size, flags);
}

/* Translate kevent64 to kevent_qos_s and call kqueue_kevent_qos. The
   workqueue kqueue is never polled by the caller, so timeout is unused. */
int
xnd_kqueue_kevent64 (int fd, const struct kevent64_s *changes64,
                     int nchanges, struct kevent64_s *events64,
                     int nevents, unsigned int flags,
                     const struct timespec *timeout)
{
  int ret, saved_errno = errno;
  struct xnd_kqueue *kq;
  struct kevent_qos_s changes_buf[KQ_OUT_STACK_COUNT];
  struct kevent_qos_s events_buf[KQ_OUT_STACK_COUNT];
  struct kevent_qos_s *changes = changes_buf, *events = events_buf;

  kq = kqueue_lookup (fd, flags);
  if (kq == NULL)
    /* kqueue is not being tracked, submit regular kevent64 call. */
    return kevent64 (fd, changes64, nchanges, events64, nevents,
                     flags, timeout);

  unsafe_enter ();

  /* Allocate change list if nchanges > KQ_OUT_STACK_COUNT. */
  if (nchanges > KQ_OUT_STACK_COUNT)
    {
      changes = malloc (nchanges * sizeof (*changes));
      if (__xnd_unlikely (changes == NULL))
        {
          ret = -1;
          saved_errno = ENOMEM;
          goto out;
        }
    }

  /* Allocate event list if nevents > KQ_OUT_STACK_COUNT. */
  if (nevents > KQ_OUT_STACK_COUNT)
    {
      events = malloc (nevents * sizeof (*events));
      if (__xnd_unlikely (events == NULL))
        {
          ret = -1;
          saved_errno = ENOMEM;
          goto out;
        }
    }

  /* Translate kevent64 changes to kevent_qos for kqueue_kevent_qos. */
  for (int i = 0; i < nchanges; i++)
    kevent64_to_kevent_qos (&changes64[i], &changes[i]);

  ret = kqueue_kevent_qos (kq, changes, nchanges, events, nevents,
                           NULL, NULL, flags);
  if (ret < 0)
    {
      saved_errno = errno;
      goto out;
    }

  /* Translate kevent_qos events to kevent64 for caller. */
  for (int i = 0; i < ret; i++)
    kevent_qos_to_kevent64 (&events[i], &events64[i]);

 out:
  if (changes != changes_buf)
    free (changes);
  if (events != events_buf)
    free (events);

  unsafe_exit ();
  errno = saved_errno;

  return ret;
}

/* Workloops are not recorded (TODO) */
int
xnd_kqueue_kevent_id (kqueue_id_t id, const struct kevent_qos_s *changes,
                      int nchanges, struct kevent_qos_s *events,
                      int nevents, void *data_out, size_t *data_size,
                      unsigned int flags)
{
  static bool warned = false;

  if (!xnd_atomic_xchg_relaxed (&warned, true))
    xnd_warn ("kevent_id: workloop kevents are not restored\n");
  return kevent_id (id, changes, nchanges, events, nevents, data_out,
                    data_size, flags);
}

void
xnd_kqueue_changelist (struct xnd_kqueue *kq,
                       const struct kevent_qos_s *changes, int nchanges)
{
  int nout;
  struct kevent_qos_s out_buf[KQ_OUT_STACK_COUNT], *out = out_buf;

  xnd_assert (kq != NULL);
  if (nchanges <= 0)
    return;

  kqueue_lock (kq);
  if (nchanges > KQ_OUT_STACK_COUNT)
    {
      out = malloc (nchanges * sizeof (*out));
      if (__xnd_unlikely (out == NULL))
        {
          xnd_perror ("Failed to allocate kevent output buffer");
          xnd_abort ();
        }
    }

  nout = kqueue_kevent_locked (kq, changes, nchanges, out,
                               KEVENT_FLAG_IMMEDIATE);

  if (__xnd_unlikely (nout < 0))
    xnd_perror ("Failed to submit kevent changelist");

  for (int i = 0; i < nout; i++)
    if (__xnd_unlikely (out[i].data != 0))
      kevent_change_error (&out[i]);

  if (out != out_buf)
    free (out);

  kqueue_unlock (kq);
}

/* Submit at most KQ_OUT_STACK_COUNT changes without recording them,
   logging every failure. Returns the number of changes that failed, or
   -1 with errno set if the whole call failed. */
static int
kqueue_submit_locked (struct xnd_kqueue *kq,
                      const struct kevent_qos_s *changes, int nchanges)
{
  int ret, nerror = 0;
  struct kevent_qos_s out[KQ_OUT_STACK_COUNT];

  kqueue_assert_owner (kq);
  xnd_assert (nchanges <= KQ_OUT_STACK_COUNT);

  ret = kqueue_syscall (kq, changes, nchanges, out, nchanges, NULL, NULL,
                        KEVENT_FLAG_ERROR_EVENTS | KEVENT_FLAG_IMMEDIATE);
  if (ret < 0)
    return ret;

  for (int i = 0; i < ret; i++)
    if (out[i].data != 0)
      {
        /* Non-zero kevent data indicates an error. */
        nerror++;
        kevent_change_error (&out[i]);
      }

  /* Returned number of changes that failed. */
  return nerror;
}

/* Submit kevent change batches for restore or for replay without
   changing the recorded knote. */
static void
kqueue_resubmit_locked (struct xnd_kqueue *kq, bool replay)
{
  bool submit;
  int ret, count = 0;
  struct xnd_knote *kn;
  const struct xnd_kfilter_ops *ops;
  struct kevent_qos_s changes[KQ_OUT_STACK_COUNT];

  kqueue_assert_owner (kq);
  TAILQ_FOREACH (kn, &kq->kq_klist, kn_link)
    {
      submit = false;
      ops = kfilter_ops (kn->kn_filter);
      xnd_assert (ops != NULL);

      if (replay)
        {
          if (ops->replay (kn, &changes[count]))
            submit = true;
        }
      else if (ops->restore (kn, &changes[count]))
        submit = true;

      if (submit && ++count == KQ_OUT_STACK_COUNT)
        {
          ret = kqueue_submit_locked (kq, changes, count);
          if (ret < 0)
            xnd_perror ("Failed to submit kevent changes");
          count = 0;
        }
    }

  /* Leftover kevents need to be submitted. */
  if (count > 0)
    {
      ret = kqueue_submit_locked (kq, changes, count);
      if (ret < 0)
        xnd_perror ("Failed to submit kevent changes");
    }
}

/* Fill a change that only enables or disables an existing knote. The
   kernel calls the filter's touch routine for every change to an
   existing knote (kevent_register), so the recorded filter inputs are
   passed unchanged: EVFILT_USER keeps its data, and EVFILT_TIMER is
   re-armed with its recorded interval. */
static void
knote_to_toggle (const struct xnd_knote *kn, bool enable,
                 struct kevent_qos_s *kev)
{
  knote_to_kevent (kn, kev);
  kev->flags = ((enable ? EV_ENABLE : EV_DISABLE)
                | (kn->kn_flags & EV_UDATA_SPECIFIC));
}

/* Submit changes without recording them. ENOENT is expected (a
   one-shot knote delivered to a thread that hasn't recorded the
   delivery yet), other failures are logged. */
static void
kqueue_toggle_submit_locked (struct xnd_kqueue *kq,
                             const struct kevent_qos_s *changes, int nchanges)
{
  int i, nout;
  struct kevent_qos_s out[KQ_OUT_STACK_COUNT];

  nout = kqueue_syscall (kq, changes, nchanges, out, nchanges, NULL, NULL,
                         KEVENT_FLAG_ERROR_EVENTS | KEVENT_FLAG_IMMEDIATE);
  if (nout < 0)
    xnd_perror ("Failed to submit kevent changes");

  for (i = 0; i < nout; i++)
    if (out[i].data != 0 && out[i].data != ENOENT)
      kevent_change_error (&out[i]);
}

/* Enable or disable, in the kernel only, every knote whose record is
   enabled. The records are not changed. */
static void
kqueue_toggle_locked (struct xnd_kqueue *kq, bool enable)
{
  int count = 0;
  struct xnd_knote *kn;
  struct kevent_qos_s changes[KQ_OUT_STACK_COUNT];

  kqueue_assert_owner (kq);
  TAILQ_FOREACH (kn, &kq->kq_klist, kn_link)
    {
      if (kn->kn_disabled)
        continue;
      knote_to_toggle (kn, enable, &changes[count]);
      if (++count == KQ_OUT_STACK_COUNT)
        {
          kqueue_toggle_submit_locked (kq, changes, count);
          count = 0;
        }
    }
  if (count > 0)
    kqueue_toggle_submit_locked (kq, changes, count);
}

void
xnd_kqueue_suspend (struct xnd_kqueue *kq)
{
  xnd_assert (kq != NULL);
  kqueue_lock (kq);
  kqueue_toggle_locked (kq, false);
}

void
xnd_kqueue_resume_after_suspend (struct xnd_kqueue *kq)
{
  xnd_assert (kq != NULL);
  kqueue_toggle_locked (kq, true);
  kqueue_unlock (kq);
}

void
xnd_kqueue_resume_after_restore (struct xnd_kqueue *kq)
{
  xnd_assert (kq != NULL);
  kqueue_unlock (kq);
}

/* Retrieve a unique ident for a filter = EVFILT_USER in order to generate
   a kevent that is guaranteed to be unique. */
uint64_t
xnd_kqueue_unique_ident (struct xnd_kqueue *kq)
{
  uint64_t ident = 0;
  struct xnd_knote *kn;

  /* Other filters' idents have meanings (a descriptor, a pid...) */
  kqueue_assert_owner (kq);

  /* Retrive unique ident by taking max + 1 of all knotes with
     kn->kn_filter == filter.

     FIXME: If the assert ever fails, a more involved implementation
     could guarantee a unique ident (e.g. sort the list of all idents
     from kn->kn_ident where kn->kn_filter == filter; unique ident
     is given by idents[i] + 1 where idents[i + 1] - idents[i] != 1,
     or guess and check brute-force, etc.) */

  TAILQ_FOREACH (kn, &kq->kq_klist, kn_link)
    if (kn->kn_filter == EVFILT_USER && kn->kn_ident >= ident)
      {
        xnd_assert (kn->kn_ident != UINT64_MAX);
        ident = kn->kn_ident + 1;
      }

  return ident;
}

int
xnd_kqueue_submit (struct xnd_kqueue *kq, const struct kevent_qos_s *changes,
                   int nchanges)
{
  int count, ret, nerror = 0;

  xnd_assert (kq != NULL);
  kqueue_assert_owner (kq);

  for (int i = 0; i < nchanges; i += count)
    {
      count = min (nchanges - i, KQ_OUT_STACK_COUNT);
      ret = kqueue_submit_locked (kq, &changes[i], count);
      if (ret < 0)
        {
          nerror = -1;
          break;
        }
      nerror += ret;
    }

  return nerror;
}

void
xnd_kqueue_restore (struct xnd_kqueue *kq)
{
  xnd_assert (kq != NULL);
  kqueue_resubmit_locked (kq, false);
}

void
xnd_kqueue_replay (struct xnd_kqueue *kq)
{
  xnd_assert (kq != NULL);
  kqueue_lock (kq);
  kqueue_resubmit_locked (kq, true);
  kqueue_unlock (kq);
}

/* Apply the kernel's post-delivery rules (knote_process in
   kern_event.c) to the records. Makes no assumption about the caller
   or the kqueue type. */
void
xnd_kqueue_eventlist (struct xnd_kqueue *kq,
                      const struct kevent_qos_s *events, int nevents)
{
  struct xnd_knote *kn;
  const struct kevent_qos_s *ev;
  const struct xnd_kfilter_ops *ops;

  xnd_assert (kq != NULL);
  kqueue_lock (kq);
  for (ev = events; ev != events + nevents; ev++)
    {
      /* An EV_ERROR event reports a change, not a delivery */
      if ((ev->flags & EV_ERROR) != 0)
        continue;

      kn = klist_find (&kq->kq_klist, ev);
      if (kn == NULL)
        continue;

      /* The kernel drops every one-shot knote on delivery */
      if ((kn->kn_flags & EV_ONESHOT) != 0)
        {
          klist_remove (&kq->kq_klist, kn);
          knote_free (kn);
          continue;
        }

      /* and disables EV_DISPATCH knotes after delivery */
      if ((kn->kn_flags & EV_DISPATCH) != 0)
        kn->kn_disabled = 1;

      ops = kfilter_ops (kn->kn_filter);
      if (ops != NULL && ops->deliver != NULL)
        ops->deliver (kn, ev);
    }

  kqueue_unlock (kq);
}

void
xnd_kqueue_free (struct xnd_kqueue *kq)
{
  struct xnd_knote *kn, *next;

  xnd_assert (kq != NULL);

  /* Acquire the kqueue lock before freeing knotes. */
  kqueue_lock (kq);

  /* Free all knotes. */
  TAILQ_FOREACH_SAFE (kn, &kq->kq_klist, kn_link, next)
    knote_free (kn);

  TAILQ_INIT (&kq->kq_klist);
  kqueue_unlock (kq);
}
