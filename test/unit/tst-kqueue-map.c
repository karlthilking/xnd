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

static int test_kq_map_update (void);
static int test_kq_map_full (void);
static int test_kq_map_update_noinsert (void);
static int test_kq_map_basic (void);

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
    };

  for (int i = 0; i < countof (tests); i++)
    if (SUBTEST_CHECK (tests[i]) != 0)
      return 1;

  return 0;
}

#define TEST_FUNCTION do_test
#include "tst-support.c"
