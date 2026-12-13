/* ============================================================================
 * TNDDOS-SDK -- TNX 程序运行时（实现）
 * ==========================================================================*/
#include "tndrt.h"
#include <stdarg.h>   /* clang 自带的 freestanding 头，不需要 libc */

static const TND_API_TABLE *gApi = 0;

const TND_API_TABLE *tnd_api(void) { return gApi; }

/* ------------------------------------------------------------------ 入口桩
 * 加载器调的是这里，不是你的 tnx_main。它先把 API 表存下来，再交棒。 */

/* 程序窗口大小，必须和内核的 TNX_WINDOW_SIZE 一致。 */
#define TNX_WINDOW_BYTES   0x800000ULL

/* 由 tnx.ld 导出 —— 映像被链到哪里，这里就是哪里。 */
extern char __tnx_image_base[];

/* **状态槽：程序窗口的最后 8 字节。**
 *
 * 栈从窗口顶端往下 64 字节开始长，所以这 8 字节永远不归栈用。
 * 内核在调用前把它清零、调用后读回 —— 一比就知道
 * "tnx_entry 实际收到的 api 指针" 是不是 "内核传出去的那个"。
 *
 * 这是为了定位一个具体现象：gApi 里出现了一个 32 位符号扩展出来的野值
 * （0xFFFFFFFFC7EBEC0D），而它只能来自 tnx_entry 的入参。 */
#define TNX_STATUS  ((volatile tnd_u64 *)((char *)__tnx_image_base + TNX_WINDOW_BYTES - 8))

/* **认领阶段的入口。** 驱动程序覆盖它；普通程序不写，弱符号就是空的。
 *
 * 驱动在这个函数里做的事：从固件拿到自己那块设备的现状（型号、容量、
 * 分区列表……），存进内核保护的交接区。此时 Boot Services 还活着。
 *
 * 返回非 0 表示认领失败 —— 内核会记一笔，但不会因此中断启动。 */
/* **没写 tnx_devices 的程序，就是程序，不是驱动。**
 *
 * 有人把普通 TNX 写进 DEVICE= 时，这里负责说清楚，而不是让它在阶段 B
 * 跑起来、什么设备也不注册，然后让人以为「驱动没生效」。
 *
 * 返回值 TND_CLAIM_NOT_A_DRIVER 会让内核跳过这条记录。 */
__attribute__((weak)) int tnx_devices(void) {
    /* **先自己说清楚，再告诉系统可以释放。**
     *
     * 和 PE 头那段 stub 一样：程序自己喊「这不是那种程序」，然后退出。
     * 编译器（这里是 SDK）替每个程序都加了这一句，所以没人需要手写。 */
    tnd_puts("  This TNX is APP, not running of device\r\n");
    tnd_puts("  released -- remove it from DEVICE= if you did not mean it\r\n");
    return TND_CLAIM_NOT_A_DRIVER;   /* -1：把我释放掉 */
}

int tnx_entry(const TND_API_TABLE *api) {
    /* **必须在任何可能崩溃的代码之前写。**
     * 所以这一句排在 gApi = api 前面 —— 哪怕后面全崩了，
     * 内核也能从槽里读到入口到底收到了什么。 */
    *TNX_STATUS = (tnd_u64)(tnd_size)api;

    gApi = api;
    if (!api) return 127;
    if (api->Version < TND_API_VERSION) return 126;   /* 内核太老，宁可明确失败 */

    /* ----------------------------------------------------------------
     * **一个映像，进两次。**
     *
     * 驱动在内核里只载入一次，但入口会被调两次：
     *   阶段 A（固件还在）  调 tnx_devices()：认领设备、把要用的信息存下来
     *   阶段 B（固件没了）  调 tnx_main()：真正开始运转，注册块设备
     *
     * 为什么必须分两次：认领要读固件（BlockIO / 分区表都在固件手里），
     * 而运转必须在 ExitBootServices 之后。同一份代码，两个时机。
     *
     * 判据用 caps() 而不是「谁把我调起来」——驱动不需要知道自己是怎么被调的。
     * ----------------------------------------------------------------*/
    if (!(api->caps() & TND_CAP_FW_FS)) return tnx_main();   /* 阶段 B */
    return tnx_devices();                                    /* 阶段 A：只认领 */
}

