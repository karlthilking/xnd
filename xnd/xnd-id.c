/* xnd-id.c */
#include <stdint.h>
#include <sys/random.h>
#include "xnd-id.h"

void
xnd_id_generate (xnd_id_t id)
{
  uint32_t n, rem;
  char *p = id + sizeof (xnd_id_t);

  getentropy (&n, sizeof (n));
  *--p = '\x00';

  while (n > 0)
    {
      if ((rem = n % 16) < 10)
        *--p = '0' + rem;
      else
        *--p = 'A' + (rem - 10);
      n /= 16;
    }

  while (p > id)
    *--p = '0';
}
