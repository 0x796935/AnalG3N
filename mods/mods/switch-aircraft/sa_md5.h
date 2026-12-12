/* Minimal MD5 (RFC 1321) — just enough to fingerprint libew_gls.so at runtime so
 * mod_switch_aircraft can pick the GOT offsets that match the live firmware instead
 * of trusting one hardcoded set. Public-domain reference implementation, trimmed.
 *
 * License: GPL-3.0-or-later (as part of mod_switch_aircraft). */
#ifndef SA_MD5_H
#define SA_MD5_H

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    uint32_t a, b, c, d;
    uint64_t len;        /* total bytes */
    uint8_t  buf[64];
    size_t   buflen;
} sa_md5_ctx;

static const uint32_t SA_MD5_K[64] = {
    0xd76aa478,0xe8c7b756,0x242070db,0xc1bdceee,0xf57c0faf,0x4787c62a,0xa8304613,0xfd469501,
    0x698098d8,0x8b44f7af,0xffff5bb1,0x895cd7be,0x6b901122,0xfd987193,0xa679438e,0x49b40821,
    0xf61e2562,0xc040b340,0x265e5a51,0xe9b6c7aa,0xd62f105d,0x02441453,0xd8a1e681,0xe7d3fbc8,
    0x21e1cde6,0xc33707d6,0xf4d50d87,0x455a14ed,0xa9e3e905,0xfcefa3f8,0x676f02d9,0x8d2a4c8a,
    0xfffa3942,0x8771f681,0x6d9d6122,0xfde5380c,0xa4beea44,0x4bdecfa9,0xf6bb4b60,0xbebfbc70,
    0x289b7ec6,0xeaa127fa,0xd4ef3085,0x04881d05,0xd9d4d039,0xe6db99e5,0x1fa27cf8,0xc4ac5665,
    0xf4292244,0x432aff97,0xab9423a7,0xfc93a039,0x655b59c3,0x8f0ccc92,0xffeff47d,0x85845dd1,
    0x6fa87e4f,0xfe2ce6e0,0xa3014314,0x4e0811a1,0xf7537e82,0xbd3af235,0x2ad7d2bb,0xeb86d391
};
static const uint8_t SA_MD5_S[64] = {
    7,12,17,22,7,12,17,22,7,12,17,22,7,12,17,22,
    5,9,14,20,5,9,14,20,5,9,14,20,5,9,14,20,
    4,11,16,23,4,11,16,23,4,11,16,23,4,11,16,23,
    6,10,15,21,6,10,15,21,6,10,15,21,6,10,15,21
};

static inline uint32_t sa_md5_rol(uint32_t x, uint32_t c) { return (x << c) | (x >> (32u - c)); }

static void sa_md5_block(sa_md5_ctx *x, const uint8_t *p)
{
    uint32_t m[16];
    for (int i = 0; i < 16; i++)
        m[i] = (uint32_t)p[i*4] | ((uint32_t)p[i*4+1] << 8) |
               ((uint32_t)p[i*4+2] << 16) | ((uint32_t)p[i*4+3] << 24);
    uint32_t a = x->a, b = x->b, c = x->c, d = x->d;
    for (uint32_t i = 0; i < 64; i++) {
        uint32_t f, g;
        if      (i < 16) { f = (b & c) | (~b & d);        g = i; }
        else if (i < 32) { f = (d & b) | (~d & c);        g = (5u*i + 1u) & 15u; }
        else if (i < 48) { f = b ^ c ^ d;                 g = (3u*i + 5u) & 15u; }
        else             { f = c ^ (b | ~d);              g = (7u*i) & 15u; }
        f += a + SA_MD5_K[i] + m[g];
        a = d; d = c; c = b;
        b += sa_md5_rol(f, SA_MD5_S[i]);
    }
    x->a += a; x->b += b; x->c += c; x->d += d;
}

static void sa_md5_init(sa_md5_ctx *x)
{
    x->a = 0x67452301; x->b = 0xefcdab89; x->c = 0x98badcfe; x->d = 0x10325476;
    x->len = 0; x->buflen = 0;
}

static void sa_md5_update(sa_md5_ctx *x, const uint8_t *data, size_t n)
{
    x->len += n;
    while (n) {
        size_t take = 64 - x->buflen;
        if (take > n) take = n;
        memcpy(x->buf + x->buflen, data, take);
        x->buflen += take; data += take; n -= take;
        if (x->buflen == 64) { sa_md5_block(x, x->buf); x->buflen = 0; }
    }
}

static void sa_md5_final(sa_md5_ctx *x, char out_hex[33])
{
    uint64_t bits = x->len * 8u;
    uint8_t pad = 0x80;
    sa_md5_update(x, &pad, 1);
    uint8_t zero = 0;
    while (x->buflen != 56) sa_md5_update(x, &zero, 1);
    uint8_t lenb[8];
    for (int i = 0; i < 8; i++) lenb[i] = (uint8_t)(bits >> (8*i));
    sa_md5_update(x, lenb, 8);
    uint32_t v[4] = { x->a, x->b, x->c, x->d };
    static const char hx[] = "0123456789abcdef";
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) {
            uint8_t byte = (uint8_t)(v[i] >> (8*j));
            out_hex[(i*4+j)*2]   = hx[byte >> 4];
            out_hex[(i*4+j)*2+1] = hx[byte & 15];
        }
    out_hex[32] = '\0';
}

static inline void sa_md5_buf(const void *data, size_t n, char out_hex[33])
{
    sa_md5_ctx x; sa_md5_init(&x);
    sa_md5_update(&x, (const uint8_t *)data, n);
    sa_md5_final(&x, out_hex);
}

/* Returns 0 and fills out_hex[33] on success, -1 if the file can't be read. */
static int sa_md5_file(const char *path, char out_hex[33])
{
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    sa_md5_ctx x; sa_md5_init(&x);
    static uint8_t rb[65536];
    size_t got;
    while ((got = fread(rb, 1, sizeof(rb), f)) > 0) sa_md5_update(&x, rb, got);
    int err = ferror(f);
    fclose(f);
    if (err) return -1;
    sa_md5_final(&x, out_hex);
    return 0;
}

#endif /* SA_MD5_H */
