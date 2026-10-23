/* md5.c —— RFC 1321 的 MD5
 *
 * 算法来自 RFC 1321 附录的参考实现（公有领域）。
 * 原实现里的 byteReverse 在 x86-64 上是空操作（小端），所以省掉了。
 *
 * 这里用循环而不是 64 行展开：展开快一点，但压测要的是正确性和
 * "能不能在长时间高负载下不出错"，不是极限速度。 */
#include "md5.h"
#include <string.h>

static const md5_u32 K[64] = {
    0xd76aa478u,0xe8c7b756u,0x242070dbu,0xc1bdceeeu,0xf57c0fafu,0x4787c62au,0xa8304613u,0xfd469501u,
    0x698098d8u,0x8b44f7afu,0xffff5bb1u,0x895cd7beu,0x6b901122u,0xfd987193u,0xa679438eu,0x49b40821u,
    0xf61e2562u,0xc040b340u,0x265e5a51u,0xe9b6c7aau,0xd62f105du,0x02441453u,0xd8a1e681u,0xe7d3fbc8u,
    0x21e1cde6u,0xc33707d6u,0xf4d50d87u,0x455a14edu,0xa9e3e905u,0xfcefa3f8u,0x676f02d9u,0x8d2a4c8au,
    0xfffa3942u,0x8771f681u,0x6d9d6122u,0xfde5380cu,0xa4beea44u,0x4bdecfa9u,0xf6bb4b60u,0xbebfbc70u,
    0x289b7ec6u,0xeaa127fau,0xd4ef3085u,0x04881d05u,0xd9d4d039u,0xe6db99e5u,0x1fa27cf8u,0xc4ac5665u,
    0xf4292244u,0x432aff97u,0xab9423a7u,0xfc93a039u,0x655b59c3u,0x8f0ccc92u,0xffeff47du,0x85845dd1u,
    0x6fa87e4fu,0xfe2ce6e0u,0xa3014314u,0x4e0811a1u,0xf7537e82u,0xbd3af235u,0x2ad7d2bbu,0xeb86d391u
};

static const unsigned char S[64] = {
    7,12,17,22, 7,12,17,22, 7,12,17,22, 7,12,17,22,
    5, 9,14,20, 5, 9,14,20, 5, 9,14,20, 5, 9,14,20,
    4,11,16,23, 4,11,16,23, 4,11,16,23, 4,11,16,23,
    6,10,15,21, 6,10,15,21, 6,10,15,21, 6,10,15,21
};

#define ROTL(x,n) (((x) << (n)) | ((x) >> (32 - (n))))

static void md5_block(MD5_CTX *c, const unsigned char *p) {
    md5_u32 x[16];
    md5_u32 a, b, cc, d;
    int i;

    for (i = 0; i < 16; i++) {
        x[i] = ((md5_u32)p[i*4])
             | ((md5_u32)p[i*4 + 1] << 8)
             | ((md5_u32)p[i*4 + 2] << 16)
             | ((md5_u32)p[i*4 + 3] << 24);
    }

    a = c->State[0]; b = c->State[1]; cc = c->State[2]; d = c->State[3];

    for (i = 0; i < 64; i++) {
        md5_u32 f, g, tmp;
        if (i < 16)      { f = (b & cc) | (~b & d);      g = (md5_u32)i; }
        else if (i < 32) { f = (d & b) | (~d & cc);      g = (md5_u32)((5*i + 1) & 15); }
        else if (i < 48) { f = b ^ cc ^ d;               g = (md5_u32)((3*i + 5) & 15); }
        else             { f = cc ^ (b | ~d);            g = (md5_u32)((7*i) & 15); }
        tmp = d;
        d = cc;
        cc = b;
        b = b + ROTL(a + f + K[i] + x[g], S[i]);
        a = tmp;
    }

    c->State[0] += a; c->State[1] += b; c->State[2] += cc; c->State[3] += d;
}

void md5_init(MD5_CTX *c) {
    c->Count = 0;
    c->State[0] = 0x67452301u;
    c->State[1] = 0xefcdab89u;
    c->State[2] = 0x98badcfeu;
    c->State[3] = 0x10325476u;
}

void md5_update(MD5_CTX *c, const void *data, md5_size len) {
    const unsigned char *p = (const unsigned char *)data;
    md5_size have = c->Count & 63;
    md5_size i;

    c->Count += len;
    if (have) {
        md5_size need = 64 - have;
        if (len < need) { memcpy(c->Buffer + have, p, len); return; }
        memcpy(c->Buffer + have, p, need);
        md5_block(c, c->Buffer);
        p += need; len -= need;
    }
    for (i = 0; i + 64 <= len; i += 64) md5_block(c, p + i);
    if (i < len) memcpy(c->Buffer, p + i, len - i);
}

void md5_final(MD5_CTX *c, unsigned char out[16]) {
    static const unsigned char pad[64] = { 0x80 };
    unsigned char len[8];
    md5_size bits = c->Count << 3;
    md5_size have = c->Count & 63;
    md5_size padlen = (have < 56) ? (56 - have) : (120 - have);
    int i;

    for (i = 0; i < 8; i++) len[i] = (unsigned char)((bits >> (8*i)) & 0xFF);
    md5_update(c, pad, padlen);
    md5_update(c, len, 8);

    for (i = 0; i < 4; i++) {
        out[i*4]     = (unsigned char)(c->State[i] & 0xFF);
        out[i*4 + 1] = (unsigned char)((c->State[i] >> 8) & 0xFF);
        out[i*4 + 2] = (unsigned char)((c->State[i] >> 16) & 0xFF);
        out[i*4 + 3] = (unsigned char)((c->State[i] >> 24) & 0xFF);
    }
}

void md5_buf(const void *data, md5_size len, unsigned char out[16]) {
    MD5_CTX c;
    md5_init(&c);
    md5_update(&c, data, len);
    md5_final(&c, out);
}
