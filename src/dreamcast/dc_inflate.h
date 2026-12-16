#ifndef DC_INFLATE_H
#define DC_INFLATE_H

#include <stddef.h>

/* Decode one raw deflate stream. Returns the number of bytes written, or (size_t)-1 on
   malformed or truncated input, or when the output would exceed dstLen. */
size_t DcInflate(const void* src, size_t srcLen, void* dst, size_t dstLen);

#endif
