/* Ed25519 验签（自实现，无外部依赖）。
 *
 * 为什么自己写：目标系统是 musl + 全静态、没有任何密码库；busybox 也不带 ed25519。
 * 只要「验签」不用「签名」（签名在宿主侧用 openssl 做），所以只实现验证路径。
 *
 * 坐标采用 5x51 位域元素（unsigned __int128 做乘法），点运算用扩展 Twisted Edwards
 * 坐标（a = -1）。验证公式：[s]B - [h]A == R，其中 h = SHA512(R || A || M) mod L。
 * 仅用于公开数据的验证，不追求常数时间（私钥不经过这里）。
 *
 * 测试：与 openssl 生成的 Ed25519 签名交叉验证（见 docs/ 与 scripts/ 里的测试说明）。
 */
#include "ed25519.h"
#include "sha512.h"
#include <string.h>

typedef uint64_t fe[5];
typedef struct { fe X, Y, Z, T; } ge;

#define M51 ((uint64_t)((1ULL << 51) - 1))

static fe FE_D;       /* 曲线常数 d */
static fe FE_SQRTM1;  /* sqrt(-1) mod p */
static int  inited;

/* ---- 域元素基础 ---- */

static uint64_t load8(const uint8_t *p)
{
    uint64_t v = 0;
    int i;
    for (i = 0; i < 8; i++)
        v |= (uint64_t)p[i] << (8 * i);
    return v;
}

static void fe_frombytes(fe h, const uint8_t s[32])
{
    h[0] = load8(s) & M51;
    h[1] = (load8(s + 6) >> 3) & M51;
    h[2] = (load8(s + 12) >> 6) & M51;
    h[3] = (load8(s + 19) >> 1) & M51;
    h[4] = (load8(s + 24) >> 12) & M51;
}

static void fe_tobytes(uint8_t s[32], const fe f)
{
    uint64_t t0 = f[0], t1 = f[1], t2 = f[2], t3 = f[3], t4 = f[4], c, q;

    c = t0 >> 51; t0 &= M51; t1 += c;
    c = t1 >> 51; t1 &= M51; t2 += c;
    c = t2 >> 51; t2 &= M51; t3 += c;
    c = t3 >> 51; t3 &= M51; t4 += c;
    c = t4 >> 51; t4 &= M51; t0 += 19 * c;
    c = t0 >> 51; t0 &= M51; t1 += c;

    /* 条件减 p：t >= p 当且仅当 t + 19 >= 2^255 */
    q = (t0 + 19) >> 51;
    q = (t1 + q) >> 51;
    q = (t2 + q) >> 51;
    q = (t3 + q) >> 51;
    q = (t4 + q) >> 51;
    t0 += 19 * q;
    c = t0 >> 51; t0 &= M51; t1 += c;
    c = t1 >> 51; t1 &= M51; t2 += c;
    c = t2 >> 51; t2 &= M51; t3 += c;
    c = t3 >> 51; t3 &= M51; t4 += c;
    t4 &= M51;

    {
        uint64_t r0 = t0 | (t1 << 51);
        uint64_t r1 = (t1 >> 13) | (t2 << 38);
        uint64_t r2 = (t2 >> 26) | (t3 << 25);
        uint64_t r3 = (t3 >> 39) | (t4 << 12);
        int i;
        for (i = 0; i < 8; i++) {
            s[i]      = (uint8_t)(r0 >> (8 * i));
            s[8 + i]  = (uint8_t)(r1 >> (8 * i));
            s[16 + i] = (uint8_t)(r2 >> (8 * i));
            s[24 + i] = (uint8_t)(r3 >> (8 * i));
        }
    }
}

static void fe_copy(fe h, const fe f)
{
    int i;
    for (i = 0; i < 5; i++)
        h[i] = f[i];
}

static void fe_set1(fe h)
{
    h[0] = 1; h[1] = h[2] = h[3] = h[4] = 0;
}

static void fe_add(fe h, const fe f, const fe g)
{
    int i;
    for (i = 0; i < 5; i++)
        h[i] = f[i] + g[i];
}

static void fe_sub(fe h, const fe f, const fe g)
{
    /* 加 4p 防下溢；p 的 limb0 = 2^51-19，其余 = 2^51-1 */
    h[0] = f[0] + 4 * (M51 - 18) - g[0];
    h[1] = f[1] + 4 * M51 - g[1];
    h[2] = f[2] + 4 * M51 - g[2];
    h[3] = f[3] + 4 * M51 - g[3];
    h[4] = f[4] + 4 * M51 - g[4];
}

