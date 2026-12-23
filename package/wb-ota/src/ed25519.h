/* Ed25519 验签（仅验证，无外部依赖；见 ed25519.c 头部说明）。 */
#ifndef WB_ED25519_H
#define WB_ED25519_H

#include <stddef.h>
#include <stdint.h>

/* 验签成功返回 0，失败返回 -1。
 * sig = R(32) || S(32)，pk 为 32 字节公钥，msg 为原消息（不是摘要）。 */
int ed25519_verify(const uint8_t sig[64], const uint8_t *msg, size_t mlen, const uint8_t pk[32]);

#endif
