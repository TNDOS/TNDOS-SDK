/* stress.c —— TNX 压力测试程序
 *
 * 目的不是测算法快不快，是测"在长时间高负载下系统会不会出错"。
 * 所以选的都是第三方真实代码，不是自己编的假负载：
 *
 *   MD5       RFC 1321 参考实现（公有领域）
 *   AES-128   tiny-AES-c（Unlicense）
 *   inflate   zlib 的 reference inflate（puff.c，zlib 许可）
 *
 * 每一项都是先做已知答案测试（KAT）确认实现接对了，再做重负载循环。
 * KAT 有一项不过就直接返回非 0 —— 宁可明确失败，不要跑出一堆数字说不清。
 *
 * 覆盖的路径：控制台输出（大量 printf）、堆（kmalloc/kfree 反复）、
 *            栈（递归深度浅但循环多）、整数密集计算。 */
#include "tndrt.h"
#include "md5.h"
#include "aes.h"
#include "puff.h"
#include "puffdata.h"
#include <string.h>

/* ---- 缓冲区全放 .bss，不占栈 ---- */
static unsigned char gOut[PUFF_RAW_LEN + 64];
static unsigned char gWork[4096];
static unsigned char gDigest[16];
static const char   gHex[] = "0123456789ABCDEF";

static int gFails = 0;

static void put_hex(const unsigned char *p, int n) {
    int i;
    for (i = 0; i < n; i++) {
        char b[3];
        b[0] = gHex[p[i] >> 4];
        b[1] = gHex[p[i] & 15];
        b[2] = 0;
        tnd_puts(b);
    }
}

/* tnd_printf 只支持 %s %c %d %u %x %X %p %% —— **没有宽度和精度**，
 * 所以对齐得自己补空格，不能写 %-28s。 */
static void check(const char *name, int ok) {
    tnd_puts("  [");
    if (ok) tnd_puts("PASS"); else { tnd_puts("FAIL"); gFails++; }
    tnd_puts("] ");
    tnd_puts(name);
    tnd_puts("\n");
}

/* 阶段标记：崩溃时从屏幕上一眼看出死在哪一步，不用猜。 */
static void stage(const char *s) { tnd_puts("  >> "); tnd_puts(s); tnd_puts("\n"); }

/* ------------------------------------------------------------ MD5 KAT */
static void md5_kat(void) {
    /* RFC 1321 附录 A.5 的两条标准测试向量 */
    static const char e_empty[] = "D41D8CD98F00B204E9800998ECF8427E";
    static const char e_abc[]   = "900150983CD24FB0D6963F7D28E17F72";
    char got[33];
    int i;

    md5_buf("", 0, gDigest);
    for (i = 0; i < 16; i++) { got[i*2] = gHex[gDigest[i] >> 4]; got[i*2+1] = gHex[gDigest[i] & 15]; }
    got[32] = 0;
    tnd_printf("  md5(\"\")   = %s\n", got);
    check("md5 of empty string", strcmp(got, e_empty) == 0);

    md5_buf("abc", 3, gDigest);
    for (i = 0; i < 16; i++) { got[i*2] = gHex[gDigest[i] >> 4]; got[i*2+1] = gHex[gDigest[i] & 15]; }
    got[32] = 0;
    tnd_printf("  md5(\"abc\") = %s\n", got);
    check("md5 of abc", strcmp(got, e_abc) == 0);
}

