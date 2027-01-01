/* murmur3.h */
#ifndef XND_MURMUR3_H
#define XND_MURMUR3_H

#include <stdint.h>

static inline uint32_t
fmix32 (uint32_t x)
{
  x ^= x >> 16;
  x *= 0x85ebca6bU;
  x ^= x >> 13;
  x *= 0xc2b2ae35U;
  x ^= x >> 16;
  return x;
}

static inline uint64_t
fmix64 (uint64_t x)
{
  x ^= x >> 33;
  x *= 0xff51afd7ed558ccdULL;
  x ^= x >> 33;
  x *= 0xc4ceb9fe1a85ec53ULL;
  x ^= x >> 33;
  return x;
}

#endif /* XND_MURMUR3_H */
