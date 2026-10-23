/* shim.c —— 程序和内核之间的最小 libc 替身
 *
 * 这些第三方源码需要几样 libc 设施：
 *   puff.c（zlib 的参考 inflate）用 memcpy 和 setjmp/longjmp —— 后者是它的错误处理机制，
 *                                      bits() 一发现流坏了就 longjmp 回 puff() 开头
 *   tiny-AES-c                     用 memcpy / memset
 *   stress.c                       用 strcmp
 *
 * 都用 -fno-builtin 编译，所以这里可以放心自己实现，不会被编译器替换成自己。
 *
 * setjmp/longjmp 必须用汇编写：它们要操作调用者的栈和返回地址，C 表达不了。
 * jmp_buf 在这里是 long[8]（见 compat/setjmp.h），布局是：
 *   [0]rbx [1]rbp [2]r12 [3]r13 [4]r14 [5]r15 [6]rsp [7]rip */
#include <stddef.h>
#include "compat/setjmp.h"

void *memcpy(void *dst, const void *src, size_t n) {
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    while (n--) *d++ = *s++;
    return dst;
}

void *memmove(void *dst, const void *src, size_t n) {
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    if (d < s) { while (n--) *d++ = *s++; }
    else { d += n; s += n; while (n--) *--d = *--s; }
    return dst;
}

void *memset(void *dst, int v, size_t n) {
    unsigned char *d = (unsigned char *)dst;
    while (n--) *d++ = (unsigned char)v;
    return dst;
}

int memcmp(const void *a, const void *b, size_t n) {
    const unsigned char *x = (const unsigned char *)a;
    const unsigned char *y = (const unsigned char *)b;
    while (n--) { if (*x != *y) return (int)*x - (int)*y; x++; y++; }
    return 0;
}

size_t strlen(const char *s) {
    const char *p = s;
    while (*p) p++;
    return (size_t)(p - s);
}

int strcmp(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

int strncmp(const char *a, const char *b, size_t n) {
    while (n && *a && *a == *b) { a++; b++; n--; }
    if (!n) return 0;
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

char *strcpy(char *d, const char *s) { char *r = d; while ((*d++ = *s++) != 0) { } return r; }

char *strncpy(char *d, const char *s, size_t n) {
    char *r = d;
    while (n && *s) { *d++ = *s++; n--; }
    while (n--) *d++ = 0;
    return r;
}

/* ---------------------------------------------------------- setjmp / longjmp
 *
 * setjmp 保存 6 个被调用者保存寄存器 + 栈指针 + 返回地址，返回 0。
 * longjmp 全部恢复，然后跳到保存的返回地址 —— 于是 setjmp 那一处"又返回一次"，
 * 这次的返回值是 longjmp 的第二个参数（0 会被改成 1，避免和首次返回混淆）。
 *
 * 注意 rsp 存的是 setjmp 返回之后的栈指针（leaq 8(%rsp)），
 * 因为保存返回地址时 rsp 还停在那条 call 压进去的地址上。 */
__attribute__((naked)) int setjmp(jmp_buf env) {
    __asm__ __volatile__(
        "movq %rbx,  0(%rdi)\n"
        "movq %rbp,  8(%rdi)\n"
        "movq %r12, 16(%rdi)\n"
        "movq %r13, 24(%rdi)\n"
        "movq %r14, 32(%rdi)\n"
        "movq %r15, 40(%rdi)\n"
        "leaq 8(%rsp), %rax\n"
        "movq %rax, 48(%rdi)\n"
        "movq (%rsp), %rax\n"
        "movq %rax, 56(%rdi)\n"
        "xorl %eax, %eax\n"
        "retq\n");
}

__attribute__((naked)) void longjmp(jmp_buf env, int val) {
    __asm__ __volatile__(
        "movq  0(%rdi), %rbx\n"
        "movq  8(%rdi), %rbp\n"
        "movq 16(%rdi), %r12\n"
        "movq 24(%rdi), %r13\n"
        "movq 32(%rdi), %r14\n"
        "movq 40(%rdi), %r15\n"
        "movq 48(%rdi), %rsp\n"
        "movq 56(%rdi), %rdx\n"
        "movl %esi, %eax\n"
        "testl %eax, %eax\n"
        "jnz 1f\n"
        "movl $1, %eax\n"
        "1:\n"
        "jmpq *%rdx\n");
}
