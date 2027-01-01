/* compress.h */
#ifndef XND_COMPRESS_H
#define XND_COMPRESS_H

#include "xnd/xnd.h"
#include "xnd/ckptfile.h"

#define CHUNK 16384

__BEGIN_DECLS

int xnd_compress_ckpt (int, char [__atleast (XND_CKPT_FILE_MAX)]);
int xnd_decompress_ckpt (int, char [__atleast (XND_CKPT_FILE_MAX)]);

__END_DECLS
#endif /* XND_COMPRESS_H */
