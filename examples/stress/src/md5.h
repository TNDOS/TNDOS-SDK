/* md5.h —— RFC 1321 的 MD5，接口精简到只够用。
 *
 * 算法本身来自 RFC 1321 附录里的参考实现（公有领域），
 * 这里只保留了流式接口：init / update / final。 */
#ifndef TND_MD5_H
#define TND_MD5_H

typedef unsigned int   md5_u32;
typedef unsigned long  md5_size;

typedef struct {
    md5_u32  State[4];      /* A B C D */
    md5_size Count;         /* 已处理的字节数 */
    unsigned char Buffer[64];
} MD5_CTX;

void md5_init(MD5_CTX *c);
void md5_update(MD5_CTX *c, const void *data, md5_size len);
void md5_final(MD5_CTX *c, unsigned char out[16]);

/* 便捷：一次算完，out 是 16 字节裸摘要 */
void md5_buf(const void *data, md5_size len, unsigned char out[16]);

#endif