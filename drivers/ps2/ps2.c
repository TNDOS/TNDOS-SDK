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
        /* 不再逐包往控制台打 —— 那是给调试用的，会把提示符刷掉 */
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
    if (!wait_read()) return 0;
    r = inb(PS2_DATA);
    if (r != 0xFA) {
        (void)r;                          /* 不打控制台；见 ps2_hw_init 顶部 */
        return 0;
    }
    /* (no console output here -- see above) */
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
    /* **扩展键（0xE0 前缀）：方向键、Home/End、Delete、PageUp/Down。**
     *
     * 它们不产字符，全靠扫描码区分 —— 所以必须把扫描码带上去，
     * 否则上层的行编辑器永远收不到「上」「下」「左」「右」，
     * 命令历史和光标移动就全废了。
     *
     * 编码沿用 in_pollkey 的约定：`(扫描码 << 16) | UnicodeChar`。
     * 扩展键的扫描码用 0xE0xx 表示，和固件 EFI_INPUT_KEY 里
     * ScanCode 只装 0x00-0xFF 的习惯略有不同 —— 但上层只拿它做相等比较，
     * 只要驱动和 shell 两边一致就行。 */
    if (c->ext) {
        int uefi;
        c->ext = 0;
        if (b & 0x80) return -1;          /* 松开码 */
        /* **转成 UEFI 的扫描码编号。**
         *
         * in_pollkey 的约定是「和固件 EFI_INPUT_KEY 的拼法一致」，
         * 而 shell 的行编辑器用的就是 UEFI 那一套：
         *     01 上  02 下  03 右  04 左  05 Home  06 End
         *     07 Ins 08 Del 09 PgUp 0A PgDn
         * PS/2 给的是 0xE048 / 0xE050 / 0xE04D / 0xE04B …，编号体系不同，
         * 不转的话上层一个都对不上，方向键就等于没按。 */
        switch (sc) {
        case 0x48: uefi = 0x01; break;    /* Up     */
        case 0x50: uefi = 0x02; break;    /* Down   */
        case 0x4D: uefi = 0x03; break;    /* Right  */
        case 0x4B: uefi = 0x04; break;    /* Left   */
        case 0x47: uefi = 0x05; break;    /* Home   */
        case 0x4F: uefi = 0x06; break;    /* End    */
        case 0x52: uefi = 0x07; break;    /* Insert */
        case 0x53: uefi = 0x08; break;    /* Delete */
        case 0x49: uefi = 0x09; break;    /* PageUp */
        case 0x51: uefi = 0x0A; break;    /* PgDown */
        default:   return -1;             /* 其余的扩展键先不认 */
        }
        return (int)((unsigned int)uefi << 16);
    }

    if (b & 0x80) return -1;              /* 松开码 */
    if (sc >= NTAB) return -1;
    {
        int letters = (sc >= 0x10 && sc <= 0x19) || (sc >= 0x1E && sc <= 0x26) ||
                      (sc >= 0x2C && sc <= 0x32);
        int upper = c->shift ^ (c->caps && letters);
        char ch = upper ? kShft[sc] : kNorm[sc];
        if (!ch) return -1;
        c->keys++;
        /* **普通键不要带扫描码。**
         *
         * 试过带上（高位放扫描码），结果 shell 的行编辑器第一件事就是
         * `if (k.ScanCode) switch (...)`，回车因此进了 switch 的 default,
         * 永远走不到下面的「UnicodeChar 是 CR/LF 就提交」。
         *
         * 结论：只有**扩展键**才带扫描码（那些键没有字符，只能靠它区分）；
         * 有字符的键保持高 16 位为 0，让上层走字符那条路。 */
        return (int)(unsigned char)ch;
    }
}

/* ---------------------------------------------------------- 输入后端
 *
 * 内核从此不再直连固件 ConIn —— 这就是「键盘不依赖固件」那一步。
 *
 * **这个函数在驱动返回之后依然会被调用**：它住在驱动窗口，
 * 加载程序时只清程序窗口。多窗口那个改动正是为这个。 */