/* ------------------------------------------------------- AES-128 KAT */
static void aes_kat(void) {
    /* FIPS-197 附录 C.1 的标准向量 */
    static const unsigned char key[16] = {
        0x00,0x01,0x02,0x03,0x04,0x05,0x06,0x07,0x08,0x09,0x0a,0x0b,0x0c,0x0d,0x0e,0x0f };
    static const unsigned char pt[16] = {
        0x00,0x11,0x22,0x33,0x44,0x55,0x66,0x77,0x88,0x99,0xaa,0xbb,0xcc,0xdd,0xee,0xff };
    static const unsigned char want[16] = {
        0x69,0xc4,0xe0,0xd8,0x6a,0x7b,0x04,0x30,0xd8,0xcd,0xb7,0x80,0x70,0xb4,0xc5,0x5a };
    static const unsigned char iv16[16] = {
        0x00,0x01,0x02,0x03,0x04,0x05,0x06,0x07,0x08,0x09,0x0a,0x0b,0x0c,0x0d,0x0e,0x0f };
    struct AES_ctx ctx;
    unsigned char b[16];

    memcpy(b, pt, 16);
    AES_init_ctx(&ctx, key);
    AES_ECB_encrypt(&ctx, b);
    tnd_puts("  aes128 ecb = "); put_hex(b, 16); tnd_puts("\n");
    check("aes128 FIPS-197 C.1", memcmp(b, want, 16) == 0);

    /* 解密回原文 */
    AES_init_ctx(&ctx, key);
    AES_ECB_decrypt(&ctx, b);
    tnd_puts("  decrypt   = "); put_hex(b, 16); tnd_puts("\n");
    check("aes128 decrypt round-trip", memcmp(b, pt, 16) == 0);

    /* CTR 是对称的（加密和解密是同一个操作），单独测一下：
     * 如果 CTR 也对不上，问题在密钥扩展或者表；
     * 如果 CTR 对而 ECB 解密不对，问题就锁定在 InvCipher。 */
    {
        unsigned char c1[16], c2[16];
        memcpy(c1, pt, 16);
        memcpy(c2, pt, 16);
        AES_init_ctx_iv(&ctx, key, iv16);
        AES_CTR_xcrypt_buffer(&ctx, c1, 16);
        AES_init_ctx_iv(&ctx, key, iv16);
        AES_CTR_xcrypt_buffer(&ctx, c1, 16);
        tnd_puts("  ctr back  = "); put_hex(c1, 16); tnd_puts("\n");
        check("aes128 ctr round-trip", memcmp(c1, c2, 16) == 0);
    }
}

/* ------------------------------------------------------ inflate KAT */
static void puff_kat(void) {
    unsigned long destlen = sizeof(gOut);
    unsigned long srclen  = PUFF_COMP_LEN;
    int rc;
    char got[33];
    int i;

    rc = puff(gOut, &destlen, puff_comp, &srclen);
    tnd_printf("  puff rc=%d  out=%u  in=%u\n", rc, (tnd_u64)destlen, (tnd_u64)srclen);
    check("inflate no error", rc == 0);
    check("inflate output length", destlen == (unsigned long)PUFF_RAW_LEN);

    /* 用我们自己的 MD5 校验解压出来的内容 —— 摘要由 Python 独立算出 */
    md5_buf(gOut, destlen, gDigest);
    for (i = 0; i < 16; i++) { got[i*2] = gHex[gDigest[i] >> 4]; got[i*2+1] = gHex[gDigest[i] & 15]; }
    got[32] = 0;
    tnd_printf("  inflate md5 = %s\n", got);
    tnd_printf("  expected    = %s\n", puff_raw_md5);
    /* **必须忽略大小写**：我们打的是大写，Python 算的是小写。
     * 用 strcmp 会比出"不等"，而内容其实一模一样 —— 踩过一次。 */
    check("inflate content", tnd_stricmp(got, puff_raw_md5) == 0);
}

/* ------------------------------------------------------------ 重负载 */
static void load_md5(int rounds) {
    MD5_CTX c;
    int i, k;
    tnd_u64 t0, t1;

    for (i = 0; i < (int)sizeof(gWork); i++) gWork[i] = (unsigned char)(i * 7 + 13);
    t0 = tnd_ticks();
    for (k = 0; k < rounds; k++) {
        md5_init(&c);
        for (i = 0; i < 8; i++) md5_update(&c, gWork, sizeof(gWork));   /* 32 KiB / round */
        md5_final(&c, gDigest);
    }
    t1 = tnd_ticks();
    tnd_printf("  md5     rounds=%d  x 32 KiB  ticks=%u  digest=", rounds, t1 - t0);
    put_hex(gDigest, 8); tnd_puts("...\n");
}

