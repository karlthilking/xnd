/* kqueue-map.c */
#include <sys/queue.h>
#include "kqueue-map.h"
#include "kevent.h"

static inline struct xnd_kqueue *
kq_bucket_find (struct kq_bucket *bucket, kqueue_id_t kqid)
{
  struct xnd_kqueue *kq;

  TAILQ_FOREACH (kq, bucket, kq_link)
    if (kq->kq_id == kqid)
      return kq;

  return NULL;
}

/* Double the allocation size of the kqueue map. Should be called if
   the kqueue map load factor reaches 1. */
static int
kq_map_resize (struct kq_map *map)
{
  struct xnd_kqueue *kq;
  struct kq_bucket *mem;
  size_t index, size, osize = map->total_buckets;

  size = osize * 2;
  if (mem = malloc (size * sizeof (*mem)), mem == NULL)
    return -1;
  for (size_t i = 0; i < size; i++)
    TAILQ_INIT (&mem[i]);

  /* map->buckets = new allocation, mem = old allocation */
  swap (map->buckets, mem);
  map->used_buckets = 0;
  map->total_buckets = size;

  for (size_t i = 0; i < osize; i++)
    while ((kq = TAILQ_FIRST (&mem[i])) != NULL)
      {
        /* Remove from old tailq. */
        TAILQ_REMOVE (&mem[i], kq, kq_link);

        /* Rehash key and insert into new tailq. Increment used_buckets
           if the bucket is empty before insertion. */
        index = kq_map_index (map, kq->kq_id);
        if (TAILQ_EMPTY (&map->buckets[index]))
          map->used_buckets++;
        TAILQ_INSERT_TAIL (&map->buckets[index], kq, kq_link);
      }

  /* Free old allocation. */
  free (mem);
  return 0;
}

int
kq_map_init (struct kq_map *map, size_t size)
{
  xnd_assert (size != 0);

  map->buckets = malloc (size * sizeof (struct kq_bucket));
  if (map->buckets == NULL)
    return -1;

  map->used_slots = 0;
  map->used_buckets = 0;
  map->total_buckets = size;

  for (size_t i = 0; i < map->total_buckets; i++)
    TAILQ_INIT (&map->buckets[i]);

  return 0;
}

int
kq_map_free (struct kq_map *map)
{
  map->used_slots = 0;
  map->used_buckets = 0;
  map->total_buckets = 0;
  free (exchange (map->buckets, NULL));

  return 0;
}

int
kq_map_insert (struct kq_map *map, struct xnd_kqueue *kq)
{
  size_t index;

  xnd_assert (map->total_buckets != 0);
  xnd_assert (kq->kq_type == KQ_TYPE_WORKLOOP);

  /* Check if key already exists. If so, return -1. */
  index = kq_map_index (map, kq->kq_id);
  if (kq_bucket_find (&map->buckets[index], kq->kq_id) != NULL)
    return -1;

  /* Resize if load factor >= 1. */
  if (map->used_slots >= map->total_buckets)
    if (kq_map_resize (map) == 0)
      /* Recalculate index if resize was successful. */
      index = kq_map_index (map, kq->kq_id);

  map->used_slots++;
  if (TAILQ_EMPTY (&map->buckets[index]))
    map->used_buckets++;

  TAILQ_INSERT_TAIL (&map->buckets[index], kq, kq_link);
  return 0;
}

int
kq_map_lookup (struct kq_map *map, kqueue_id_t kqid, struct xnd_kqueue **kqptr)
{
  int ret = -1;
  size_t index;
  struct xnd_kqueue *kq = NULL;

  xnd_assert (map->total_buckets != 0);
  index = kq_map_index (map, kqid);

  if ((kq = kq_bucket_find (&map->buckets[index], kqid)) != NULL)
    {
      ret = 0;
      *kqptr = kq;
    }

  return ret;
}

int
kq_map_delete (struct kq_map *map, struct xnd_kqueue *kq)
{
  size_t index;

  xnd_assert (map->total_buckets != 0);
  xnd_assert (kq->kq_type == KQ_TYPE_WORKLOOP);

  index = kq_map_index (map, kq->kq_id);
  xnd_assert (kq_bucket_find (&map->buckets[index], kq->kq_id) == kq);

  map->used_slots--;
  TAILQ_REMOVE (&map->buckets[index], kq, kq_link);
  if (TAILQ_EMPTY (&map->buckets[index]))
    map->used_buckets--;

  return 0;
}
