/* compat/string.h —— freestanding 环境下的 string.h
 *
 * C 标准不要求 freestanding 实现提供 string.h，所以 x86_64-unknown-none
 * 这个 target 干脆就没有。第三方代码（md5 / aes）要用 memcpy/memset，
 * 所以这里给一份只有声明的版本 —— 实现在 shim.c。
 *
 * 只放真正被用到的几个，不假装自己是完整的 string.h。 */
#ifndef TND_COMPAT_STRING_H
#define TND_COMPAT_STRING_H

#include <stddef.h>

void *memcpy(void *dst, const void *src, size_t n);
void *memmove(void *dst, const void *src, size_t n);
void *memset(void *dst, int v, size_t n);
int   memcmp(const void *a, const void *b, size_t n);

size_t strlen(const char *s);
int    strcmp(const char *a, const char *b);
int    strncmp(const char *a, const char *b, size_t n);
char  *strcpy(char *d, const char *s);
char  *strncpy(char *d, const char *s, size_t n);

#endif