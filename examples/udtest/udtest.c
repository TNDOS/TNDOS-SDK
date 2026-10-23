/* udtest.c —— trap 的自测程序
 *
 * 目的不是测功能，是**测 trap 会不会撒谎**。
 *
 * 前面几次崩溃里，RIP 和其余现场信息总是互相矛盾：
 *   - movdma 报 #GP，但 rax=0 时地址明明是 16 对齐的
 *   - frame_ptr 等于程序栈顶端，但 rbx 说明已经深入调用链
 *
 * 所以在查具体 bug 之前，必须先确认 trap 报出来的东西可信。
 * 做法：把几个通用寄存器设成**一眼能认出来的值**，然后执行 ud2。
 * 如果 trap 报的 RIP 是 ud2 的地址、rax=1111、rbx=2222 …… 那它就是可信的。 */
#include "tndrt.h"

int tnx_main(void) {
    tnd_puts("udtest: setting known registers, then ud2\n");
    tnd_puts("  expect  RIP = ud2 site\n");
    tnd_puts("  expect  rax=1111 rbx=2222 rcx=3333 rdx=4444\n");
    tnd_puts("  expect  rsi=5555 rdi=6666 r8=7777  r9=8888\n");
    tnd_puts("  expect  frame_ptr should NOT be stackTop\n");

    /* **不要编译器优化掉。** volatile + 内存破坏约束，保证这些 mov 真被生成。 */
    __asm__ __volatile__(
        "movq $0x1111, %%rax\n"
        "movq $0x2222, %%rbx\n"
        "movq $0x3333, %%rcx\n"
        "movq $0x4444, %%rdx\n"
        "movq $0x5555, %%rsi\n"
        "movq $0x6666, %%rdi\n"
        "movq $0x7777, %%r8\n"
        "movq $0x8888, %%r9\n"
        "ud2\n"
        : : : "memory", "rax", "rbx", "rcx", "rdx", "rsi", "rdi", "r8", "r9");

    tnd_puts("udtest: NOT REACHED (ud2 did not fault?)\n");
    return 2;
}
