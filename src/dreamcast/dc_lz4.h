#ifndef DC_LZ4_H
#define DC_LZ4_H

#include <stddef.h>

/* Worst-case compressed size for srcLen bytes. */
size_t DcLz4_Bound(size_t srcLen);
/* Compress to an LZ4 block. dstCap must be at least DcLz4_Bound(srcLen). Returns the
   compressed size, or 0 if dstCap is too small. Not reentrant (static hash table). */
size_t DcLz4_Compress(const void* src, size_t srcLen, void* dst, size_t dstCap);
/* Decode an LZ4 block. Returns the decoded size, or (size_t)-1 on malformed input or
   overflow of dstCap. */
size_t DcLz4_Decompress(const void* src, size_t srcLen, void* dst, size_t dstCap);

#endif