static void load_aes(int rounds) {
    static const unsigned char key[16] = {
        0x2b,0x7e,0x15,0x16,0x28,0xae,0xd2,0xa6,0xab,0xf7,0x15,0x88,0x09,0xcf,0x4f,0x3c };
    static const unsigned char iv[16] = {
        0x00,0x01,0x02,0x03,0x04,0x05,0x06,0x07,0x08,0x09,0x0a,0x0b,0x0c,0x0d,0x0e,0x0f };
    struct AES_ctx ctx;
    int k;
    tnd_u64 t0, t1;

    for (k = 0; k < (int)sizeof(gWork); k++) gWork[k] = (unsigned char)(k * 3 + 1);
    t0 = tnd_ticks();
    for (k = 0; k < rounds; k++) {
        AES_init_ctx_iv(&ctx, key, iv);
        AES_CBC_encrypt_buffer(&ctx, gWork, sizeof(gWork));
    }
    t1 = tnd_ticks();
    tnd_printf("  aes cbc rounds=%d  x 4 KiB  ticks=%u\n", rounds, t1 - t0);

    t0 = tnd_ticks();
    for (k = 0; k < rounds; k++) {
        AES_init_ctx_iv(&ctx, key, iv);
        AES_CBC_decrypt_buffer(&ctx, gWork, sizeof(gWork));
    }
    t1 = tnd_ticks();
    tnd_printf("  aes dec rounds=%d  x 4 KiB  ticks=%u\n", rounds, t1 - t0);
}

static void load_inflate(int rounds) {
    int k;
    unsigned long destlen, srclen;
    int rc = 0, bad = 0;
    tnd_u64 t0, t1;

    t0 = tnd_ticks();
    for (k = 0; k < rounds; k++) {
        destlen = sizeof(gOut);
        srclen  = PUFF_COMP_LEN;
        rc = puff(gOut, &destlen, puff_comp, &srclen);
        if (rc != 0 || destlen != (unsigned long)PUFF_RAW_LEN) bad++;
    }
    t1 = tnd_ticks();
    tnd_printf("  inflate rounds=%d  x 10 KiB  ticks=%u  bad=%d\n",
               rounds, t1 - t0, bad);
    check("inflate loop had no failures", bad == 0);
}

/* --------------------------------------------------------- 堆压力测试 */
static void load_heap(int rounds) {
    enum { SLOTS = 24, MAXSZ = 512 };
    static unsigned char *p[SLOTS];
    static int sz[SLOTS];
    unsigned int seed = 0x12345678u;
    int i, k;
    int bad = 0;
    tnd_u64 t0, t1;

    for (i = 0; i < SLOTS; i++) { p[i] = 0; sz[i] = 0; }

    t0 = tnd_ticks();
    for (k = 0; k < rounds; k++) {
        seed = seed * 1103515245u + 12345u;
        i = (int)((seed >> 16) % SLOTS);
        if (p[i]) {
            /* 先验内容没被踩，再释放 */
            int j;
            for (j = 0; j < sz[i]; j++) {
                if (p[i][j] != (unsigned char)(j + i)) { bad++; break; }
            }
            tnd_free(p[i]);
            p[i] = 0;
        } else {
            int n = (int)((seed >> 8) % MAXSZ) + 1;
            int j;
            p[i] = (unsigned char *)tnd_alloc((tnd_size)n);
            if (!p[i]) { bad++; continue; }
            sz[i] = n;
            for (j = 0; j < n; j++) p[i][j] = (unsigned char)(j + i);
        }
    }
    for (i = 0; i < SLOTS; i++) if (p[i]) tnd_free(p[i]);
    t1 = tnd_ticks();

    tnd_printf("  heap    ops=%d  ticks=%u  bad=%d\n",
               rounds, t1 - t0, bad);
    check("heap churn kept contents", bad == 0);
}

/* ------------------------------------------------------------ 入口 */
int tnx_main(void) {
    tnd_u64 t0, t1;

    tnd_puts("\n================================================================\n");
    tnd_puts("  TNX stress test -- third-party code under load\n");
    tnd_puts("    MD5       RFC 1321 reference (public domain)\n");
    tnd_puts("    AES-128   tiny-AES-c (Unlicense)\n");
    tnd_puts("    inflate   zlib reference inflate, puff.c (zlib licence)\n");
    tnd_puts("================================================================\n");

    t0 = tnd_ticks();

    tnd_puts("\n-- known-answer tests --\n");
    stage("md5 kat");   md5_kat();
    stage("aes kat");   aes_kat();
    stage("puff kat");  puff_kat();
    stage("kats done");

    tnd_puts("\n-- sustained load --\n");
    stage("load md5");     load_md5(400);
    stage("load aes");     load_aes(400);
    stage("load inflate"); load_inflate(120);
    stage("load heap");    load_heap(6000);
    stage("load done");

    t1 = tnd_ticks();
    tnd_printf("\ntotal ticks = %u\n", t1 - t0);

    if (gFails) {
        tnd_printf("\n** %d CHECK(S) FAILED **\n", gFails);
        return 1;
    }
    tnd_puts("\nALL CHECKS PASSED\n");
    return 0;
}
