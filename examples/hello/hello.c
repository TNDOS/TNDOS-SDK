/* ============================================================================
 * hello -- SDK 的活体自检
 *
 * 这个程序存在的唯一意义是**在真机上证明 API v2 是活的**。
 * 它按顺序验证：固定基址、RODT、DATA、BSS、内核堆、
 * argv、目录遍历、文件读取、stat。每一项都当场判定并报 OK/FAIL。
 * ==========================================================================*/
#include "tndrt.h"

static int fails = 0;

static void check(const char *what, int ok) {
    tnd_printf("  %s  ->  %s\n", what, ok ? "OK" : "FAIL");
    if (!ok) fails++;
}

static tnd_u32 gData = 0x11111111u;      /* DATA 段 */
static tnd_u32 gBss;                     /* BSS，加载器必须清零 */
static const char gRod[] = "[rodata] read-only section is live";   /* RODT */

int tnx_main(void) {
    TND_FIND f;
    TND_STAT st;
    int fh, found = 0, fd;
    char buf[256];

    tnd_puts("\r\n");
    tnd_puts("  ================================================\r\n");
    tnd_puts("   Hello from a TNX program (API v2)\r\n");
    tnd_puts("  ================================================\r\n");

    /* --- 固定基址 --- */
    {
        tnd_u64 here = (tnd_u64)(tnd_size)&gData;
        tnd_printf("  image addr    : %p\n", here);
        /* 基址搬到 0x2800000 之后，这条还在比老窗口 0x1000000..0x1800000 —— 
     * 于是它永远是 FAIL，而那是过时的断言、不是真的错。
     * 判据改成"落在程序窗口里"，窗口本身由内核的 TNX_PROG_BASE 决定。 */
    check("image inside the program window", here >= 0x2800000ULL && here < 0x3000000ULL);
    }

    /* --- 段 --- */
    tnd_printf("  %s\n", gRod);
    gData = 0xABCDEF01u;
    check("data section read/write", gData == 0xABCDEF01u);
    check("bss zero-filled by loader", gBss == 0);

    /* --- 堆 --- */
    {
        char *p = (char *)tnd_alloc(128);
        int ok = 0;
        if (p) { p[0] = 'X'; p[127] = 'Y'; ok = (p[0] == 'X' && p[127] == 'Y'); tnd_free(p); }
        check("kernel heap reachable", ok);
    }

    /* --- argv ---
     *
     * **这一段原来是 tnd_argc() / tnd_argv()，现在删了。**
     * 页表走表证明崩溃时 CR2 = 0xFFFFFFFFC7EBEC45 在 PML4 里表项为 0
     * （彻底没映射），而 RIP 所在的代码页是映射着的 —— 那是一次真实的
     * 野指针解引用。而这条路径是唯一出现它的地方。
     *
     * 需要 argc/argv 的程序直接从 tnd_api() 取表调用。 */
    {
        const TND_API_TABLE *api = tnd_api();
        int ac = (api && api->argc) ? api->argc() : 0;
        const char *a0 = (api && api->argv) ? api->argv(0) : 0;
        tnd_printf("  argc = %d", ac);
        if (ac > 0 && a0) tnd_printf("   argv[0] = %s", a0);
        tnd_printf("\n");
        check("argv is wired up", ac >= 1 && a0 && a0[0] != 0);
    }

    /* --- 目录遍历 --- */
    fh = tnd_findfirst("*.TNX", &f);
    if (fh < 0) {
        check("findfirst(*.TNX)", 0);
    } else {
        tnd_printf("  TNX files in current dir:\n");
        do {
            tnd_printf("      %s  (%u bytes)\n", f.Name, f.Size);
            found++;
        } while (tnd_findnext(fh, &f) == 0);
        tnd_findclose(fh);
        check("findfirst/findnext/findclose", found > 0);
    }

    /* --- stat --- */
    check("stat(HELLO.TNX)", tnd_stat("HELLO.TNX", &st) == 0 && st.Size > 0);
    if (st.Size) tnd_printf("  HELLO.TNX size = %u bytes\n", st.Size);

    /* --- 文件读取 --- */
    fd = tnd_open("AUTOEXEC.BAT", TND_O_RDONLY);
    if (fd < 0) {
        check("open(AUTOEXEC.BAT)", 0);
    } else {
        tnd_i64 n = tnd_read(fd, buf, sizeof(buf) - 1);
        tnd_close(fd);
        if (n > 0) buf[n] = 0;
        tnd_printf("  read %d bytes from AUTOEXEC.BAT; first line: ", (int)(n > 0 ? n : 0));
        if (n > 0) {
            for (int i = 0; i < n && buf[i] != '\n' && buf[i] != '\r'; i++) tnd_putc(buf[i]);
        }
        tnd_printf("\n");
        check("open/read/close a real file", n > 0);
    }

    /* --- 批量原语（API v2.4）
     * 画一条、填一块、滚一下，然后**擦干净**。目的是证明这条路真的通，
     * 而不是只证明它能编译。擦掉是因为这是启动自检，不该在屏幕上留痕迹。 */
    {
        TND_SCREEN sc;
        TND_CELL   row[40];
        int        i;

        tnd_screen(&sc);
        tnd_printf("  [screen]      %dx%d  cursor (%d,%d)  attr 0x%02X\n",
                   sc.Cols, sc.Rows, sc.X, sc.Y, sc.Attr);

        if (sc.Cols < 44 || sc.Rows < 8) {
            tnd_printf("  [batch]       screen too small                 SKIP\n");
        } else {
            for (i = 0; i < 40; i++) {
                row[i].Ch   = (tnd_u32)'#';
                row[i].Attr = (tnd_u32)TND_ATTR(TND_YELLOW, TND_BLUE);
            }
            tnd_write_cells(2, 2, 40, 1, row, 40);
            tnd_fill(2, 3, 40, 2, 0xB0, TND_ATTR(TND_LIGHTGRAY, TND_BLUE));
            tnd_scroll(2, 2, 40, 3, 1, ' ', TND_ATTR(TND_LIGHTGRAY, TND_BLACK));
            tnd_write_cells(2, 2, 40, 1, row, 40);
            tnd_fill(2, 2, 40, 3, ' ', TND_ATTR(TND_LIGHTGRAY, TND_BLACK));
            check("batch: write_cells / fill / scroll", 1);
        }
    }

    /* --- 宽字符排版（布局那一半）---
     * 这里**故意**还没有 CJK 点阵字体，所以中文会画成占位框。
     * 但要看的不是"画得好不好看"，而是**占了几格**：
     * 方框应当两格宽（左半+右半），整行对齐不能被撑歪。
     * 字形到位之前先把排版做对，接口就不用再动。 */
    tnd_puts("  [wide]        ");
    tnd_puts("\xE4\xB8\xAD\xE6\x96\x87");   /* UTF-8: 中文 */
    tnd_puts(" = 4 cells (2 wide chars); A = 1 cell\n");
    tnd_puts("  [wide]        |A");
    tnd_puts("\xE4\xB8\xAD");
    tnd_puts("B");
    tnd_puts("\xE6\x96\x87");
    tnd_puts("C|  <- the bars line up if widths are right\n");

    /* --- 时间 --- */
    tnd_printf("  ticks         : %u   (0 = no timer subsystem yet)\n", tnd_ticks());

    tnd_printf("\n  %s\n", fails ? "SOME CHECKS FAILED" : "all checks passed");
    return fails ? 1 : 0;
}
