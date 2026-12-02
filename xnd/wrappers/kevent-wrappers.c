/* kevent-wrappers.c */
#include <sys/event.h>

#include "xnd/xnd.h"
#include "xnd/interpose.h"
#include "xnd/kevent.h"

/* kevent.c decides which calls are recorded and which pass through */

static int
kevent_qos_hook (int kq, const struct kevent_qos_s *changes, int nchanges,
                 struct kevent_qos_s *events, int nevents, void *data,
                 size_t *data_size, unsigned int flags)
{
  return xnd_kqueue_kevent_qos (kq, changes, nchanges, events, nevents,
                                data, data_size, flags);
}
INTERPOSE (kevent_qos_hook, kevent_qos);

static int
kevent_id_hook (kqueue_id_t id, const struct kevent_qos_s *changes,
                int nchanges, struct kevent_qos_s *events, int nevents,
                void *data, size_t *data_size, unsigned int flags)
{
  return xnd_kqueue_kevent_id (id, changes, nchanges, events, nevents,
                               data, data_size, flags);
}
INTERPOSE (kevent_id_hook, kevent_id);

static int
kevent64_hook (int kq, const struct kevent64_s *changes, int nchanges,
               struct kevent64_s *events, int nevents,
               unsigned int flags, const struct timespec *timeout)
{
  return xnd_kqueue_kevent64 (kq, changes, nchanges, events, nevents,
                              flags, timeout);
}
INTERPOSE (kevent64_hook, kevent64);
