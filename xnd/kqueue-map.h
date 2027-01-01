/* kqueue-map.h */
#ifndef XND_KQUEUE_MAP_H
#define XND_KQUEUE_MAP_H

#include <stdint.h>
#include <stdlib.h>

#include "kevent.h"

typedef struct kq_key
{
  enum { KQ_KEY_FD, KQ_KEY_ID } type;
  union
  {
    int fd;
    kqueue_id_t id;
  };
} kq_key_t;

struct kq_map_slot
{
  kq_key_t key;
  struct xnd_kqueue *kq;
  TAILQ_ENTRY (kq_map_slot) link;
};
TAILQ_HEAD (kq_bucket, kq_map_slot);

struct kq_map
{
  size_t used_slots;
  size_t used_buckets;
  size_t total_buckets;
  struct kq_bucket *buckets;
};

#define kq_map_fdop(op, map, kqfd, ...)             \
  ({ kq_key_t __key;                                \
    __key.type = KQ_KEY_FD;                         \
    __key.fd = (int) (kqfd);                        \
    kq_map_##op ((map), &__key, ##__VA_ARGS__); })
#define kq_map_idop(op, map, kqid, ...)             \
  ({ kq_key_t __key;                                \
    __key.type = KQ_KEY_FD;                         \
    __key.id = (kqueue_id_t) (kqid);                \
    kq_map_##op ((map), &__key, ##__VA_ARGS__); })

#define kq_map_insert_fd(map, fd, kq) kq_map_fdop (insert, map, fd, kq)
#define kq_map_insert_id(map, id, kq) kq_map_idop (insert, map, id, kq)

#define kq_map_update_fd(map, fd, kq) kq_map_fdop (update, map, fd, kq)
#define kq_map_update_id(map, id, kq) kq_map_idop (update, map, id, kq)

#define kq_map_lookup_fd(map, fd, kq) kq_map_fdop (lookup, map, fd, kq)
#define kq_map_lookup_id(map, id, kq) kq_map_idop (lookup, map, id, kq)

#define kq_map_delete_fd(map, fd) kq_map_fdop (delete, map, fd)
#define kq_map_delete_id(map, id) kq_map_idop (delete, map, id)

__BEGIN_DECLS

int kq_map_init (struct kq_map *, size_t);
int kq_map_free (struct kq_map *);

int kq_map_insert (struct kq_map *, kq_key_t *, struct xnd_kqueue *);
int kq_map_update (struct kq_map *, kq_key_t *, struct xnd_kqueue *);
int kq_map_lookup (struct kq_map *, kq_key_t *, struct xnd_kqueue **);
int kq_map_delete (struct kq_map *, kq_key_t *);

__END_DECLS

#endif /* XND_KQUEUE_MAP_H */
