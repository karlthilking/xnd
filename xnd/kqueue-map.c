/* kqueue-map.c */
#include <sys/queue.h>
#include "common/murmur3.h"
#include "kqueue-map.h"
#include "kevent.h"

static inline bool
kq_key_equal (kq_key_t *a, kq_key_t *b)
{
  return a->type == KQ_KEY_FD
    ? b->type == KQ_KEY_FD && a->fd == b->fd
    : b->type == KQ_KEY_ID && a->id == b->id;
}

static inline struct kq_map_slot *
kq_bucket_find (struct kq_bucket *bucket, kq_key_t *key)
{
  struct kq_map_slot *slot;

  TAILQ_FOREACH (slot, bucket, link)
    if (kq_key_equal (&slot->key, key))
      return slot;

  return NULL;
}

static inline size_t
kq_map_index (struct kq_map *map, kq_key_t *key)
{
  return key->type == KQ_KEY_FD
    ? (size_t) fmix32 ((uint32_t) key->fd) % map->total_buckets
    : (size_t) fmix64 (key->id) % map->total_buckets;
}

int
kq_map_init (struct kq_map *map, size_t size)
{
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
  struct kq_map_slot *slot, *next;

  for (size_t i = 0; map->used_slots > 0; i++)
    {
      if (TAILQ_EMPTY (&map->buckets[i]))
        continue;
      map->used_buckets--;
      TAILQ_FOREACH_SAFE (slot, &map->buckets[i], link, next)
        {
          free (slot);
          map->used_slots--;
        }
    }

  free (exchange (map->buckets, NULL));
  map->total_buckets = 0;
  return 0;
}

int
kq_map_insert (struct kq_map *map, kq_key_t *key, struct xnd_kqueue *kq)
{
  struct kq_map_slot *slot;
  size_t index = kq_map_index (map, key);

  slot = malloc (sizeof (*slot));
  if (slot == NULL)
    return -1;

  slot->key = *key;
  slot->kq = kq;

  map->used_slots++;
  if (TAILQ_EMPTY (&map->buckets[index]))
    map->used_buckets++;

  TAILQ_INSERT_TAIL (&map->buckets[index], slot, link);
  return 0;
}

int
kq_map_update (struct kq_map *map, kq_key_t *key, struct xnd_kqueue *kq)
{
  struct kq_map_slot *slot;
  size_t index = kq_map_index (map, key);

  if ((slot = kq_bucket_find (&map->buckets[index], key)) != NULL)
    {
      slot->kq = kq;
      return 0;
    }

  return -1;
}

int
kq_map_lookup (struct kq_map *map, kq_key_t *key, struct xnd_kqueue **kq)
{
  struct kq_map_slot *slot;
  size_t index = kq_map_index (map, key);

  if ((slot = kq_bucket_find (&map->buckets[index], key)) != NULL)
    {
      *kq = slot->kq;
      return 0;
    }

  return -1;
}

int
kq_map_delete (struct kq_map *map, kq_key_t *key)
{
  struct kq_map_slot *slot;
  size_t index = kq_map_index (map, key);

  if ((slot = kq_bucket_find (&map->buckets[index], key)) != NULL)
    {
      TAILQ_REMOVE (&map->buckets[index], slot, link);
      free (slot);

      map->used_slots--;
      if (TAILQ_EMPTY (&map->buckets[index]))
        map->used_buckets--;

      return 0;
    }

  return -1;
}
