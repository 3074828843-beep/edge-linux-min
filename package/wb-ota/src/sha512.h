/* SHA-512（FIPS 180-4），Ed25519 验签内部需要（h = SHA512(R || A || M)）。 */
#ifndef WB_SHA512_H
#define WB_SHA512_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint64_t h[8];
    uint64_t total_lo;   /* 已处理字节数，低 64 位（本文件大小远小于 2^61） */
    uint8_t  buf[128];
    size_t   used;
} sha512_ctx;

void sha512_init(sha512_ctx *c);
void sha512_update(sha512_ctx *c, const void *data, size_t len);
void sha512_final(sha512_ctx *c, uint8_t out[64]);

#endif
