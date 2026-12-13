/* gunzip.h - minimal gzip/DEFLATE decoder (RFC 1951/1952), no zlib needed. */
#ifndef GUNZIP_H
#define GUNZIP_H

#include <stddef.h>
#include <stdint.h>

/* Decompress a whole .gz file held in memory. On success returns 0 and sets
 * *out (malloc'd, caller frees, NUL-terminated for convenience) and *outlen.
 * On failure returns a negative code and *out is NULL. */
int gunzip(const uint8_t *in, size_t inlen, uint8_t **out, size_t *outlen);

#endif
