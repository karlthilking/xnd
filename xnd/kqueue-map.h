/* kqueue-map.h */
#ifndef XND_KQUEUE_MAP_H
#define XND_KQUEUE_MAP_H

#include <stdint.h>
#include <stdlib.h>

#include "common/murmur3.h"
#include "kevent.h"

TAILQ_HEAD (kq_bucket, xnd_kqueue);

struct kq_map
{
  size_t used_slots;
  size_t used_buckets;
  size_t total_buckets;
  struct kq_bucket *buckets;
};

#define kq_map_foreach(kq, map)                 \
  for ((kq) = kq_map_first ((map));             \
       (kq) != NULL;                            \
       (kq) = kq_map_next ((map), (kq)))

/* kq_map_foreach_safe allows the kqueue iterator to be removed or freed
   in the body of the loop. However, insertion (causing kq_map_resize) or
   arbitrary deletion (kq_map_delete on another kqueue) are not safe. */
#define kq_map_foreach_safe(kq, map, tmp)                       \
  for ((kq) = kq_map_first ((map));                             \
       (kq) != NULL && ((tmp) = kq_map_next ((map), (kq)), 1);  \
       (kq) = (tmp))

__BEGIN_DECLS

__nonnull__ ((1))
static inline size_t
kq_map_index (struct kq_map *map, kqueue_id_t kqid)
{
  return fmix64 (kqid) % map->total_buckets;
}

__nonnull__ ((1))
static inline struct xnd_kqueue *
kq_map_first (struct kq_map *map)
{
  struct xnd_kqueue *kq;

  for (size_t i = 0; i < map->total_buckets; i++)
    if ((kq = TAILQ_FIRST (&map->buckets[i])) != NULL)
      return kq;

  return NULL;
}

__nonnull__ ((1, 2))
static inline struct xnd_kqueue *
kq_map_next (struct kq_map *map, struct xnd_kqueue *kq)
{
  size_t index;
  struct xnd_kqueue *next;

  if ((next = TAILQ_NEXT (kq, kq_link)) != NULL)
    return next;

  index = kq_map_index (map, kq->kq_id);
  for (size_t i = index + 1; i < map->total_buckets; i++)
    if ((next = TAILQ_FIRST (&map->buckets[i])) != NULL)
      return next;

  /* NULL if kq was the last element in the map. */
  return NULL;
}

int kq_map_init (struct kq_map *, size_t)
  __nonnull__ ((1));
int kq_map_free (struct kq_map *)
  __nonnull__ ((1));

int kq_map_insert (struct kq_map *, struct xnd_kqueue *)
  __nonnull__ ((1, 2));
int kq_map_lookup (struct kq_map *, kqueue_id_t, struct xnd_kqueue **)
  __nonnull__ ((1, 3));
int kq_map_delete (struct kq_map *, struct xnd_kqueue *)
  __nonnull__ ((1, 2));

__END_DECLS

#endif /* XND_KQUEUE_MAP_H */