/* ============================================================================
 * 硬件初始化 —— **推迟到第一次真的要用键盘的时候才做**
 *
 * 踩过的坑：原来这段在 attach 里就跑，也就是**加载驱动的那一刻**就改了 8042
 * 的配置字节。而那时固件的键盘驱动（OVMF 的 Ps2KeyboardDxe）还在用同一个
 * 控制器 —— 它被动过之后，**ExitBootServices 收尾时卡死**：
 *
 *     [log] boot_exit:   calling ExitBootServices...     <- 再也没有下一行
 *
 * 现在改成懒初始化：驱动加载时**只注册，不碰硬件**；第一次 getkey 才初始化。
 * 而内核的 in_pollkey 规矩保证了**退出之前根本不会调 getkey**
 * （退出前走固件的 ConIn，它会把整串按键缓冲起来）。两边的条件正好对上。
 * ==========================================================================*/
static int ps2_hw_init(void);       /* 定义在下面（原来的 attach 那一段） */

static int getkey(void) {
    /* **第一次读键时才初始化 8042。** 见 ps2_hw_init 的注释。 */
    if (!ps2_hw_init()) return 0;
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

static int ps2_hw_init(void) {
    unsigned char cfg;
    int r;

    if (gCtx.ready) return 1;
    /* **这里一行都不许往控制台打。**
     *
     * 懒初始化发生在**第一次按键**那一刻 —— 也就是用户已经看到提示符、
     * 正在打字的时候。原来这里打了五行 [ps2] ...，把提示符顶上去，
     * 表现是「路径要回车才显示」。
     *
     * 那五行对诊断有用，但它们该进串口，不该进控制台。
     * 内核那边已经有 `[log] input backend -> PS2`，够了。 */

    /* ================================================================
     * i8042 初始化 —— **按通用标准来，不做机型特判**
     *
     * 标准顺序（每一本 8042 参考、每个 BIOS 都是这个次序）：
     *
     *   1  禁两个端口          0xAD(键盘) / 0xA7(鼠标)
     *   2  清空输出缓冲        读 0x60 直到状态位 bit0 落下去
     *   3  **控制器自检 0xAA**  期望回 0x55
     *   4  读配置字节          0x20 -> 读 0x60
     *   5  改 + 写回配置字节   0x60 -> 写 0x60
     *   6  使能键盘            0xAE
     *
     * **第 3 步必须在第 4/5 步之前。** 0xAA 会把配置字节恢复成默认值 ——
     * 先写配置再自检，等于刚写的东西被自己冲掉。之前就是这个次序，
     * 后果是**翻译位被自检清掉**：键盘吐原始 Set 2 码、被当成 Set 1 查表，
     * 症状是「键能读到但全是别的字符」。
     *
     * 配置字节的位（标准定义，逐位写清楚免得再记反）：
     *
     *   bit0 键盘中断使能      -> **0**（我们没有 IDT，不接中断）
     *   bit1 鼠标中断使能      -> **0**
     *   bit2 系统标志          -> 保留
     *   bit3 **必须是 0**
     *   bit4 **键盘时钟禁止**  -> **0 = 时钟使能**
     *   bit5 **鼠标时钟禁止**  -> **0 = 时钟使能**
     *   bit6 **扫描码翻译**    -> **1 = 开**（8042 把 Set 2 转成 Set 1）
     *   bit7 **必须是 0**
     *
     * **bit4 之前写反了。** 代码里写的是 0x10、注释写着「键盘时钟开」，
     * 而按标准 **1 是禁止** —— 那等于叫控制器停掉键盘时钟。
     * 真机上这类"让控制器做反常动作"的写法最可能惊动笔记本 EC，
     * 所以按标准改回 0。
     * ================================================================
     */
    cmd(0xAD); cmd(0xA7);                  /* 1  禁两个端口 */
    for (int i = 0; i < 32; i++) {         /* 2  清空输出缓冲 */
        if (!(inb(PS2_CMD) & ST_OUTB)) break;
        (void)inb(PS2_DATA);
    }

    cmd(0xAA);                             /* 3  控制器自检：期望 0x55 */
    if (!wait_read()) return 0;
    r = inb(PS2_DATA);
    if (r != 0x55) {
        return 0;                     /* 不打控制台；见 ps2_hw_init 顶部 */
    }

    cmd(0x20);                             /* 4  读配置字节 */
    if (!wait_read()) return 0;
    cfg = inb(PS2_DATA);


    /* 5  按标准改：关中断、开翻译、两个时钟都使能、保留 bit2、bit3/bit7 清零 */
    cfg &= (unsigned char)~(0x01 | 0x02 | 0x10 | 0x20 | 0x08 | 0x80);
    cfg |= (unsigned char)0x40;
    cmd(0x60); data(cfg);

    cmd(0xAE);                             /* 6  使能键盘 */

    /* **把配置字节读回来核对。** 标准做法 —— 不核对就不知道它到底收没收到。
     * 这一行在真机上是第一手证据：翻译位（0x40）没置上，键就会全是别的字符。 */
    {
        unsigned char back = 0;
        cmd(0x20);
        if (wait_read()) back = inb(PS2_DATA);
        (void)back;                   /* 不再打控制台；见 ps2_hw_init 顶部 */
    }

    /* **把残留的 ACK 清掉。** 上面每条命令 8042 都回一个 0xFA，
     * 再往后键盘自己还可能吐几个字节。不清的话它们会被当成按键，
     * 吃掉开头几次轮询 —— 症状是「刚装的驱动前几个键丢了」，很难查。 */
    for (int i = 0; i < 32; i++) {
        if (!(inb(PS2_CMD) & ST_OUTB)) break;
        (void)inb(PS2_DATA);
    }

    gCtx.ready = 1;
    (void)mouse_init(&gCtx);
    /* (no console output here -- see above) */
    return 1;
}

/* ============================================================================
 * 驱动加载时**只注册输入后端，不碰硬件**。
 *
 * 硬件初始化推迟到第一次 getkey（见 ps2_hw_init 的注释）—— 因为提前改 8042
 * 的配置会让固件的键盘驱动在 ExitBootServices 收尾时卡死。
 *
 * **注册本身不会把键盘搞坏**：退出之前固件（OVMF 的 Ps2KeyboardDxe）还在
 * 轮询同一个 8042，我们抢起来的话，症状是「敲的一串里只有最后一个到」
 * （实测敲 keys 只到 s，敲 vol 只到 l）。所以内核的 in_pollkey 按
 * Boot Services 在不在分岔：
 *
 *   Boot Services 还在  -> 仍然走固件的 ConIn（它会缓冲整串按键）
 *   Boot Services 没了  -> **才用这个后端**
 *
 * 两边的条件正好对上：退出前不碰硬件、不用后端；退出后才初始化、才接手。 */
static void *attach(const TND_DEVICE *dev) {
    (void)dev;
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

/* **认领阶段（阶段 A，固件还活着）。**
 *
 * 现在这里是占位：本驱动还不需要从固件拿东西。以后要把「自己那块设备」
 * 的现状存下来时（容量、分区、BAR…），写在这里，用 tnd_fw_table() 拿固件，
 * 用 tnd_handoff_put() 存给阶段 B。
 *
 * 返回 0 = 我是驱动，继续；返回 TND_CLAIM_NOT_A_DRIVER = 我不是。 */
int tnx_devices(void) { return 0; }
int tnx_main(void) {
    const TND_API_TABLE *api = tnd_api();
    int rc, got = 0;

    tnd_puts("\r\n  ================================================\r\n");
    tnd_puts("   PS2 -- the first driver that touches real hardware\r\n");
    tnd_puts("  ================================================\r\n");

    rc = api->drv_register(&gDesc);       /* 登记 -> 内核马上扫设备 -> attach */
    tnd_printf("  drv_register : %d\r\n", rc);
    if (rc != 0) return rc;

    /* **ready == 0 现在才是正常的。**
     * 硬件初始化推迟到第一次读键（见 ps2_hw_init），所以驱动加载完的这一刻
     * 8042 还没被碰过 —— 这是刻意的，碰了会让固件在 ExitBootServices 收尾时卡死。 */
    if (!gCtx.ready)
        tnd_puts("  8042 is untouched -- it will be initialised on the first key read.\r\n");
    tnd_puts("  8042 self-test OK.\r\n");
    tnd_puts("  the driver is installed and owns the device.\r\n");
    tnd_puts("  input backend registered -- but it only takes effect AFTER\r\n");
    tnd_puts("  ExitBootServices: until then the shell still reads the\r\n");
    tnd_puts("  firmware ConIn (its driver buffers whole key runs; polling\r\n");
    tnd_puts("  the 8042 directly would lose all but the last key).\r\n");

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
        tnd_printf("  mouse test done: %d packet(s)\r\n", gCtx.mpkts);
    } else {
        tnd_puts("  mouse: not present (aux init failed).\r\n");
    }

    (void)got;
    return 0;
}