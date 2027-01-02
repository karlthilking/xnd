/* kevent.h */
#ifndef XND_KEVENT_H
#define XND_KEVENT_H
#include <stdbool.h>
#include <stdint.h>
#include <sys/event.h>
#include <sys/queue.h>

#include "common/compiler.h"
#include "kevent-defs.h"
#include "synch/xnd-ulock.h"

#define KQ_TYPE_WORKQ     (1)
#define KQ_TYPE_FILE      (2)
#define KQ_TYPE_WORKLOOP  (3)

/* Sentinel kqueue descriptor number of the default workqueue kqueue */
#define KQFD_WORKQ (-1)

/* Types are prefixed with xnd_ because <sys/event.h> already defines
   struct knote and struct klist (an SLIST_HEAD).

   A record holds a knote's registration state, never the fields of a
   delivered event. */
struct xnd_knote
{
  uint64_t kn_ident;  /* event identifier */
  int16_t kn_filter;  /* event filter */
  uint16_t kn_flags;  /* behavior flags from creation (no EV_ADD,
                         EV_DELETE, EV_ENABLE, EV_DISABLE, EV_RECEIPT,
                         EV_ERROR or EV_VANISHED) */
  int32_t kn_qos;     /* quality of service */
  uint64_t kn_udata;  /* opaque user data */
  uint32_t kn_fflags; /* filter-specific input flags */
  int64_t kn_data;    /* filter-specific input data */
  uint64_t kn_ext[4]; /* filter-specific extensions */

  /* knote state bits
     kn_disabled: disabled by EV_DISABLE or EV_DISPATCH
     kn_triggered: triggered with NOTE_TRIGGER */
  uint8_t kn_disabled : 1,
    kn_triggered : 1,
    kn_unused : 6;

  /* tailq linkage with xnd_klist */
  TAILQ_ENTRY (xnd_knote) kn_link;
};
TAILQ_HEAD (xnd_klist, xnd_knote);

struct xnd_kqueue
{
  struct xnd_klist kq_klist;
  struct xnd_ulock kq_lock;
  union
  {
    int kq_fd;
    kqueue_id_t kq_id;
  };
  uint8_t kq_type;                  /* WORKQ, FILE, or, WORKLOOP */
  TAILQ_ENTRY (xnd_kqueue) kq_link; /* kq_map bucket linkage */
};

__nonnull__ ((1, 2))
static inline void
kevent64_to_kevent_qos (const struct kevent64_s *kev64,
                        struct kevent_qos_s *kev_qos)
{
  kev_qos->ident  = kev64->ident;
  kev_qos->filter = kev64->filter;
  kev_qos->flags  = kev64->flags;
  kev_qos->fflags = kev64->fflags;
  kev_qos->data   = kev64->data;
  kev_qos->udata  = kev64->udata;
  kev_qos->ext[0] = kev64->ext[0];
  kev_qos->ext[1] = kev64->ext[1];

  /* Fields in kevent_qos_s which aren't in kevent64_s */
  kev_qos->qos    = 0;
  kev_qos->xflags = 0;
  kev_qos->ext[2] = 0;
  kev_qos->ext[3] = 0;
}

__nonnull__ ((1, 2))
static inline void
kevent_qos_to_kevent64 (const struct kevent_qos_s *kev_qos,
                        struct kevent64_s *kev64)
{
  kev64->ident  = kev_qos->ident;
  kev64->filter = kev_qos->filter;
  kev64->flags  = kev_qos->flags;
  kev64->fflags = kev_qos->fflags;
  kev64->data   = kev_qos->data;
  kev64->udata  = kev_qos->udata;
  kev64->ext[0] = kev_qos->ext[0];
  kev64->ext[1] = kev_qos->ext[1];
}

__BEGIN_DECLS

/* The default workqueue kqueue (KEVENT_FLAG_WORKQ) */
struct xnd_kqueue *xnd_kqueue_workq (void);

/* Interposers: the system call's own arguments. kevent.c finds the
   kqueue the call addresses; on a recorded kqueue it submits the
   changelist and records the changes that succeeded, reporting
   results as the kernel would. Other calls pass through. */
int xnd_kqueue_kevent_qos (int, const struct kevent_qos_s *, int,
                           struct kevent_qos_s *, int, void *, size_t *,
                           unsigned int);
int xnd_kqueue_kevent64 (int, const struct kevent64_s *, int,
                         struct kevent64_s *, int, unsigned int,
                         const struct timespec *);
int xnd_kqueue_kevent_id (kqueue_id_t, const struct kevent_qos_s *, int,
                          struct kevent_qos_s *, int, void *, size_t *,
                          unsigned int);

/* workq.c: submit and record a kevent thread's changelist on return;
   failures are logged */
void xnd_kqueue_changelist (struct xnd_kqueue *,
                            const struct kevent_qos_s *, int);

/* Record events delivered from a kqueue */
void xnd_kqueue_eventlist (struct xnd_kqueue *,
                           const struct kevent_qos_s *, int);

/* Locks the kqueue and disables every enabled knote in the kernel.
   Thereafter, no changes can be submitted and no event will be delivered
   until xnd_kqueue_resume_* is called. */
void xnd_kqueue_suspend (struct xnd_kqueue *);

/* Called when resuming the kqueue in the same process (resume after a
   checkpoint rather than resume after restart). Re-enables knotes where
   kn_disabled = 0 and unlocks the kqueue. */
void xnd_kqueue_resume_after_suspend (struct xnd_kqueue *);

/* Called when resuming the kqueue after a restart. knotes were already
   re-registered by xnd_kqueue_restore, so xnd_kqueue_resume_after_restore
   only needs to unlock the kqueue. */
void xnd_kqueue_resume_after_restore (struct xnd_kqueue *);

/* An ident no recorded knote of the filter uses (EVFILT_USER only) */
uint64_t xnd_kqueue_unique_ident (struct xnd_kqueue *);
/* Submit changes without recording them; returns the number that
   failed (each is logged), or -1 with errno set */
int xnd_kqueue_submit (struct xnd_kqueue *, const struct kevent_qos_s *,
                       int);
/* Phase 1: re-add every knote that can be re-added without firing */
void xnd_kqueue_restore (struct xnd_kqueue *);
/* Phase 2: re-add or fire the rest */
void xnd_kqueue_replay (struct xnd_kqueue *);

/* Free every record at exit */
void xnd_kqueue_free (struct xnd_kqueue *);

__END_DECLS

#endif /* XND_KEVENT_H */
