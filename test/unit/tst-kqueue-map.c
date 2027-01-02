/* tst-kqueue-map.c */
#include <stdbool.h>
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

static int test_kq_map_foreach (void);
static int test_kq_map_resize (void);
static int test_kq_map_basic (void);

static int
test_kq_map_foreach (void)
{
  bool *seen;
  size_t steps = 0;
  size_t index;
  struct kq_map map;
  struct xnd_kqueue *kq, *next, **kqlist;

  kqlist = xcalloc (KQ_MAP_SIZE, sizeof (*kqlist));
  T_CHECK (kq_map_init (&map, KQ_MAP_SIZE) == 0);

  for (size_t i = 0; i < KQ_MAP_SIZE; i++)
    {
      kqlist[i] = xcalloc (1, sizeof (struct xnd_kqueue));
      kqlist[i]->kq_id = (kqueue_id_t) i + 1;
      kqlist[i]->kq_type = KQ_TYPE_WORKLOOP;
      T_CHECK (kq_map_insert (&map, kqlist[i]) == 0);
    }
  T_CHECK (map.used_slots == KQ_MAP_SIZE);
  T_CHECK (kq_map_first (&map) != NULL);

  seen = xcalloc (KQ_MAP_SIZE, sizeof (*seen));
  kq_map_foreach (kq, &map)
    {
      steps++;
      index = (size_t) kq->kq_id - 1;
      T_CHECK (index < KQ_MAP_SIZE);
      T_CHECK (kq == kqlist[index]);
      seen[index] = true;
    }

  /* Check that every kqueue entry was seen during kq_map_foreach. */
  T_CHECK (steps == KQ_MAP_SIZE);
  for (size_t i = 0; i < KQ_MAP_SIZE; i++)
    T_CHECK (seen[i]);

  free (seen);

  /* Unlink and free kqueue entries while walking the map. */
  kq_map_foreach_safe (kq, &map, next)
    {
      T_CHECK (kq_map_delete (&map, kq) == 0);
      free (kq);
    }

  T_CHECK (kq_map_free (&map) == 0);

  free (kqlist);
  return 0;
}

static int
test_kq_map_resize (void)
{
  struct kq_map map;
  struct xnd_kqueue *kq, *kqlist;
  size_t size = KQ_MAP_SIZE * 2;

  kqlist = xcalloc (size, sizeof (*kqlist));
  T_CHECK (kq_map_init (&map, KQ_MAP_SIZE) == 0);
  T_CHECK (map.total_buckets == KQ_MAP_SIZE);

  /* Insert size = 2 * KQ_MAP_SIZE kqueue entries. */
  for (size_t i = 0; i < size; i++)
    {
      kqlist[i].kq_id = (kqueue_id_t) i + 1;
      kqlist[i].kq_type = KQ_TYPE_WORKLOOP;
      T_CHECK (kq_map_insert (&map, &kqlist[i]) == 0);
    }

  /* used_slots should be equal to size, and total_buckets should have
     exceeded KQ_MAP_SIZE after resizing in kq_map_insert. */
  T_CHECK (map.used_slots == size);
  T_CHECK (map.total_buckets > KQ_MAP_SIZE);

  /* Verify that lookup, deletion, and reinsertion function correctly
     after kqueue map resize. */
  for (size_t i = 0; i < size; i++)
    {
      /* Lookup kqueue id. */
      T_CHECK (kq_map_lookup (&map, kqlist[i].kq_id, &kq) == 0);
      T_CHECK (kq == &kqlist[i]);

      /* Delete kqueue entry. */
      T_CHECK (kq_map_delete (&map, &kqlist[i]) == 0);

      /* Test reinsertion. */
      T_CHECK (kq_map_insert (&map, &kqlist[i]) == 0);
      T_CHECK (kq_map_lookup (&map, kqlist[i].kq_id, &kq) == 0);
      T_CHECK (kq == &kqlist[i]);
    }

  T_CHECK (map.used_slots == size);
  T_CHECK (kq_map_free (&map) == 0);

  free (kqlist);
  return 0;
}

static int
test_kq_map_basic (void)
{
  struct kq_map map;
  struct xnd_kqueue *kq, *kqlist;

  kqlist = xcalloc (KQ_MAP_SIZE, sizeof (*kqlist));
  T_CHECK (kq_map_init (&map, KQ_MAP_SIZE) == 0);

  /* Insert each kqueue into the map. */
  for (size_t i = 0; i < KQ_MAP_SIZE; i++)
    {
      kqlist[i].kq_id = (kqueue_id_t) i + 1;
      kqlist[i].kq_type = KQ_TYPE_WORKLOOP;
      T_CHECK (kq_map_insert (&map, &kqlist[i]) == 0);
    }

  for (size_t i = 0; i < KQ_MAP_SIZE; i++)
    {
      /* kq_map_insert should reject redundant insert. */
      T_CHECK (kq_map_insert (&map, &kqlist[i]) != 0);

      /* Test kq_map_lookup. */
      T_CHECK (kq_map_lookup (&map, kqlist[i].kq_id, &kq) == 0);
      T_CHECK (kq == &kqlist[i]);

      /* Delete entry with kq_map_delete and verify that it is no longer
         returned by kq_map_lookup. */
      T_CHECK (kq_map_delete (&map, &kqlist[i]) == 0);
      T_CHECK (kq_map_lookup (&map, kqlist[i].kq_id, &kq) != 0);

      /* Test reinsertion and lookup after deletion. */
      T_CHECK (kq_map_insert (&map, &kqlist[i]) == 0);
      T_CHECK (kq_map_lookup (&map, kqlist[i].kq_id, &kq) == 0);
      T_CHECK (kq == &kqlist[i]);
    }

  T_CHECK (kq_map_free (&map) == 0);

  free (kqlist);
  return 0;
}

static int
do_test (void)
{
  struct subtest tests[] =
    {
      SUBTEST_DECL (test_kq_map_basic),
      SUBTEST_DECL (test_kq_map_resize),
      SUBTEST_DECL (test_kq_map_foreach),
    };

  for (int i = 0; i < countof (tests); i++)
    if (SUBTEST_CHECK (tests[i]) != 0)
      return 1;

  return 0;
}

#define TEST_FUNCTION do_test
#include "tst-support.c"