/* ------------------------------------------------------------------ 控制台 */
void tnd_puts(const char *s) { if (gApi && gApi->puts) gApi->puts(s ? s : ""); }
void tnd_putc(int c)         { if (gApi && gApi->putc) gApi->putc(c); }
void tnd_putu(tnd_u64 v)     { if (gApi && gApi->putu) gApi->putu(v); }
void tnd_putx(tnd_u64 v)     { if (gApi && gApi->putx) gApi->putx(v); }

/* ------------------------------------------------------- 精简 printf */
typedef struct { char *buf; tnd_i64 cap; tnd_i64 len; } OUT;

static void o_ch(OUT *o, char c) { if (o->len < o->cap - 1) o->buf[o->len] = c; o->len++; }

static void o_str(OUT *o, const char *s) {
    if (!s) s = "(null)";
    while (*s) o_ch(o, *s++);
}

static void o_uint(OUT *o, tnd_u64 v, int base, int upper, int pad) {
    char tmp[24]; int n = 0;
    const char *dig = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    if (!v) tmp[n++] = '0';
    while (v) { tmp[n++] = dig[v % base]; v /= base; }
    for (int i = n; i < pad; i++) o_ch(o, '0');
    while (n--) o_ch(o, tmp[n]);
}

static void o_int(OUT *o, tnd_i64 v) {
    if (v < 0) { o_ch(o, '-'); o_uint(o, (tnd_u64)(-v), 10, 0, 0); }
    else o_uint(o, (tnd_u64)v, 10, 0, 0);
}

void tnd_printf(const char *fmt, ...) {
    char buf[512];
    OUT o;
    va_list ap;
    o.buf = buf; o.cap = (tnd_i64)sizeof(buf); o.len = 0;

    va_start(ap, fmt);
    for (const char *p = fmt; *p; p++) {
        /* 把 \n 补成 \r\n：UEFI 的 ConOut 不做换行翻译，
         * 而这地方全是给人看的格式化输出，没理由让每个工具自己写 \r\n。 */
        if (*p == '\n') { o_ch(&o, '\r'); o_ch(&o, '\n'); continue; }
        if (*p != '%') { o_ch(&o, *p); continue; }
        p++;
        switch (*p) {
        case 's': o_str(&o, va_arg(ap, const char *)); break;
        case 'c': o_ch(&o, (char)va_arg(ap, int)); break;
        case 'd': o_int(&o, (tnd_i64)va_arg(ap, int)); break;
        case 'u': o_uint(&o, (tnd_u64)va_arg(ap, unsigned int), 10, 0, 0); break;
        case 'x': o_uint(&o, (tnd_u64)va_arg(ap, unsigned int), 16, 0, 0); break;
        case 'X': o_uint(&o, (tnd_u64)va_arg(ap, unsigned int), 16, 1, 0); break;
        case 'p': o_ch(&o, '0'); o_ch(&o, 'x');
                  o_uint(&o, va_arg(ap, tnd_u64), 16, 1, 16); break;
        case '%': o_ch(&o, '%'); break;
        case 0:   p--; break;
        default:  o_ch(&o, '%'); o_ch(&o, *p); break;
        }
    }
    va_end(ap);

    if (o.len >= o.cap) o.len = o.cap - 1;
    buf[o.len] = 0;
    tnd_puts(buf);
}

/* ------------------------------------------------------------------ 环境 */
/* ------------------------------------------------------------------ 环境 */
/* ============================================================================
 * **TND_STOP_TAIL：阻止编译器把包装函数优化成尾调用。**
 *
 * 这些包装函数的形状都是 `return gApi->fn(...)`。clang -O2 看到这种形状会
 * 生成 `popq %rbp; jmpq *%rax` —— 尾调用：把返回地址留给被调的那个内核函数，
 * 等于让内核函数直接返回到**程序的调用者**，跨过了这一层 SysV 调用本该
 * 恢复的栈帧。
 *
 * 对这个运行时来说这是**整类**风险，不是个别函数：本文件里所有
 * `return gApi->fn(...)` 都有这个形状。返回 void 的那几个无所谓
 *（尾调用不改变可观察行为），但**返回值的一律加这道屏障**。
 *
 * 屏障本身是一条空 asm，带读写约束 —— 它让值成为“有副作用”的，
 * 编译器就不敢跨过它做尾调用。代价是一条 mov + ret。
 * ==========================================================================*/
#define TND_STOP_TAIL(v)  __asm__ __volatile__("" : "+r"(v) : : "memory")

const char *tnd_env(const char *n) {
    const char *r = "";
    if (gApi && gApi->env) { r = gApi->env(n); TND_STOP_TAIL(r); }
    return r;
}

