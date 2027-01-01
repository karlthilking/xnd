/* tst-kqueue-map.c */
#include <stdio.h>
#include <stdlib.h>
#include <sys/event.h>

#include "common/xalloc.h"
#include "common/xunistd.h"
#include "tst-support.h"
#include "synch/xnd-ulock.h"
#include "kevent.h"
#include "kqueue-map.h"

#define TEST_NAME "tst-kqueue-map"

#ifndef KQ_MAP_SIZE
# define KQ_MAP_SIZE 256
#endif

static int test_kq_map_kqueue_id (void);
static int test_kq_map_used (void);
static int test_kq_map_update (void);
static int test_kq_map_full (void);
static int test_kq_map_update_noinsert (void);
static int test_kq_map_basic (void);

static inline uint32_t
xor_shift_r (uint32_t k, uint32_t s)
{
  uint32_t x = k;
  for (int i = 0; i * s < 32; i++)
    x = k ^ (x >> s);
  return x;
}

static inline uint32_t
fmix32_r (uint32_t x)
{
  x = xor_shift_r (x, 16);
  x *= 0x7ed1b41dU;
  x = xor_shift_r (x, 13);
  x *= 0xa5cb9243U;
  x = xor_shift_r (x, 16);
  return x;
}

/* Test kqueue map with kqueue_id_t keys. */
static int
test_kq_map_kqueue_id (void)
{
  kqueue_id_t id;
  struct kq_map map;
  struct xnd_kqueue *kq, *kqlist;

  kqlist = xcalloc (KQ_MAP_SIZE, sizeof (*kqlist));
  T_CHECK (kq_map_init (&map, KQ_MAP_SIZE) == 0);

  for (size_t i = 0; i < KQ_MAP_SIZE; i++)
    {
      id = (kqueue_id_t) arc4random ();
      kqlist[i].kq_handle.id = id;
      T_CHECK (map.used_slots == i);
      T_CHECK (kq_map_insert_id (&map, id, &kqlist[i]) == 0);
    }

  for (size_t i = 0; i < KQ_MAP_SIZE; i++)
    {
      id = kqlist[i].kq_handle.id;

      /* Check that lookup returns 0 and returns the correct kqueue. */
      T_CHECK (kq_map_lookup_id (&map, id, &kq) == 0);
      T_CHECK (kq == &kqlist[i]);
      T_CHECK (kq->kq_handle.id == id);

      /* Calling kq_map_*_fd instead of kq_map_*_id should fail. */
      T_CHECK (kq_map_lookup_fd (&map, id, &kq) != 0);
      T_CHECK (kq_map_delete_fd (&map, id) != 0);

      /* Update to the next kqueue, check lookup. */
      T_CHECK (kq_map_update_id (&map, id, &kqlist[i + 1]) == 0);
      T_CHECK (kq_map_lookup_id (&map, id, &kq) == 0);
      T_CHECK (kq == &kqlist[i + 1]);

      /* Delete. */
      T_CHECK (kq_map_delete_id (&map, id) == 0);
    }

  T_CHECK (kq_map_free (&map) == 0);
  T_CHECK (map.used_slots == 0);
  T_CHECK (map.used_buckets == 0);

  free (kqlist);
  return 0;
}

/* Test kqueue map used_slots and used_buckets accounting. */
static int
test_kq_map_used (void)
{
  int kqfd;
  struct kq_map map;
  struct xnd_kqueue *kqlist;

  kqlist = xcalloc (KQ_MAP_SIZE, sizeof (*kqlist));
  T_CHECK (kq_map_init (&map, KQ_MAP_SIZE) == 0);
  T_CHECK (map.total_buckets == KQ_MAP_SIZE);

  T_CHECK (map.used_slots == 0);
  T_CHECK (map.used_buckets == 0);

  /* Insert all kqueue's with the a kqfd s.t. hash (kqfd) % n == i,
     check that map.used_buckets == 1. */
  for (size_t i = 0; i < 25; i++)
    {
      kqfd = fmix32_r (i * KQ_MAP_SIZE);
      T_CHECK (map.used_slots == i);
      T_CHECK (kq_map_insert_fd (&map, kqfd, &kqlist[i]) == 0);
      T_CHECK (map.used_buckets == 1);
    }

  /* Delete entries one at a time, map.used_slots should be
     decremented by 1 until map.used_slots == 0. map.used_buckets
     should be equal to 1 until the last slot is deleted. */
  for (size_t i = 0; i < 25; i++)
    {
      kqfd = fmix32_r (i * KQ_MAP_SIZE);
      T_CHECK (map.used_buckets == 1);
      T_CHECK (map.used_slots == 25 - i);
      T_CHECK (kq_map_delete_fd (&map, kqfd) == 0);
    }

  /* map.used_slots and map.used_buckets should be zero. */
  T_CHECK (map.used_slots == 0);
  T_CHECK (map.used_buckets == 0);

  /* Insert before calling kq_map_free. */
  for (size_t i = 0; i < KQ_MAP_SIZE; i++)
    {
      kqfd = i;
      T_CHECK (kq_map_insert_fd (&map, kqfd, &kqlist[i]) == 0);
    }

  T_CHECK (kq_map_free (&map) == 0);
  T_CHECK (map.used_slots == 0);
  T_CHECK (map.used_buckets == 0);

  free (kqlist);
  return 0;
}

