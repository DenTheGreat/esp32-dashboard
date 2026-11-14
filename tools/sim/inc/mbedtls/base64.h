#pragma once
/* Host stand-in for mbedtls_base64_decode with the same contract: 0 on success,
 * -0x2A (BUFFER_TOO_SMALL) when dst is too small, -0x2C (INVALID_CHARACTER) on bad input. */
#include <stddef.h>
static inline int sim_b64(unsigned char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}
static inline int mbedtls_base64_decode(unsigned char *dst, size_t dlen, size_t *olen, const unsigned char *src, size_t slen)
{
    size_t n = 0, pad = 0;
    if (slen % 4) return -0x2C;
    for (size_t i = 0; i < slen; i++) {
        if (src[i] == '=') { if (i < slen - 2) return -0x2C; pad++; continue; }
        if (sim_b64(src[i]) < 0 || pad) return -0x2C;
    }
    size_t need = slen / 4 * 3 - pad;
    *olen = need;
    if (need > dlen) return -0x2A;
    for (size_t i = 0; i < slen; i += 4) {
        unsigned v = 0;
        for (int k = 0; k < 4; k++) v = v << 6 | (src[i + k] == '=' ? 0 : (unsigned)sim_b64(src[i + k]));
        unsigned char b[3] = {(unsigned char)(v >> 16), (unsigned char)(v >> 8), (unsigned char)v};
        for (int k = 0; k < 3 && n < need; k++) dst[n++] = b[k];
    }
    return 0;
}
