/* ============================================================================
 * TNDDOS 驱动：PS/2 键盘
 *
 * **第一个真的碰硬件的驱动。** 在此之前键盘一直是固件的 ConIn。
 *
 * 为什么驱动必须是 TNX：内核是 MS ABI，**不能用内联汇编**，碰不到端口。
 * 驱动是 SysV，内联汇编可用。这不是选择，是 ABI 逼出来的。
 *
 * 没有 IDT，所以走**轮询**；8042 的键盘中断在配置字节里是关掉的。
 * 这和驱动 SDK 草案第 2 节一致：中断的位置先留着，实现等需求。
 * ==========================================================================*/
#include "tndrt.h"

/* ---------------------------------------------------------- 端口 I/O
 * SysV 可以直接写内联汇编 —— 内核不行，所以硬件访问只能在驱动里。 */
static unsigned char inb(unsigned short p) {
    unsigned char v;
    __asm__ __volatile__("inb %1, %0" : "=a"(v) : "Nd"(p));
    return v;
}
static void outb(unsigned short p, unsigned char v) {
    __asm__ __volatile__("outb %0, %1" :: "a"(v), "Nd"(p));
}

#define PS2_DATA 0x60
#define PS2_CMD  0x64      /* 写=命令，读=状态 */
#define ST_OUTB  0x01      /* 输出缓冲满：有数据可读 */
#define ST_INPB  0x02      /* 输入缓冲满：先别写 */

/* ------------------------------------------------ 绑定实例（状态在这）
 * 只有一个 8042，所以实例就是这一个。**不放一堆全局变量** ——
 * 将来要是有第二个键盘控制器，改成 attach 里分配即可，接口不用动。 */
typedef struct {
    int ready;
    int shift, ctrl, alt, caps, ext;
    int keys;            /* 读到过几个键 */
} PS2_CTX;

static PS2_CTX gCtx;

/* ------------------------------------------------------------ 8042 访问 */
static int wait_write(void) {
    for (int i = 0; i < 100000; i++) if (!(inb(PS2_CMD) & ST_INPB)) return 1;
    return 0;
}
static int wait_read(void) {
    for (int i = 0; i < 100000; i++) if (inb(PS2_CMD) & ST_OUTB) return 1;
    return 0;
}
static void cmd(unsigned char c)  { if (wait_write()) outb(PS2_CMD, c); }
static void data(unsigned char d) { if (wait_write()) outb(PS2_DATA, d); }

/* 读一个字节；没有返回 -1。**缓冲里的东西必须读出来**，否则一直是满的。 */
static int read_byte(void) {
    if (!(inb(PS2_CMD) & ST_OUTB)) return -1;
    return (int)inb(PS2_DATA);
}

/* ------------------------------------------------------ 扫描码 -> ASCII
 * Set 1，美式布局。0x00..0x39 覆盖了所有普通键。
 * 表里为 0 的位置是「这个键不产字符」（Ctrl、F1 之类）。 */
static const char kNorm[] = {
    0,   27,  '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', '-', '=', '\b',
    '\t', 'q', 'w', 'e', 'r', 't', 'y', 'u', 'i', 'o', 'p', '[', ']', '\n',
    0,    'a', 's', 'd', 'f', 'g', 'h', 'j', 'k', 'l', ';', '\'', '`',
    0,    '\\', 'z', 'x', 'c', 'v', 'b', 'n', 'm', ',', '.', '/',
    /* 0x36 RShift, 0x37 小键盘 *, 0x38 LAlt, **0x39 空格** */
    0,    '*', 0,   ' '
};
static const char kShft[] = {
    0,   27,  '!', '@', '#', '$', '%', '^', '&', '*', '(', ')', '_', '+', '\b',
    '\t', 'Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P', '{', '}', '\n',
    0,    'A', 'S', 'D', 'F', 'G', 'H', 'J', 'K', 'L', ':', '\'', '~',
    0,    '|', 'Z', 'X', 'C', 'V', 'B', 'N', 'M', '<', '>', '?',
    0,    '*', 0,   ' '
};
#define NTAB ((int)(sizeof(kNorm)))