/* ------------------------------------------------------------------ 句柄 */
int tnd_open(const char *p, int f) { return gApi->open(p, f); }
int tnd_close(int fd)              { return gApi->close(fd); }

tnd_i64 tnd_read(int fd, void *b, tnd_i64 n) {
    tnd_i64 got = 0;
    /* 底层的 read 不保证一次读满；工具期望"要么读够、要么到底" */
    while (got < n) {
        tnd_i64 r = gApi->read(fd, (char *)b + got, n - got);
        if (r <= 0) break;
        got += r;
    }
    return got;
}

tnd_i64 tnd_write(int fd, const void *b, tnd_i64 n) {
    tnd_i64 done = 0;
    while (done < n) {
        tnd_i64 w = gApi->write(fd, (const char *)b + done, n - done);
        if (w <= 0) break;
        done += w;
    }
    return done;
}

tnd_i64 tnd_seek(int fd, tnd_i64 off, int w) { return gApi->seek(fd, off, w); }

/* ------------------------------------------------------------ 文件系统 */
int tnd_unlink(const char *p) { return gApi->unlink(p); }
int tnd_mkdir(const char *p)  { return gApi->mkdir(p); }
int tnd_rmdir(const char *p)  { return gApi->rmdir(p); }
int tnd_rename(const char *a, const char *b) { return gApi->rename(a, b); }
int tnd_stat(const char *p, TND_STAT *st)    { return gApi->stat(p, st); }

/* ------------------------------------------------------------ 目录遍历 */
int tnd_findfirst(const char *pat, TND_FIND *o) { return gApi->findfirst(pat, o); }
int tnd_findnext(int fh, TND_FIND *o)           { return gApi->findnext(fh, o); }
int tnd_findclose(int fh)                       { return gApi->findclose(fh); }

/* ------------------------------------------------------------ 屏幕/键盘 */
void tnd_cls(void)              { if (gApi->cls) gApi->cls(); }
void tnd_gotoxy(int x, int y)   { if (gApi->gotoxy) gApi->gotoxy(x, y); }
int  tnd_getkey(void)           { return gApi->getkey(); }
int  tnd_cols(void)             { return gApi->cols ? gApi->cols() : 80; }
int  tnd_rows(void)             { return gApi->rows ? gApi->rows() : 25; }
void tnd_setattr(int attr)      { if (gApi->setattr) gApi->setattr(attr); }
int  tnd_getattr(void)          { return gApi->getattr ? gApi->getattr() : 0x07; }
void tnd_cursor(int visible)    { if (gApi->cursor) gApi->cursor(visible); }

/* ------------------------------------------------------ 批量原语（v2.4）
 * 全部对老内核安全 —— 字段不在就静默不动（StructSize 保证读不到野指针）。 */
void tnd_write_cells(int x, int y, int w, int h, const TND_CELL *cells, int stride) {
    if (gApi->writecells) gApi->writecells(x, y, w, h, cells, stride);
}

void tnd_fill(int x, int y, int w, int h, int ch, int attr) {
    if (gApi->fill) gApi->fill(x, y, w, h, ch, attr);
}

void tnd_scroll(int x, int y, int w, int h, int dy, int ch, int attr) {
    if (gApi->scroll) gApi->scroll(x, y, w, h, dy, ch, attr);
}

void tnd_screen(TND_SCREEN *out) {
    if (!out) return;
    out->StructSize    = (tnd_u32)sizeof(TND_SCREEN);
    out->X = out->Y = 0;
    out->Cols = out->Rows = 0;
    out->Attr = 0x07;
    out->CursorVisible = 0;
    out->Reserved = 0;
    if (gApi->screen) gApi->screen(out);
}

/* ------------------------------------------------------------ 内存/时间 */
void   *tnd_alloc(tnd_size n) { return gApi->alloc(n); }
void    tnd_free(void *p)     { gApi->free(p); }
tnd_u64 tnd_ticks(void)       { return gApi->ticks(); }

/* ------------------------------------------------------------ 便捷函数 */
/* 读一行。返回值：-1 = EOF（调用方必须用它判断结束），
 * >= 0 = 行长（**空行返回 0**）。
 *
 * 这里曾经返回 0 表示 EOF —— 结果空行和文件结束分不开，
 * MORE 读到第一个空行就以为文件读完了。调用方要是写
 * "if (got <= 0) break" 就会撞上这个坑。 */
