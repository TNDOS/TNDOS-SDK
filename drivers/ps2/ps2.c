/* ============================================================================
 * TNDDOS 驱动：PS/2 键盘
 *
 * **第一个真的碰硬件的驱动。** 在此之前键盘一直是固件的 ConIn。
 *
 * 为什么硬件访问放在驱动里：内核是 MS ABI，**曾以为不能用内联汇编** ——
 * 后来实测那是错的（当时失败的其实是 __inbyte 那个 MS 内建函数链接不上，
 * 不是内联汇编本身；clang 在 x86_64-pc-windows-msvc 下接受 GNU 内联汇编）。
 * 所以现在这是个**设计选择**，不是 ABI 逼出来的：驱动里做硬件访问，
 * 好处是隔离和可替换，而不是"只能这么做"。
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
#define ST_AUX   0x20      /* 输出缓冲里的字节来自**鼠标**（aux 通道） */

/* ------------------------------------------------ 绑定实例（状态在这）
 * 只有一个 8042，所以实例就是这一个。**不放一堆全局变量** ——
 * 将来要是有第二个键盘控制器，改成 attach 里分配即可，接口不用动。 */
typedef struct {
    int ready;
    int shift, ctrl, alt, caps, ext;
    int keys;            /* 读到过几个键 */

    /* --- 鼠标（aux 通道，和键盘共用 8042） --- */
    int mready;
    int mcycle;          /* 收包进度：0..3 */
    unsigned char mpkt[3];
    int mpkts;           /* 收到过几个完整包 */
    int mx, my, mbtn;    /* 最后一次的位移和按键 */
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

/* 读一个字节，并告诉调用者它来自哪个通道。
 * **状态必须在读 0x60 之前取** —— 读数据口会把状态位清掉。 */
static int read_byte_ex(int *fromAux) {
    unsigned char st;
    if (!(inb(PS2_CMD) & ST_OUTB)) return -1;
    st = inb(PS2_CMD);
    if (fromAux) *fromAux = (st & ST_AUX) ? 1 : 0;
    return (int)inb(PS2_DATA);
}

/* ---------------------------------------------------------------- 鼠标
 * PS/2 鼠标的包是 3 个字节：
 *   byte0  bit3 必须=1（否则是丢了同步，丢掉重来）
 *          bit0/1/2 = 左/右/中键，bit4/5 = x/y 符号，bit6/7 = 溢出
 *   byte1  dx（有符号）
 *   byte2  dy（有符号，**屏幕坐标向下为正**，和直觉相反）
 * 包与包之间不能乱：byte0 靠 bit3=1 认出来。 */
static void mouse_byte(PS2_CTX *c, unsigned char b) {
    if (c->mcycle == 0 && !(b & 0x08)) return;      /* 不是包首，丢 */
    c->mpkt[c->mcycle++] = b;
    if (c->mcycle < 3) return;

    {
        int flags = c->mpkt[0];
        int dx = c->mpkt[1];
        int dy = c->mpkt[2];
        if (flags & 0x10) dx -= 256;
        if (flags & 0x20) dy -= 256;
        c->mx = dx; c->my = dy; c->mbtn = flags & 0x07;
        c->mpkts++;
        tnd_printf("  [ps2] mouse pkt %d: dx=%d dy=%d buttons=%d\n",
                   c->mpkts, dx, dy, c->mbtn);
    }
    c->mcycle = 0;
}

/* 使能 aux 端口，并让鼠标开始上报数据。 */
static int mouse_init(PS2_CTX *c) {
    unsigned char cfg;
    int r;

    for (int i = 0; i < 32; i++) {              /* 清残留 */
        if (!(inb(PS2_CMD) & ST_OUTB)) break;
        (void)inb(PS2_DATA);
    }

    cmd(0xA8);                                  /* 使能 aux（鼠标）端口 */

    cmd(0x20);                                  /* 读配置字节 */
    if (!wait_read()) return 0;
    cfg = inb(PS2_DATA);

    cfg &= (unsigned char)~0x20;                /* 关 port2 翻译：鼠标要**原始包** */
    cfg &= (unsigned char)~0x02;                /* 轮询，不要鼠标中断 */
    cfg &= (unsigned char)~0x08;                /* 打开 port2 时钟 */
    cmd(0x60); data(cfg);

    cmd(0xD4); data(0xF4);                      /* 0xD4=发给鼠标, 0xF4=开始上报 */
    if (!wait_read()) { tnd_puts("  [ps2] mouse: no ACK for 0xF4\n"); return 0; }
    r = inb(PS2_DATA);
    if (r != 0xFA) {
        tnd_printf("  [ps2] mouse: 0xF4 answered 0x%x (expected 0xFA)\n", r);
        return 0;
    }
    tnd_puts("  [ps2] mouse: aux port enabled, data reporting on\n");
    c->mready = 1;
    return 1;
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

/* ---------------------------------------------------------- 输入后端
 *
 * 内核从此不再直连固件 ConIn —— 这就是「键盘不依赖固件」那一步。
 *
 * **这个函数在驱动返回之后依然会被调用**：它住在驱动窗口，
 * 加载程序时只清程序窗口。多窗口那个改动正是为这个。 */
static int getkey(void) {
    for (;;) {
        int ch = poll(&gCtx);
        if (ch > 0) return ch;      /* 一个字符 */
        if (ch == 0) return 0;      /* 现在没有键 —— 上层稍后再问 */
        /* ch == -1：Shift 之类不产字符的键，继续问下一个 */
    }
}

static const TND_INPUT gInput = { sizeof(TND_INPUT), "PS2", getkey };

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

    /* **把残留的 ACK 清掉。** 上面每条命令（0x60 / 0xAE / 0xAA）8042 都回一个
     * 0xFA，再往后键盘自己还可能吐几个字节。不清的话它们会被当成按键，
     * 吃掉开头几次轮询 —— 症状是「刚装的驱动前几个键丢了」，很难查。 */
    for (int i = 0; i < 32; i++) {
        if (!(inb(PS2_CMD) & ST_OUTB)) break;
        (void)inb(PS2_DATA);
    }

    gCtx.ready = 1;
    (void)mouse_init(&gCtx);

    /* ------------------------------------------------------------------
     * **暂时不注册输入后端** —— 因为会和固件的键盘驱动抢同一个 8042。
     *
     * 固件（OVMF 的 Ps2KeyboardDxe）也在轮询这个控制器。我们先接管的话，
     * 它会把键抢走，症状是「正在敲的一串里**只有最后一个**到」。
     * 实测：敲 keys 只到 s，敲 vol 只到 l —— 都是最后一个。
     *
     * 早先那个 4 秒演示是好的，因为那时 shell 不在读，8042 是我们独占的。
     *
     * 要真接管，得先让固件别再碰键盘 —— 那是 ExitBootServices 之后的事
     * （或者想办法把固件的 ConIn 显式停掉）。**在那之前不注册**，
     * 免得把一个能用的键盘搞坏。
     *
     * 内核侧的输入后端和 API 都已经就位，注册是一行的事。
     * ----------------------------------------------------------------
     * **现在注册了，而且是安全的** —— 内核那边改了取键的规矩
     * （log.c 的 in_pollkey）：
     *
     *   Boot Services 还在  -> 仍然走固件的 ConIn（它会缓冲整串按键）
     *   Boot Services 没了  -> **才用这个后端**
     *
     * 也就是说注册本身不改变退出前的行为，等到 EXITBOOT 之后 8042 真归我们了，
     * 这个后端才接手。两边的条件正好对上。 */
    tnd_api()->in_register(&gInput);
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
    tnd_puts("  the driver is installed and owns the device.\r\n");
    tnd_puts("  NOTE: it does **not** take over input yet -- the firmware\r\n");
    tnd_puts("        keyboard driver polls the same 8042 and would win\r\n");
    tnd_puts("        the race. see the comment in attach().\r\n");

    /* 鼠标验证：轮询一段时间，把收到的包打出来。
     * 上限同时看「包数」和「迭代数」，免得没鼠标时死等。 */
    if (gCtx.mready) {
        tnd_puts("\r\n  mouse test: move the pointer now (10s window)...\r\n");
        for (long i = 0; i < 60000000L && gCtx.mpkts < 12; i++) {
            int aux = 0;
            int b = read_byte_ex(&aux);
            if (b < 0) continue;
            if (aux) mouse_byte(&gCtx, (unsigned char)b);
        }
        tnd_printf("  mouse test done: %d packet(s)\n", gCtx.mpkts);
    } else {
        tnd_puts("  mouse: not present (aux init failed).\r\n");
    }

    (void)got;
    return 0;
}
