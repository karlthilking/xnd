/* vecdot.cpp */
#include <algorithm>
#include <chrono>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>
#include <iostream>
#include <random>
#include <string>
#include <thread>
#include <vector>
#include <utility>

#include <fcntl.h>
#include <unistd.h>

using namespace std::chrono_literals;

static thread_local std::mt19937 gen (std::random_device {} ());

static float
rand_float (float lo, float hi)
{
  static thread_local std::uniform_real_distribution dist (0.0, 1.0);
  return fmaf (dist (gen), hi - lo, lo);
}

template<typename T>
static T
rand_integer (T lo, T hi)
{
  thread_local std::uniform_int_distribution<T> dist;
  return dist (gen, typename decltype (dist)::param_type (lo, hi));
}

static void
gen_partition (std::vector<float> &vec, size_t j, size_t k)
{
  const size_t n = k - j;
  std::vector<float> r (n);

  std::generate (vec.begin () + j, vec.begin () + k, [=, &r] {
    std::generate (r.begin (), r.end (), [] {
      return rand_float (0.0f, 1024.0f);
    });
    return r[rand_integer<size_t> (0, n - 1)];
  });
}

static float
dot_partition (const std::vector<float> &v, const std::vector<float> &u,
               size_t j, size_t k)
{
  float p = 0.0f;

  for (auto i = j; i < k; i++)
    p += v[i] * u[i];

  return p;
}

static void
gen_vec_parallel (uint64_t nthreads, std::vector<float> &v)
{
  const size_t step = v.size () / nthreads;
  std::vector<std::future<void>> futures (0);

  futures.reserve (nthreads);
  for (auto i = 0u; i < nthreads; i++)
    {
      const size_t j = i * step, k = (i + 1) * step;
      auto f = std::async (std::launch::async, [=, &v] {
        gen_partition (v, j, k);
      });
      futures.emplace_back (std::move (f));
    }

  while (! futures.empty ())
    {
      bool ready = true;
      auto it = futures.begin ();
      while (it != futures.end ())
        {
          if (it->wait_for (0ms) == std::future_status::ready)
            it = futures.erase (it);
          else
            {
              it++;
              ready = false;
            }
        }
      if (! ready)
        std::this_thread::sleep_for (50us);
    }
}

static float
dot_vec_parallel (uint64_t nthreads, const std::vector<float> &v,
                  const std::vector<float> &u)
{
  float p = 0;
  const size_t step = v.size () / nthreads;
  std::vector<std::future<float>> futures (0);

  assert (v.size () == u.size ());
  assert (v.size () >= nthreads && v.size () % nthreads == 0);

  futures.reserve (nthreads);
  for (auto i = 0u; i < nthreads; i++)
    {
      const size_t j = i * step, k = (i + 1) * step;
      auto f = std::async (std::launch::async, [=, &v, &u] {
        return dot_partition (v, u, j, k);
      });
      futures.emplace_back (std::move (f));
    }

  while (! futures.empty ())
    {
      bool ready = true;
      auto it = futures.begin ();
      while (it != futures.end ())
        {
          if (it->wait_for (0ms) == std::future_status::ready)
            {
              p += it->get ();
              it = futures.erase (it);
            }
          else
            {
              it++;
              ready = false;
            }
        }
      if (! ready)
        std::this_thread::sleep_for (50us);
    }

  return p;
}

static void
usage (const char *path)
{
  const char *help =
    "Usage: %s [-h] [-i <iterations>] [-n <nthreads>]\n";

  printf (help, path);
}

int
main (int argc, char *argv[])
{
  uint64_t nthreads = 16, niters = 32;

#define shift() *(argc--, argv++)
  const char *path = shift ();
  while (argc > 0)
    {
      const char *opt = NULL;
      const std::string arg (shift ());
      if (arg == "-i" || arg == "--iterations")
        {
          if ((opt = shift ()) != NULL)
            niters = std::strtoull (opt, NULL, 10);
        }
      else if (arg == "-n" || arg == "--nthreads")
        {
          if ((opt = shift ()) != NULL)
            nthreads = std::strtoull (opt, NULL, 10);
        }
      else if (arg == "-h" || arg == "--help")
        {
          usage (path);
          exit (0);
        }
    }
#undef shift

  for (auto itr = 0; itr < niters; itr++)
    {
      float p, e = 0.0f;
      const size_t n = nthreads * 512;
      std::vector<float> v (n), u (n);

      gen_vec_parallel (nthreads, v);
      gen_vec_parallel (nthreads, u);
      p = dot_vec_parallel (nthreads, v, u);

      for (auto k = 0u; k < n; k++)
        e += v[k] * u[k];
      if (fabsf (p - e) > 1e3f * fabsf (e))
        {
          dprintf (2, "actual = %.4f, expected = %.4f\n", p, e);
          exit (1);
        }

      printf ("(%d) product = %.4f\n", itr, p);
      std::this_thread::sleep_for (500ms);
    }

  std::exit (0);
}