tnd_i64 tnd_getline(int fd, char *buf, tnd_i64 cap) {
    tnd_i64 n = 0;
    if (cap <= 0) return -1;
    for (;;) {
        char c;
        tnd_i64 r = gApi->read(fd, &c, 1);
        if (r <= 0) break;                       /* EOF 或错误 */
        if (c == '\n') { buf[n] = 0; return n; }
        if (c == '\r') continue;
        if (n < cap - 1) buf[n++] = c;
    }
    if (n == 0) return -1;                       /* 行首就碰到 EOF */
    buf[n] = 0;
    return n;
}

tnd_i64 tnd_readfile(const char *path, char *buf, tnd_i64 cap) {
    int fd = tnd_open(path, TND_O_RDONLY);
    tnd_i64 n;
    if (fd < 0) return -1;
    n = tnd_read(fd, buf, cap - 1);
    tnd_close(fd);
    if (n < 0) n = 0;
    buf[n] = 0;
    return n;
}

int tnd_getch(void) {
    char c;
    if (gApi->read(TND_STDIN, &c, 1) != 1) return -1;
    return (unsigned char)c;
}

/* ------------------------------------------------------------------ 字符串 */
tnd_size tnd_strlen(const char *s) { const char *p = s; if (!s) return 0; while (*p) p++; return (tnd_size)(p - s); }

int tnd_strcmp(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

static int lower(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }

int tnd_stricmp(const char *a, const char *b) {
    while (*a && lower((unsigned char)*a) == lower((unsigned char)*b)) { a++; b++; }
    return lower((unsigned char)*a) - lower((unsigned char)*b);
}

void tnd_strncpy(char *dst, const char *src, tnd_size cap) {
    tnd_size i = 0;
    if (!cap) return;
    for (; i + 1 < cap && src && src[i]; i++) dst[i] = src[i];
    dst[i] = 0;
}

void tnd_strcat(char *dst, const char *src, tnd_size cap) {
    tnd_size n = tnd_strlen(dst);
    if (n >= cap) return;
    tnd_strncpy(dst + n, src, cap - n);
}

int tnd_isdigit(int c) { return c >= '0' && c <= '9'; }

int tnd_atoi(const char *s) {
    int sign = 1, v = 0;
    if (!s) return 0;
    while (*s == ' ' || *s == '\t') s++;
    if (*s == '-') { sign = -1; s++; }
    else if (*s == '+') s++;
    while (tnd_isdigit((unsigned char)*s)) { v = v * 10 + (*s - '0'); s++; }
    return v * sign;
}

void tnd_memzero(void *p, tnd_size n) {
    unsigned char *q = (unsigned char *)p;
    while (n--) *q++ = 0;
}

/* ------------------------------------------------------------------ mem*
 *
 * **编译器的正常产物，不是我们主动调的。** 结构体整体赋值、数组初始化这些
 * 都会让 clang 生成 `memcpy` 调用 —— 哪怕加了 -ffreestanding。而一个 TNX
 * 模块只链接本文件和程序自己，没有 libc，于是这一行：
 *
 *     gCtxPool[slot] = gCtx;
 *
 * 会在链接时变成 `undefined symbol: memcpy`，看起来像工具链坏了，其实就是
 * 缺了三个 libc 函数。
 *
 * **故意声明成 weak**：examples/stress/src/shim.c 里有自己的实现，程序里的
 * 强符号必须赢，否则会报重复定义。
 * -------------------------------------------------------------------------*/
/* noinline + volatile：否则 clang 会把这个逐字节循环**优化回一次 memcpy
 * 调用** —— 也就是调用它自己，无限递归。实测的后果是整个驱动状态被写坏，
 * 连第一块盘都读不出数据。 */
__attribute__((weak, noinline)) void *memcpy(void *dst, const void *src, unsigned long n) {
    volatile unsigned char       *d = (volatile unsigned char *)dst;
    volatile const unsigned char *s = (volatile const unsigned char *)src;
    while (n--) *d++ = *s++;
    return dst;
}

__attribute__((weak, noinline)) void *memset(void *dst, int v, unsigned long n) {
    volatile unsigned char *d = (volatile unsigned char *)dst;
    while (n--) *d++ = (unsigned char)v;
    return dst;
}

__attribute__((weak, noinline)) void *memmove(void *dst, const void *src, unsigned long n) {
    volatile unsigned char       *d = (volatile unsigned char *)dst;
    volatile const unsigned char *s = (volatile const unsigned char *)src;
    if (d == s || n == 0) return dst;
    if (d < s) { while (n--) *d++ = *s++; }
    else { d += n; s += n; while (n--) *--d = *--s; }
    return dst;
}
