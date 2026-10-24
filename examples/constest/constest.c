/* constest.c —— 控制台高压测试
 *
 * 为什么要它：偶尔会有一个字符被写坏（见过 AUTOEXEC 被打成 OUTOEXEC、
 * decrypt 那行少一个字符）。不崩、不报错、不重现 —— 只能靠压力把它逼出来。
 *
 * 手段：
 *   1  用 16 周期花纹（0123456789ABCDEF）把屏幕刷很多遍，大量滚动
 *   2  每一行都是同一串，所以任何一格错位都会**打断花纹**，肉眼可辨
 *   3  再压一遍中文（全角占两格，宽度算错会立刻看出来）
 *
 * API 里没有"读回格子"的函数，所以程序自己没法逐格自检 ——
 * 判据就是花纹的整齐度。这也是为什么用周期 16 而不是随机字符。 */
#include "tndrt.h"

static const char *kPat = "0123456789ABCDEF";

int tnx_main(void) {
    TND_SCREEN sc;
    char line[96];
    int  i, n, cols, rows;

    tnd_memzero(&sc, sizeof(sc));
    sc.StructSize = sizeof(sc);
    tnd_screen(&sc);
    cols = sc.Cols > 0 ? sc.Cols : 80;
    rows = sc.Rows > 0 ? sc.Rows : 25;

    tnd_printf("constest: %d cols x %d rows\n", cols, rows);

    /* 每行就是同一串花纹，长度留一点余量避免刚好撞到行尾换行逻辑 */
    n = cols > 90 ? 90 : cols;
    for (i = 0; i < n; i++) line[i] = kPat[i & 15];
    line[n] = 0;

    tnd_puts("-- ascii pattern x 1200 --\n");
    for (i = 0; i < 1200; i++) tnd_printf("%d %s\n", i % 10, line);

    tnd_puts("-- wide / CJK x 400 --\n");
    for (i = 0; i < 400; i++) {
        tnd_printf("%d \u4e2d\u6587\u5bbd\u5b57\u7b26\u6d4b\u8bd5 ABCDEF 0123456789 \u4e2d\u6587\u5bbd\u5b57\u7b26\u6d4b\u8bd5\n", i % 10);
    }

    tnd_puts("-- back to ascii --\n");
    for (i = 0; i < 200; i++) tnd_printf("%d %s\n", i % 10, line);

    tnd_puts("constest done -- every patterned line above must be identical\n");
    return 0;
}