static void fe_neg(fe h, const fe f)
{
    static const fe zero = {0, 0, 0, 0, 0};
    fe_sub(h, zero, f);
}

static void fe_mul(fe h, const fe f, const fe g)
{
    uint64_t f0 = f[0], f1 = f[1], f2 = f[2], f3 = f[3], f4 = f[4];
    uint64_t g0 = g[0], g1 = g[1], g2 = g[2], g3 = g[3], g4 = g[4];
    unsigned __int128 t0, t1, t2, t3, t4;
    uint64_t c;

    t0 = (unsigned __int128)f0 * g0 +
         19 * ((unsigned __int128)f1 * g4 + (unsigned __int128)f2 * g3 +
               (unsigned __int128)f3 * g2 + (unsigned __int128)f4 * g1);
    t1 = (unsigned __int128)f0 * g1 + (unsigned __int128)f1 * g0 +
         19 * ((unsigned __int128)f2 * g4 + (unsigned __int128)f3 * g3 +
               (unsigned __int128)f4 * g2);
    t2 = (unsigned __int128)f0 * g2 + (unsigned __int128)f1 * g1 +
         (unsigned __int128)f2 * g0 +
         19 * ((unsigned __int128)f3 * g4 + (unsigned __int128)f4 * g3);
    t3 = (unsigned __int128)f0 * g3 + (unsigned __int128)f1 * g2 +
         (unsigned __int128)f2 * g1 + (unsigned __int128)f3 * g0 +
         19 * (unsigned __int128)f4 * g4;
    t4 = (unsigned __int128)f0 * g4 + (unsigned __int128)f1 * g3 +
         (unsigned __int128)f2 * g2 + (unsigned __int128)f3 * g1 +
         (unsigned __int128)f4 * g0;

    c = (uint64_t)(t0 >> 51); t0 &= M51; t1 += c;
    c = (uint64_t)(t1 >> 51); t1 &= M51; t2 += c;
    c = (uint64_t)(t2 >> 51); t2 &= M51; t3 += c;
    c = (uint64_t)(t3 >> 51); t3 &= M51; t4 += c;
    c = (uint64_t)(t4 >> 51); t4 &= M51; t0 += 19 * (unsigned __int128)c;
    c = (uint64_t)(t0 >> 51); t0 &= M51; t1 += c;

    h[0] = (uint64_t)t0;
    h[1] = (uint64_t)t1;
    h[2] = (uint64_t)t2;
    h[3] = (uint64_t)t3;
    h[4] = (uint64_t)t4;
}

static void fe_sq(fe h, const fe f)
{
    fe_mul(h, f, f);
}

static void fe_pow(fe out, const fe b, const uint64_t e[4])
{
    fe r;
    int i;
    fe_set1(r);
    for (i = 255; i >= 0; i--) {
        fe_sq(r, r);
        if ((e[i / 64] >> (i % 64)) & 1)
            fe_mul(r, r, b);
    }
    fe_copy(out, r);
}

/* p - 2 */
static const uint64_t EXP_P_MINUS_2[4] = {
    0xffffffffffffffebULL, 0xffffffffffffffffULL,
    0xffffffffffffffffULL, 0x7fffffffffffffffULL
};
/* (p - 1) / 4 = 2^253 - 5 */
static const uint64_t EXP_P_MINUS_1_DIV4[4] = {
    0xfffffffffffffffbULL, 0xffffffffffffffffULL,
    0xffffffffffffffffULL, 0x1fffffffffffffffULL
};
/* (p + 3) / 8 = 2^252 - 2 */
static const uint64_t EXP_SQRT[4] = {
    0xfffffffffffffffeULL, 0xffffffffffffffffULL,
    0xffffffffffffffffULL, 0x0fffffffffffffffULL
};

static void fe_inv(fe out, const fe a)
{
    fe_pow(out, a, EXP_P_MINUS_2);
}

static int fe_eq(const fe a, const fe b)
{
    uint8_t x[32], y[32];
    fe_tobytes(x, a);
    fe_tobytes(y, b);
    return memcmp(x, y, 32) == 0;
}

