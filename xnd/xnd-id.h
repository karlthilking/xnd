/* xnd-id.h */
#ifndef XND_ID_H
#define XND_ID_H

#include <string.h>
#include <sys/cdefs.h>

#define XND_ID_BYTES 8

typedef char xnd_id_t[XND_ID_BYTES + 1];

#define xnd_id_copy(dst, src) \
  memcpy (dst, src, sizeof (xnd_id_t))
#define xnd_id_cmp(fst, snd) \
  memcmp (fst, snd, sizeof (xnd_id_t))

__BEGIN_DECLS
extern void xnd_id_generate (xnd_id_t);
__END_DECLS

#endif /* XND_ID_H */
