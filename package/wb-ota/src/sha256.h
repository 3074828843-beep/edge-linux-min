/* SHA-256（FIPS 180-4），给 wb-ota 做镜像完整性用。
 * 为什么自己写：目标系统是 musl + 全静态，没有 openssl/libcrypto；
 * busybox 的 sha256sum 在 v2 已裁掉。实现只有一百行，比拉一个库划算。 */
#ifndef WB_SHA256_H
#define WB_SHA256_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t h[8];
    uint64_t total;      /* 已处理的字节数（本用途 < 2^61，单 64 位够） */
    uint8_t  buf[64];
    size_t   used;
} sha256_ctx;

void sha256_init(sha256_ctx *c);
void sha256_update(sha256_ctx *c, const void *data, size_t len);
void sha256_final(sha256_ctx *c, uint8_t out[32]);

#endif