/* 取一个键：>0 ASCII；0 没按键；-1 是不产字符的键 */
static int poll(PS2_CTX *c) {
    int b, sc;
    if (!c->ready) return 0;
    b = read_byte();
    if (b < 0) return 0;
    if (b == 0xE0) { c->ext = 1; return -1; }
    sc = b & 0x7F;
    if (!c->ext) {
        switch (sc) {
        case 0x2A: case 0x36: c->shift = !(b & 0x80); return -1;
        case 0x1D:            c->ctrl  = !(b & 0x80); return -1;
        case 0x38:            c->alt   = !(b & 0x80); return -1;
        case 0x3A:            if (!(b & 0x80)) c->caps = !c->caps; return -1;
        default: break;
        }
    }
    c->ext = 0;
    if (b & 0x80) return -1;              /* 松开码 */
    if (sc >= NTAB) return -1;
    {
        int letters = (sc >= 0x10 && sc <= 0x19) || (sc >= 0x1E && sc <= 0x26) ||
                      (sc >= 0x2C && sc <= 0x32);
        int upper = c->shift ^ (c->caps && letters);
        char ch = upper ? kShft[sc] : kNorm[sc];
        if (!ch) return -1;
        c->keys++;
        return (int)(unsigned char)ch;
    }
}

/* ------------------------------------------------------------- 驱动三件套 */
static int streq(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static int probe(const TND_DEVICE *dev) {
    return dev->Type == TND_DRV_INPUT && streq(dev->Name, "PS2");
}

static void *attach(const TND_DEVICE *dev) {
    unsigned char cfg;
    int r;
    (void)dev;

    cmd(0xAD); cmd(0xA7);                  /* 先禁两个端口，免得初始化时乱塞 */
    for (int i = 0; i < 32; i++) {         /* 清空输出缓冲 */
        if (!(inb(PS2_CMD) & ST_OUTB)) break;
        (void)inb(PS2_DATA);
    }

    cmd(0x20);                             /* 读配置字节 */
    if (!wait_read()) return 0;
    cfg = inb(PS2_DATA);

    /* 键盘中断关掉（我们没有 IDT）、键盘时钟开、
     * **扫描码翻译打开**（bit6=1）—— 8042 会把键盘的 Set 2 码转成 Set 1，
     * 而下面的表是 Set 1。
     *
     * 这一步漏掉的症状很迷惑：**键能读到，但全是别的字符** ——
     * 因为拿到的是原始 Set 2 码，被当成 Set 1 去查表了。
     * （第一次就是这么错的：敲 p 出来 ]。） */
    cfg &= (unsigned char)~(0x01 | 0x02 | 0x20);
    cfg |= (unsigned char)(0x10 | 0x40);
    cmd(0x60); data(cfg);

    cmd(0xAE);                             /* 使能键盘 */

    cmd(0xAA);                             /* 自检：应该回 0x55 */
    if (!wait_read()) return 0;
    r = inb(PS2_DATA);
    if (r != 0x55) {
        tnd_printf("  [ps2] self-test returned 0x%x (expected 0x55)\n", r);
        return 0;
    }

    gCtx.ready = 1;
    return &gCtx;
}

static void detach(void *ctx) { if (ctx) ((PS2_CTX *)ctx)->ready = 0; }

static const TND_DRIVER_DESC gDesc = {
    sizeof(TND_DRIVER_DESC),
    TND_DRV_INPUT,
    "PS2",
    probe, attach, detach
};

/* ------------------------------------------------------------------ 入口 */
int tnx_main(void) {
    const TND_API_TABLE *api = tnd_api();
    int rc, got = 0;

    tnd_puts("\r\n  ================================================\r\n");
    tnd_puts("   PS2 -- the first driver that touches real hardware\r\n");
    tnd_puts("  ================================================\r\n");

    rc = api->drv_register(&gDesc);       /* 登记 -> 内核马上扫设备 -> attach */
    tnd_printf("  drv_register : %d\n", rc);
    if (rc != 0) return rc;

    if (!gCtx.ready) {
        tnd_puts("  no PS/2 controller (self-test failed).\r\n");
        return 1;
    }
    tnd_puts("  8042 self-test OK.\r\n");

    /* 读几秒键作为证明 —— 这一段之后就不读了，
     * 因为「驱动如何把输入交给系统」是下一步的事。 */
    tnd_puts("\r\n  type for ~4 seconds, ESC or timeout to stop:\r\n  ");
    for (int i = 0; i < 400; i++) {
        int ch = poll(&gCtx);
        if (ch == 0) {
            /* 等 10ms。没有 sleep_ms，用 ticks 自己等 ——
             * 枚举期间空转就是这里的等待方式。 */
            tnd_u64 t0 = tnd_ticks();
            while (tnd_ticks() - t0 < 10) { }
            continue;
        }
        if (ch < 0) continue;
        if (ch == 27) break;
        tnd_putc((char)ch);
        got++;
    }
    tnd_printf("\r\n  read %d key(s) straight from the 8042.\r\n", got);
    return got ? 0 : 2;
}