static int
test_kq_map_update (void)
{
  struct kq_map map;
  struct xnd_kqueue *kq, *kqlist;

  kqlist = xcalloc (1024, sizeof (*kqlist));
  T_CHECK (kq_map_init (&map, 1) == 0);
  T_CHECK (kq_map_insert_fd (&map, 0, &kqlist[0]) == 0);

  for (int i = 0; i < 1024; i++)
    {
      T_CHECK (kq_map_lookup_fd (&map, 0, &kq) == 0);
      T_CHECK (kq == &kqlist[i]);
      T_CHECK (kq_map_update_fd (&map, 0, &kqlist[i + 1]) == 0);
    }

  T_CHECK (kq_map_free (&map) == 0);
  free (kqlist);
  return 0;
}

static int
test_kq_map_full (void)
{
  int *kqfd;
  struct xnd_kqueue *kq, *kqlist;
  struct kq_map map;

  kqfd = xmalloc (KQ_MAP_SIZE * sizeof (*kqfd));
  kqlist = xcalloc (KQ_MAP_SIZE, sizeof (*kqlist));

  /* map->size = KQ_MAP_SIZE / 2 */
  T_CHECK (kq_map_init (&map, KQ_MAP_SIZE / 2) == 0);

  for (size_t i = 0; i < KQ_MAP_SIZE; i++)
    {
      T_CHECK ((kqfd[i] = kqueue ()) != -1);
      kqlist[i].kq_handle.fd = kqfd[i];

      /* Insert should succeed even with i > map->size. */
      T_CHECK (kq_map_insert_fd (&map, kqfd[i], &kqlist[i]) == 0);
    }

  for (size_t i = 0; i < KQ_MAP_SIZE; i++)
    {
      /* Lookup should return 0 and set kq to &kqlist[i]. */
      T_CHECK (kq_map_lookup_fd (&map, kqfd[i], &kq) == 0);
      T_CHECK (kq == &kqlist[i]);
      T_CHECK (kq->kq_handle.fd == kqfd[i]);
    }

  T_CHECK (kq_map_free (&map) == 0);
  for (size_t i = 0; i < KQ_MAP_SIZE; i++)
    xclose (kqfd[i]);

  free (kqfd);
  free (kqlist);
  return 0;
}

static int
test_kq_map_update_noinsert (void)
{
  int *kqfd;
  struct kq_map map;
  struct xnd_kqueue kq = {0};

  kqfd = xmalloc (KQ_MAP_SIZE * sizeof (*kqfd));
  for (size_t i = 0; i < KQ_MAP_SIZE; i++)
    T_CHECK ((kqfd[i] = kqueue ()) != -1);

  T_CHECK (kq_map_init (&map, KQ_MAP_SIZE * 2) == 0);
  for (size_t i = 0; i < KQ_MAP_SIZE; i++)
    /* Update before insert should fail. */
    T_CHECK (kq_map_update_fd (&map, kqfd[i], &kq) != 0);

  T_CHECK (kq_map_free (&map) == 0);
  for (size_t i = 0; i < KQ_MAP_SIZE; i++)
    xclose (kqfd[i]);

  free (kqfd);
  return 0;
}

static int
test_kq_map_basic (void)
{
  int *kqfd;
  struct xnd_kqueue *kq, *kqlist;
  struct kq_map map;

  kqfd = xmalloc (KQ_MAP_SIZE * sizeof (*kqfd));
  kqlist = xcalloc (KQ_MAP_SIZE, sizeof (*kqlist));

  for (size_t i = 0; i < KQ_MAP_SIZE; i++)
    {
      T_CHECK ((kqfd[i] = kqueue ()) != -1);
      kqlist[i].kq_handle.fd = kqfd[i];
    }

  T_CHECK (kq_map_init (&map, KQ_MAP_SIZE * 2) == 0);
  for (size_t i = 0; i < KQ_MAP_SIZE; i++)
    {
      /* Insert key = kqfd[i], value = kqlist[i]. */
      T_CHECK (kq_map_insert_fd (&map, kqfd[i], &kqlist[i]) == 0);

      /* Check that lookup returns 0, kq == &kqlist[i], and
         kq->kq_handle.fd == kqfd[i]. */
      T_CHECK (kq_map_lookup_fd (&map, kqfd[i], &kq) == 0);
      T_CHECK (kq == &kqlist[i]);
      T_CHECK (kq->kq_handle.fd == kqfd[i]);

      /* Check that delete returns 0. */
      T_CHECK (kq_map_delete_fd (&map, kqfd[i]) == 0);

      /* Update, lookup, and delete should fail after deletion. */
      T_CHECK (kq_map_update_fd (&map, kqfd[i], kq) != 0);
      T_CHECK (kq_map_lookup_fd (&map, kqfd[i], &kq) != 0);
      T_CHECK (kq_map_delete_fd (&map, kqfd[i]) != 0);
    }

  T_CHECK (kq_map_free (&map) == 0);
  for (size_t i = 0; i < KQ_MAP_SIZE; i++)
    xclose (kqfd[i]);

  free (kqfd);
  free (kqlist);
  return 0;
}

static int
do_test (void)
{
  struct subtest tests[] =
    {
      SUBTEST_DECL (test_kq_map_basic),
      SUBTEST_DECL (test_kq_map_update),
      SUBTEST_DECL (test_kq_map_full),
      SUBTEST_DECL (test_kq_map_update_noinsert),
      SUBTEST_DECL (test_kq_map_used),
      SUBTEST_DECL (test_kq_map_kqueue_id),
    };

  for (int i = 0; i < countof (tests); i++)
    if (SUBTEST_CHECK (tests[i]) != 0)
      return 1;

  return 0;
}

#define TEST_FUNCTION do_test
#include "tst-support.c"
