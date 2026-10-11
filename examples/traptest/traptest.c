/* traptest -- deliberately faults, to prove the kernel exception handler works. */
#include "tndrt.h"

int tnx_main(void) {
    tnd_puts("\r\n  TRAPTEST: about to execute ud2 (invalid opcode)...\r\n");
    tnd_puts("  if the kernel handler is installed, you should see a");
    tnd_puts(" \"*** CPU EXCEPTION ***\" block next.\r\n\r\n");
    __asm__ __volatile__("ud2");
    tnd_puts("  NOT REACHED -- ud2 did not fault?!\r\n");
    return 0;
}