static int fe_iszero(const fe a)
{
    uint8_t x[32];
    fe_tobytes(x, a);
    return memcmp(x, "\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0"
                     "\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0", 32) == 0;
}

/* ---- 曲线常数 ---- */

static void init_consts(void)
{
    /* d = 0x52036cee2b6ffe738cc740797779e89800700a4d4141d8ab75eb4dca135978a3, 小端字节序 */
    static const uint8_t d_bytes[32] = {
        0xa3, 0x78, 0x59, 0x13, 0xca, 0x4d, 0xeb, 0x75,
        0xab, 0xd8, 0x41, 0x41, 0x4d, 0x0a, 0x70, 0x00,
        0x98, 0xe8, 0x79, 0x77, 0x79, 0x40, 0xc7, 0x8c,
        0x73, 0xfe, 0x6f, 0x2b, 0xee, 0x6c, 0x03, 0x52,
    };
    fe two;
    if (inited)
        return;
    fe_frombytes(FE_D, d_bytes);
    /* sqrt(-1) = 2^((p-1)/4) mod p */
    fe_set1(two);
    fe_add(two, two, two);
    fe_pow(FE_SQRTM1, two, EXP_P_MINUS_1_DIV4);
    inited = 1;
}

/* ---- 点运算（扩展坐标） ---- */

static void ge_identity(ge *p)
{
    fe_set1(p->X);          /* X = 0 */
    p->X[0] = 0;
    fe_set1(p->Y);
    fe_set1(p->Z);
    fe_set1(p->T);
    p->T[0] = 0;
}

/* r = p + q，a = -1 的完整加法公式；允许 r 与 p/q 同址 */
static void ge_add(ge *r, const ge *p, const ge *q)
{
    fe A, B, C, D, E, F, G, H, t1, t2;

    fe_sub(t1, p->Y, p->X);
    fe_sub(t2, q->Y, q->X);
    fe_mul(A, t1, t2);

    fe_add(t1, p->Y, p->X);
    fe_add(t2, q->Y, q->X);
    fe_mul(B, t1, t2);

    fe_mul(t1, p->T, q->T);
    fe_mul(C, t1, FE_D);
    fe_add(C, C, C);              /* C = 2*d*T1*T2 */

    fe_mul(D, p->Z, q->Z);
    fe_add(D, D, D);              /* D = 2*Z1*Z2 */

    fe_sub(E, B, A);
    fe_sub(F, D, C);
    fe_add(G, D, C);
    fe_add(H, B, A);

    fe_mul(r->X, E, F);
    fe_mul(r->Y, G, H);
    fe_mul(r->T, E, H);
    fe_mul(r->Z, F, G);
}

static void ge_tobytes(uint8_t s[32], const ge *p)
{
    fe zinv, x, y;
    fe_inv(zinv, p->Z);
    fe_mul(x, p->X, zinv);
    fe_mul(y, p->Y, zinv);
    fe_tobytes(s, y);
    s[31] |= (uint8_t)((x[0] & 1) << 7);
}

/* 解压点；失败返回 -1 */
static int ge_frombytes(ge *p, const uint8_t s[32])
{
    uint8_t yb[32], chk[32];
    int sign;
    fe y, y2, u, v, t, x, x2, one, nt;

    memcpy(yb, s, 32);
    sign = yb[31] >> 7;
    yb[31] &= 0x7f;

    fe_frombytes(y, yb);
    fe_tobytes(chk, y);
    if (memcmp(chk, yb, 32) != 0)
        return -1;                    /* y >= p：非规范编码 */

    fe_set1(one);
    fe_sq(y2, y);
    fe_sub(u, y2, one);               /* u = y^2 - 1 */
    fe_mul(v, FE_D, y2);
    fe_add(v, v, one);                /* v = d*y^2 + 1 */

    fe_inv(t, v);
    fe_mul(t, u, t);                  /* t = u/v */
    fe_pow(x, t, EXP_SQRT);           /* x = t^((p+3)/8) */
    fe_sq(x2, x);
    if (!fe_eq(x2, t)) {
        fe_neg(nt, t);
        if (!fe_eq(x2, nt))
            return -1;                /* 不是二次剩余：非法点 */
        fe_mul(x, x, FE_SQRTM1);
    }
    if (fe_iszero(x)) {
        if (sign)
            return -1;
    } else if ((int)(x[0] & 1) != sign) {
        fe_neg(x, x);
    }

    fe_copy(p->X, x);
    fe_copy(p->Y, y);
    fe_copy(p->Z, one);
    fe_mul(p->T, x, y);
    return 0;
}

