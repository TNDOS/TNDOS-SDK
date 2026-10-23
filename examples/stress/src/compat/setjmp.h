/* compat/setjmp.h —— 只为满足 puff.c 的那个 #include，外加我们自己的实现。
 *
 * 说明两件事：
 *
 * 1  puff.c 里 #include <setjmp.h>，而 puff() **真的用** setjmp/longjmp 做错误处理：
 *    bits() 一发现流不对就 longjmp 回 puff() 开头。所以这里不能只给声明，要有实现
 *    （在 shim.c，用汇编写）。
 *
 * 2  **不要给它加 __attribute__((returns_twice))**。试过：加上之后 AES 解密和
 *    inflate 都算出错的结果，而如果不加反而正常。这里记下来，免得下次又想加。 */
#ifndef TND_COMPAT_SETJMP_H
#define TND_COMPAT_SETJMP_H

/* 布局见 shim.c：[0]rbx [1]rbp [2]r12 [3]r13 [4]r14 [5]r15 [6]rsp [7]rip */
typedef long jmp_buf[8];

int  setjmp(jmp_buf env);
void longjmp(jmp_buf env, int val);

#endif