static void ge_neg(ge *p)
{
    fe_neg(p->X, p->X);
    fe_neg(p->T, p->T);
}

/* r = [s]p */
static void scalarmult(ge *r, const ge *p, const uint8_t s[32])
{
    ge acc;
    int i;
    ge_identity(&acc);
    for (i = 255; i >= 0; i--) {
        ge_add(&acc, &acc, &acc);
        if ((s[i / 8] >> (i % 8)) & 1)
            ge_add(&acc, &acc, p);
    }
    *r = acc;
}

/* ---- 标量模 L 约简 ---- */

static int sc_is_canonical(const uint8_t s[32])
{
    /* L = 0x1000000000000000 0000000000000000 14def9dea2f79cd6 5812631a5cf5d3ed */
    static const uint8_t L[32] = {
        0xed, 0xd3, 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58,
        0xd6, 0x9c, 0xf7, 0xa2, 0xde, 0xf9, 0xde, 0x14,
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x10,
    };
    int i;
    for (i = 31; i >= 0; i--) {
        if (s[i] < L[i]) return 1;
        if (s[i] > L[i]) return 0;
    }
    return 0;   /* 相等不算 < L */
}

static int limbs5_ge(const uint64_t a[5], const uint64_t b[5])
{
    int i;
    for (i = 4; i >= 0; i--) {
        if (a[i] > b[i]) return 1;
        if (a[i] < b[i]) return 0;
    }
    return 1;   /* 相等也算 >= */
}

static void limbs5_sub(uint64_t a[5], const uint64_t b[5])
{
    uint64_t borrow = 0;
    int i;
    for (i = 0; i < 5; i++) {
        uint64_t bi = b[i] + borrow;
        uint64_t nb = (a[i] < b[i]) || (borrow && a[i] == b[i]);
        a[i] = a[i] - bi;
        borrow = nb;
    }
}

static void sc_reduce(uint8_t out[32], const uint8_t in[64])
{
    uint64_t r[5] = {0, 0, 0, 0, 0};
    static const uint64_t L[5] = {
        0x5812631a5cf5d3edULL, 0x14def9dea2f79cd6ULL,
        0, 0x1000000000000000ULL, 0
    };
    int i, j;

    for (i = 63; i >= 0; i--) {
        unsigned __int128 carry = in[i];
        for (j = 0; j < 5; j++) {
            unsigned __int128 t = ((unsigned __int128)r[j] << 8) + carry;
            r[j] = (uint64_t)t;
            carry = t >> 64;
        }
        while (limbs5_ge(r, L))
            limbs5_sub(r, L);
    }
    for (i = 0; i < 4; i++)
        for (j = 0; j < 8; j++)
            out[i * 8 + j] = (uint8_t)(r[i] >> (8 * j));
}

/* ---- 验证入口 ---- */

/* 基点 B 的压缩编码：y = 4/5 mod p，x 为偶数 */
static const uint8_t BASE_ENC[32] = {
    0x58, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66,
    0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66,
    0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66,
    0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66,
};

int ed25519_verify(const uint8_t sig[64], const uint8_t *msg, size_t mlen, const uint8_t pk[32])
{
    ge A, B, P, Q;
    uint8_t h[64], sc[32], enc[32];
    sha512_ctx c;

    init_consts();

    if (!sc_is_canonical(sig + 32))
        return -1;
    if (ge_frombytes(&A, pk) != 0)
        return -1;
    if (ge_frombytes(&B, BASE_ENC) != 0)
        return -1;

    sha512_init(&c);
    sha512_update(&c, sig, 32);
    sha512_update(&c, pk, 32);
    sha512_update(&c, msg, mlen);
    sha512_final(&c, h);
    sc_reduce(sc, h);

    scalarmult(&P, &B, sig + 32);       /* P = [s]B */
    ge_neg(&A);
    scalarmult(&Q, &A, sc);             /* Q = [h](-A) */
    ge_add(&P, &P, &Q);                 /* P = [s]B - [h]A */

    ge_tobytes(enc, &P);
    return memcmp(enc, sig, 32) == 0 ? 0 : -1;
}
