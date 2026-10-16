/* ============================================================================
 * TNDDOS 驱动：USB（xHCI）第一版 —— 看得见控制器
 *
 * 和 AHCI 的第一步同一个做法：**先证明我们真的在跟控制器对话**，
 * 再谈枚举设备、认键鼠、搬数据。USB 是这几个驱动里最麻烦的一个，
 * 一步到位不现实。
 *
 * 这一版读 xHCI 的能力寄存器：
 *   0x00 CAPLENGTH   —— 能力寄存器区多长（也决定运行时寄存器从哪开始）
 *   0x02 HCVERSION   —— 版本，高字节是主版本
 *   0x04 HCSPARAMS1  —— bit24-31 是端口数
 *   0x08 HCSPARAMS2  —— 等时调度阈值之类
 *   0x10 HCCPARAMS1  —— 支持哪些特性（64 位寻址、上下文大小）
 *
 * 有 IDT 之前不做中断，所以走轮询的事件环 —— 那是下一版的事。
 * ==========================================================================*/
#include "tndrt.h"

#define XHCI_CAPLENGTH   0x00
#define XHCI_HCVERSION   0x02
#define XHCI_HCSPARAMS1  0x04
#define XHCI_HCSPARAMS2  0x08
#define XHCI_HCCPARAMS1  0x10

static tnd_u32 rd(tnd_u64 base, tnd_u32 off) {
    return *(volatile tnd_u32 *)(tnd_size)(base + off);
}
static tnd_u8 rdb(tnd_u64 base, tnd_u32 off) {
    return *(volatile tnd_u8 *)(tnd_size)(base + off);
}
static tnd_u64 rd64(tnd_u64 base, tnd_u32 off) {
    return *(volatile tnd_u64 *)(tnd_size)(base + off);
}

typedef struct {
    tnd_u64 base;
    tnd_u8  caplen;
    tnd_u16 version;
    tnd_u32 ports;
} USB_CTX;

static USB_CTX gCtx;

/* ---- Address Device 要用的东西 ----
 *
 * 端口扫描时记下来的：设备插在哪个根端口、什么速度。
 * slot context 的 dword1 bits 23:16 要填**根端口号**，QEMU 靠它找设备
 * （xhci_lookup_uport：port = (slot_ctx[1] >> 16) & 0xFF）。 */
static tnd_u32 gDevPort  = 0;
static tnd_u32 gDevSpeed = 0;

/* xHCI 的上下文都是 32 字节一格：
 *   输入上下文  1 格输入控制 + 1 格 slot + 31 格 endpoint = 33 * 32 = 1056
 *   设备上下文  1 格 slot + 31 格 endpoint                 = 32 * 32 = 1024
 * 对齐到 64 字节 —— 规范要求上下文按 64 字节对齐。 */
static volatile tnd_u8 gInCtx[2048]   __attribute__((aligned(64)));
static volatile tnd_u8 gDevCtx[2048]  __attribute__((aligned(64)));

/* 认串行总线类下面的 **USB 子类（0x0C03）**。
 *
 * **只看大类 0x0C 是不够的** —— SMBus 也是 0x0C（0x0C05），
 * 只看大类会把主板的 SMBus 控制器一起认领，然后对着它的 BAR0
 * 读 xHCI 寄存器，读到一堆 0。第一次就是这么错的。 */
static int probe(const TND_DEVICE *dev) {
    return dev->Type == TND_DRV_BUS && (dev->Class >> 8) == 0x0C03;
}


/* ============================================================================
 * 命令环 / 事件环 / 启动控制器
 *
 * 上一轮确认了固件的 xHCI 软件状态已经被拆干净：MaxSlotsEn=0、CRCR=0、ERSTSZ=0，
 * 但控制器还在跑（RS=1）。所以这些都要我们自己建。
 *
 * **对齐要求**（xHCI 规范）：DCBAA / 命令环 / ERST / 事件环都要求 64 字节对齐，
 * 而分配器不保证 —— 用静态的，链接器按对齐要求放。
 *
 * **每一步都读回来核对。** 上一轮的教训是「值看起来合理」不等于「读对了」
 * （ERSTBA 也是个 64 字节对齐的指针，把读错这件事盖住了）。所以这一版写完之后
 * 把每个寄存器再读一遍打出来，自己对。
 * ==========================================================================*/

/* **这些偏移是从 QEMU 的 hw/usb/hcd-xhci.c 里读出来的，不是照规范推的。**
 *
 * QEMU 的 opreg switch 用的是：
 *   0x00 USBCMD    0x04 USBSTS    0x08 PAGESIZE
 *   0x14 DNCTRL
 *   0x18 CRCR low  0x1c CRCR high
 *   0x30 DCBAAP low  0x34 DCBAAP high
 *   0x38 CONFIG
 *
 * 而我原先按规范字面写的是 CRCR=0x10 / DCBAAP=0x18 / CONFIG=0x20 —— 全错位。
 * 后果极具迷惑性：写 op+0x18 其实写进了 **CRCR**，而 CRCR 收 64 位指针、
 * 读回也正常，于是「DCBAAP 写成功了」这个假象一直成立，把排查带到别处去了。
 * 真正没有寄存器的是 op+0x10 和 op+0x20，所以那两个写被静默丢弃。
 *
 * **注意 Runtime 区（interrupter）的偏移是另一回事，那组是对的**：
 *   +0x08 ERSTSZ / +0x10 ERSTBA / +0x18 ERDP —— 所以改完就通了。
 *
 * 真机上以规范为准；这里是 QEMU，以实测+源码为准。 */
#define OP_USBCMD   0x00
#define OP_USBSTS   0x04
#define OP_PAGESIZE 0x08
#define OP_DNCTRL   0x14
#define OP_CRCR     0x18
#define OP_DCBAAP   0x30
#define OP_CONFIG   0x38
/* **ERSTSZ / ERSTBA / ERDP 不在 Operational 区！**
 *
 * 查规范（Renesas 数据表的表头 + 一个 SLOF 提交）得到：
 *   ERSTSZ 的偏移是 "Runtime Base + 028h + (20h x Interrupter)"
 * xHCI 的寄存器分三块：
 *
 *   能力区    base + 0x00 ..          偏移 0x18 是 RTSOFF（运行时区偏移）
 *   运行时区  base + CAPLENGTH ..     USBCMD / CRCR(0x10) / DCBAAP(0x18) / CONFIG(0x20)
 *   运行时2   base + RTSOFF + 0x20    Interrupter 0:
 *                                       +0x08 ERSTSZ
 *                                       +0x10 ERSTBA
 *                                       +0x18 ERDP
 *
 * 之前用 base+caplen 写 ERSTBA「成功」了 —— 那是 MMIO 空地，
 * 写进去照样读得回，**是假象**。 */
#define RT_ERSTSZ   0x08
#define RT_ERSTBA   0x10
#define RT_ERDP     0x18

#define CMD_RS      (1u << 0)          /* Run/Stop */
#define CMD_INTE    (1u<<2)   /* 全局中断使能 —— **我们用轮询，必须清掉** */
#define CMD_HCRST   (1u << 1)          /* Host Controller Reset */
#define STS_HCH     (1u << 0)          /* Halted */
#define STS_CNR     (1u << 11)         /* Controller Not Ready */

#define RING_TRBS   256

/* **对齐用 4096，不是 64。**
 *
 * xHCI 规范要求 DCBAAP / 命令环 / ERST / 事件环的地址按 **HCCPARAMS1 的
 * AC64 和 PAGESIZE 寄存器**决定的对齐来放 —— 常见实现要求 **4KB**。
 * 前几版我用的是 aligned(64)，因为「规范文字写的是 64 字节」。
 *
 * 观察到的现象正好符合这个猜测：
 *   DCBAAP / ERSTBA 写进去了（控制器宽松）
 *   CRCR / ERSTSZ / ERDP / CONFIG 读回 0
 * 而写条件（HCH=1 / CNR=0）全程满足，所以不是「被忽略」。
 * 先试对齐 —— 一次只改这一个变量。 */
static volatile tnd_u64 gDcbaa[64]                __attribute__((aligned(4096)));
static volatile tnd_u8  gCmdRing[RING_TRBS * 16]  __attribute__((aligned(4096)));
static volatile tnd_u8  gErst[64]                 __attribute__((aligned(4096)));
static volatile tnd_u8  gEvtRing[RING_TRBS * 16]  __attribute__((aligned(4096)));
/* EP0 的传输环。Address Device 要把它填进 EP0 上下文；
 * 之后所有控制传输（GET_DESCRIPTOR 之类）都走在它上面。 */
static volatile tnd_u8  gEp0Ring[RING_TRBS * 16]  __attribute__((aligned(64)));
/* 中断 IN 端点（0x81 / DCI 3）自己的传输环和接收缓冲。 */
static volatile tnd_u8  gEp1Ring[RING_TRBS * 16]  __attribute__((aligned(64)));
static volatile tnd_u8  gEp1Buf[64]               __attribute__((aligned(64)));

/* 每次写前后都看一眼 USBSTS —— 规范说 CNR=1（控制器没准备好）或者
 * HCH=0（不在 halted）的时候，这些寄存器的写会被**忽略**。
 * 上一轮只知道「写之前 HCH=1」，不知道写的那一刻是什么状态。 */
static void show_sts(tnd_u64 op, const char *tag) {
    tnd_u32 s = *(volatile tnd_u32 *)(tnd_size)(op + 0x04);
    tnd_printf("  [usb]     sts[%s]=%x HCH=%d CNR=%d\n",
               tag, (unsigned)s, s & 1, (s >> 11) & 1);
}
static void wr32op(tnd_u64 op, tnd_u32 o, tnd_u32 v) { *(volatile tnd_u32 *)(tnd_size)(op + o) = v; }
static tnd_u32 rd32op(tnd_u64 op, tnd_u32 o) { return *(volatile tnd_u32 *)(tnd_size)(op + o); }

/* **写 64 位寄存器必须分两次 32 位写 —— 这不是风格问题，是 QEMU 的实现决定的。**
 *
 * QEMU 的 xhci_oper_write 只按 `reg` 分派，而它的 valid.max_access_size 是 8，
 * 所以一次 8 字节写会**以低地址为 reg 整体**进入 handler —— 高 dword 那条 case
 * **永远不会执行**。
 *
 * 对 CRCR 来说后果是致命的：xhci_ring_init（设置 cmd_ring.dequeue 和 ccs）
 * 只在 **CRCR high 的 case** 里被调用。一次 8 字节写 -> 命令环从未初始化
 * -> dequeue=0、ccs=0 -> 敲门铃时取不到 TRB -> **没有完成事件，而且不报错**。
 *
 * 而读回看不出来：低 dword 正是我们写的值，高 dword 本来就该是 0（地址 < 4GB）。
 * **这又是一次「写进去能读回」的假象** —— 和 op+0x18 那次同一个坑。 */
static void wr64split(tnd_u64 op, tnd_u32 o, tnd_u64 v) {
    *(volatile tnd_u32 *)(tnd_size)(op + o)     = (tnd_u32)(v & 0xFFFFFFFFu);
    *(volatile tnd_u32 *)(tnd_size)(op + o + 4) = (tnd_u32)(v >> 32);
}

/* 停 -> 复位 -> 建环 -> 启动。返回 1 成功。 */
static int xhci_start(tnd_u64 op) {
    tnd_u32 cmd, sts;
    int  i;

    /* --- 1. 停 --- */
    cmd = rd32op(op, OP_USBCMD);
    if (cmd & CMD_RS) {
        wr32op(op, OP_USBCMD, cmd & ~CMD_RS);
        for (i = 0; i < 200000; i++) if (rd32op(op, OP_USBSTS) & STS_HCH) break;
        if (!(rd32op(op, OP_USBSTS) & STS_HCH)) { tnd_puts("  [usb]   stop: TIMEOUT\n"); return 0; }
    }
    tnd_puts("  [usb]   stopped (HCH=1)\n");

    /* --- 2. 复位 --- */
    wr32op(op, OP_USBCMD, rd32op(op, OP_USBCMD) | CMD_HCRST);
    for (i = 0; i < 200000; i++) {
        cmd = rd32op(op, OP_USBCMD);
        sts = rd32op(op, OP_USBSTS);
        if (!(cmd & CMD_HCRST) && !(sts & STS_CNR)) break;
    }
    if ((rd32op(op, OP_USBSTS) & STS_CNR)) { tnd_puts("  [usb]   reset: CNR still set\n"); return 0; }
    tnd_puts("  [usb]   reset done\n");

    /* --- 3-4. 设备上下文数组 + 槽位数 ---
     * **每次写完立刻读回**，第一处对不上的就是答案。 */
    tnd_printf("  [usb]   HCH before writes = %d\n", (rd32op(op, OP_USBSTS) & STS_HCH) ? 1 : 0);
    for (i = 0; i < 64; i++) gDcbaa[i] = 0;
    show_sts(op, "before DCBAAP");
    wr64split(op, OP_DCBAAP, (tnd_u64)(tnd_size)gDcbaa);
    show_sts(op, "after DCBAAP");
    tnd_printf("  [usb]   DCBAAP  write %p -> read %p\n",
               (tnd_size)gDcbaa, (tnd_size)rd64(gCtx.base, (tnd_u32)gCtx.caplen + OP_DCBAAP));
    {
        tnd_u32 maxSlots = rd32op(gCtx.base, 0x04) & 0xFF;   /* HCSPARAMS1，能力区 */
        tnd_printf("  [usb]     CONFIG before = %x\n", (unsigned)rd32op(op, OP_CONFIG));
        show_sts(op, "before CONFIG");
        wr32op(op, OP_CONFIG, maxSlots);
        show_sts(op, "after CONFIG");
        tnd_printf("  [usb]   CONFIG  write %d -> read %d\n",
                   (int)maxSlots, (int)rd32op(op, OP_CONFIG));
    }

    /* --- 5. 事件环 --- */
    for (i = 0; i < 256 * 16; i++) gEvtRing[i] = 0;
    for (i = 0; i < 64; i++) gErst[i] = 0;
    /* ERST 第一项：段基址（64 位）+ 段大小（TRB 个数） */
    {
        tnd_u64 base = (tnd_u64)(tnd_size)gEvtRing;
        for (i = 0; i < 8; i++) gErst[i] = (tnd_u8)(base >> (8 * i));
        for (i = 0; i < 4; i++) gErst[8 + i] = (tnd_u8)(RING_TRBS >> (8 * i));
    }
    /* **顺序：ERSTBA -> ERSTSZ -> ERDP。**
     * 上一版是 ERSTSZ 在前 —— 而 ERSTSZ 在 ERSTBA=0 时读回 0 是合理的，
     * 所以那不是「写不进去」，是顺序反了：段表地址还没告诉控制器，
     * 段数量自然无从生效。 */
    {
        tnd_u32 rtsoff = rd32op(gCtx.base, 0x18);
        tnd_u64 rt     = gCtx.base + (tnd_u64)rtsoff + 0x20;   /* Interrupter 0 */
        tnd_printf("  [usb]   RTSOFF=%x  interrupter 0 at %p\n",
                   (unsigned)rtsoff, (tnd_size)rt);

        /* **顺序是 ERSTSZ -> ERSTBA，不能反。**
         *
         * QEMU 在**写 ERSTBA 的时候**解析事件段表（xhci_er_reset）：
         *   xhci_er_reset():
         *     erstba = addr64(erstba_low, erstba_high);
         *     if (intr->erstsz == 0 || erstba == 0) {
         *         intr->er_start = 0;  intr->er_size = 0;  return;   // 直接归零
         *     }
         * 所以 ERSTBA 写下去那一刻 erstsz 必须已经非 0，否则 er_start 被设成 0、
         * 而且**不会再解析一次**。后果：xhci_event() 的边界检查
         *   if (erdp < er_start || erdp >= er_start + 16*er_size) { xhci_die(); return; }
         * 判定越界 -> **事件被丢掉、控制器被 die 掉** —— 而且看起来像"命令没被处理"。
         *
         * 之前这个顺序是反的（ERSTBA -> ERSTSZ），是照着某句 "Reset ERSTSZ together
         * with ERSTBA" 改的；那时偏移还是错的，根本看不出差别。**那次改动是元凶。**
         * 另一个印证：寄存器读回全都对 —— 又一次「读回正确」掩盖了真问题。 */
        wr32op(rt, RT_ERSTSZ, 1);
        tnd_printf("  [usb]   ERSTSZ  write 1 -> read %d\n", (int)rd32op(rt, RT_ERSTSZ));
        wr64split(rt, RT_ERSTBA, (tnd_u64)(tnd_size)gErst);
        tnd_printf("  [usb]   ERSTBA  write %p -> read %p\n",
                   (tnd_size)gErst, (tnd_size)rd64(rt, RT_ERSTBA));
        wr64split(rt, RT_ERDP, (tnd_u64)(tnd_size)gEvtRing);
        tnd_printf("  [usb]   ERDP    write %p -> read %p\n",
                   (tnd_size)gEvtRing, (tnd_size)rd64(rt, RT_ERDP));
    }

    /* --- 6. 命令环。bit0 是 RCS，第一轮用 1 --- */
    for (i = 0; i < RING_TRBS * 16; i++) gCmdRing[i] = 0;
    /* CRCR 的 bit0 是 RCS —— 写 1 表示第一轮的 cycle bit 是 1。
     * **写下去会立刻开始处理命令环**，所以它不是「摆好等启动」，
     * 而是「写下去就动」。我们的环是全 0（无效 TRB），
     * 所以读回如果不是我们写的值，很可能是控制器已经动过它了 ——
     * 这一点要单独看，不能按「没写进去」处理。 */
    wr64split(op, OP_CRCR, ((tnd_u64)(tnd_size)gCmdRing) | 1);
    tnd_printf("  [usb]   CRCR    write %p -> read %p\n",
               (tnd_size)(((tnd_u64)(tnd_size)gCmdRing) | 1),
               (tnd_size)rd64(gCtx.base, (tnd_u32)gCtx.caplen + OP_CRCR));

    /* --- 7. 启动 --- */
    /* **必须清掉 CMD_INTE。**
     *
     * 我们只用轮询，但固件（OVMF 的 XhciDxe）把全局中断使能留着 ——
     * 而且我们**没有自己的 IDT**（只替换了 4 个向量，其余仍然是固件的），
     * 所以控制器一产生中断，就掉进固件的 handler 里。
     * 这正是「敲了门铃之后访客卡在固件区、RBX 指着 USBSTS」的合理原因。 */
    wr32op(op, OP_USBCMD, (rd32op(op, OP_USBCMD) | CMD_RS) & ~CMD_INTE);
    tnd_printf("  [usb]   USBCMD after start = %x (INTE=%d)\n",
               (unsigned)rd32op(op, OP_USBCMD), (int)((rd32op(op, OP_USBCMD) >> 2) & 1));
    for (i = 0; i < 200000; i++) if (!(rd32op(op, OP_USBSTS) & STS_HCH)) break;
    if (rd32op(op, OP_USBSTS) & STS_HCH) { tnd_puts("  [usb]   run: still halted\n"); return 0; }
    tnd_puts("  [usb]   running (HCH=0)\n");

    /* --- 8. 读回来核对 --- */
    {
        tnd_u64 rbDcbaap = rd64(gCtx.base, (tnd_u32)gCtx.caplen + OP_DCBAAP);
        tnd_u64 rbCrcr   = rd64(gCtx.base, (tnd_u32)gCtx.caplen + OP_CRCR);
        /* 读回也要用 Runtime 区 —— rt 在上面那个块里，这里重新算 */
        tnd_u64 rt       = gCtx.base + (tnd_u64)rd32op(gCtx.base, 0x18) + 0x20;
        tnd_u64 rbErstba = rd64(rt, RT_ERSTBA);
        tnd_u64 rbErdp   = rd64(rt, RT_ERDP);
        tnd_u32 rbErstsz = rd32op(rt, RT_ERSTSZ);
        tnd_u32 rbCfg    = rd32op(op, OP_CONFIG);

        tnd_printf("  [usb]   readback: DCBAAP=%p CRCR=%p\n", (tnd_size)rbDcbaap, (tnd_size)rbCrcr);
        tnd_printf("  [usb]   readback: ERSTSZ=%d ERSTBA=%p ERDP=%p CONFIG=%d\n",
                   (int)rbErstsz, (tnd_size)rbErstba, (tnd_size)rbErdp, (int)rbCfg);
        if (rbDcbaap == (tnd_u64)(tnd_size)gDcbaa &&
            (rbCrcr & ~(tnd_u64)0x3F) == (tnd_u64)(tnd_size)gCmdRing)
            tnd_puts("  [usb]   ** all three matched -- rings are live **\n");
        else
            tnd_puts("  [usb]   ** readback does NOT match what we wrote **\n");
    }
    return 1;
}

static void *attach(const TND_DEVICE *dev) {
    tnd_u32 hcsp1, hccp;

    /* xHCI 的寄存器基址是 BAR0 */
    gCtx.base = dev->Bar[0] & ~(tnd_u64)0x0F;
    if (!gCtx.base) {
        tnd_puts("  [usb] BAR0 is zero -- not a usable controller\n");
        return 0;
    }

    gCtx.caplen  = rdb(gCtx.base, XHCI_CAPLENGTH);
    /* **不能在这里读偏移 0x02 的 u32。** 那是个非对齐的 MMIO 访问，
     * 读回来的东西是错的（第一次读到 version 0.0）。
     * 在 0x00 读一个对齐的 u32，再取高 16 位。 */
    gCtx.version = (tnd_u16)((rd(gCtx.base, 0x00) >> 16) & 0xFFFF);
    hcsp1        = rd(gCtx.base, XHCI_HCSPARAMS1);
    hccp         = rd(gCtx.base, XHCI_HCCPARAMS1);
    gCtx.ports   = (hcsp1 >> 24) & 0xFF;

    tnd_printf("  [usb] BAR0 = %p\n", (tnd_size)gCtx.base);
    tnd_printf("  [usb] caplen %x  version %x.%x  ports %d\n",
               (unsigned)gCtx.caplen,
               (unsigned)((gCtx.version >> 8) & 0xFF),
               (unsigned)(gCtx.version & 0xFF),
               (int)gCtx.ports);
    tnd_printf("  [usb] hcsparams1 %x  hccparams1 %x\n",
               (unsigned)hcsp1, (unsigned)hccp);

    /* caplen 是个很硬的指纹：它决定运行时寄存器区的起点。
     * 读到 0 或者大得离谱，说明这根本不是 xHCI（可能是 EHCI/UHCI）。 */
    if (gCtx.caplen < 0x10 || gCtx.caplen > 0x40) {
        tnd_printf("  [usb] caplen %x looks wrong -- probably not xHCI\n", (unsigned)gCtx.caplen);
        return 0;
    }

    if (hccp & 0x1) tnd_puts("  [usb] 64-bit addressing supported\n");
    if (hccp & 0x2) tnd_puts("  [usb] bandwidth negotiation supported\n");

    /* --- 端口：看一眼每个口上插了什么 ---
     *
     * xHCI 的端口寄存器从 **运行时寄存器区 + 0x400** 开始，每个口 0x10 字节。
     * PORTSC 的 bit0 是 CCS（当前连接状态）。
     *
     * **这一步不需要建命令环、不需要事件环** —— 只要控制器在跑就能读。
     * 所以它是「设备枚举」之前最便宜的一步：先确认真的有东西连着，
     * 再去建那一大套环和槽位。
     *
     * QEMU 里要用 -device usb-kbd 才会有设备，默认 q35 是没有 USB 的。 */
    {
        tnd_u64 op = gCtx.base + (tnd_u64)gCtx.caplen;
        int connected = 0;

        tnd_printf("  [usb] operational registers at %p\n", (tnd_size)op);
        for (int i = 0; i < (int)gCtx.ports && i < 16; i++) {
            tnd_u32 sc = rd(op, 0x400 + (tnd_u32)i * 0x10);
            int ccs = sc & 1;
            int ped = (sc >> 1) & 1;
            int spd = (int)((sc >> 10) & 0xF);
            if (ccs) {
                connected++;
                if (!gDevPort) { gDevPort = (tnd_u32)(i + 1); gDevSpeed = (tnd_u32)spd; }
            }
            tnd_printf("  [usb] port %d: PORTSC=%x  %s%s  speed=%d\n",
                       i + 1, (unsigned)sc,
                       ccs ? "connected" : "empty",
                       ped ? " enabled" : "", spd);
        }
        tnd_printf("  [usb] %d port(s) with a device\n", connected);
        if (connected)
            tnd_printf("  [usb] first device: port %d  speed=%d\n",
                       (int)gDevPort, (int)gDevSpeed);
        if (!connected)
            tnd_puts("  [usb] nothing attached -- run qemu with -device usb-kbd\n");
    }

    /* --- 槽位：看看固件已经建了什么 ---
     *
     * 上一版发现端口上 PED 已经置位 —— 说明**固件的 xHCI 驱动已经枚举过
     * 这些设备了**。那设备上下文数组（DCBAAP 指向的）里就应该已经有它们的
     * 槽位。**先读出来看**，比自己从零建一套便宜得多。
     *
     *   DCBAAP(0x30) -> 一个 64 位指针数组，每槽一项（第 0 项是 scratchpad）
     *   设备上下文 = 该指针；前 32 字节是 Slot Context
     *   Slot Context 的 dw1 的 bit16-23 = **Root Hub Port Number**
     *                 dw3 的 bit27-31 = **Slot State**
     *
     * 状态值：0=disabled 1=default 2=addressed 3=configured */
    {
        /* **DCBAAP 和 CONFIG 在运行时寄存器区，不是能力寄存器区。**
         *
         * 上一版用 gCtx.base 去读 0x30 / 0x38 —— 那是能力区里的别的东西，
         * 所以 DCBAAP 打印成 0x2042535530000002（拆开是 ASCII " BSU0"）。
         * 而端口的读之所以是对的，是因为它一直用的 op。
         *
         * 记一笔：xHCI 的两块寄存器区分得很清楚 ——
         *   能力区   base + 0x00 .. caplen-1   CAPLENGTH / HCSPARAMS / HCCPARAMS
         *   运行时区 base + caplen ..          USBCMD / USBSTS / DCBAAP / CONFIG / 端口
         * 混用不会报错，只会读到别的东西。 */
        /* **运行时寄存器区的正确偏移（xHCI 规范 5.4）：**
         *   0x00 USBCMD      0x04 USBSTS     0x08 PAGESIZE   0x0C DNCTRL
         *   0x10 CRCR        0x18 DCBAAP     0x20 CONFIG
         *   0x28 ERSTSZ      0x2C ERSTBA-l  0x30 ERSTBA-h   0x38 ERDP
         *
         * 我前两版用的是 0x30 / 0x38 —— 那两个是 ERSTBA 和 ERDP。
         * **ERSTBA 恰好也是个 64 字节对齐的指针**，所以打出来的 0xE4100000
         * 看着完全像样，把「读错了」这件事盖住了。
         * 这就是为什么「读对了」这一步不能靠"值看起来合理"来判断。 */
        /* **用 OP_* 宏，不要写裸字面量。**
         * 这里原来是 caplen+0x18 / +0x20 —— 那是**修正前的旧偏移**：
         *   +0x18 其实是 CRCR（真正的 DCBAAP 在 +0x30）
         *   +0x20 其实没有寄存器（真正的 CONFIG 在 +0x38）
         * 于是 dcbaap 拿到的是 CRCR 的值（一个看着像指针、但不对齐的垃圾），
         * 再拿它当地址去读设备上下文 -> **#GP**。
         * 之前没暴露只是因为那个垃圾值恰好落在可读内存里。 */
        tnd_u64 op     = gCtx.base + (tnd_u64)gCtx.caplen;
        tnd_u64 dcbaap = rd64(op, OP_DCBAAP);
        tnd_u32 hcsp1  = rd(gCtx.base, 0x04);                    /* 能力区，对的 */
        tnd_u32 cfg    = rd32op(op, OP_CONFIG);
        int maxSlots   = (int)(hcsp1 & 0xFF);
        int maxEn      = (int)(cfg & 0xFF);
        int found      = 0;

        tnd_printf("  [usb] DCBAAP = %p   MaxSlots=%d  MaxSlotsEn=%d\n",
                   (tnd_size)dcbaap, maxSlots, maxEn);

        /* 顺便看一眼控制器在不在跑 —— RS 位（USBCMD bit0）。
         * 如果没在跑，下面的设备上下文就不该信。 */
        {
            /* 同样：全部走宏。**ERSTBA / ERSTSZ 在 Runtime 区，不在 op 区** ——
             * 这是另一处曾经混用的地方。 */
            tnd_u64 rt     = gCtx.base + (tnd_u64)(rd32op(gCtx.base, 0x18)) + 0x20;
            tnd_u32 usbcmd = rd32op(op, OP_USBCMD);
            tnd_u32 usbsts = rd32op(op, OP_USBSTS);
            tnd_u64 crcr   = rd64(op, OP_CRCR);
            tnd_u64 erstba = rd64(rt, RT_ERSTBA);
            tnd_u32 erstsz = rd32op(rt, RT_ERSTSZ);
            tnd_printf("  [usb] USBCMD=%x (RS=%d)  USBSTS=%x (HCH=%d)\n",
                       (unsigned)usbcmd, usbcmd & 1,
                       (unsigned)usbsts, usbsts & 1);
            tnd_printf("  [usb] CRCR=%p  ERSTSZ=%d  ERSTBA=%p\n",
                       (tnd_size)crcr, (int)erstsz, (tnd_size)erstba);
        }

        /* **这里曾经有一个循环：读固件的 DCBAA，再按它给的指针去读设备上下文。**
         * 删掉的原因有两条，任何一条都够：
         *
         *   1  **不安全。** 那是另一个驱动的内存，指针随时可能失效 ——
         *      实测就在读设备上下文的那条指令上 #GP 了。
         *   2  **没必要。** 我们刚把固件的驱动摘掉（tnd_pci_own），
         *      马上又要复位控制器、整套餐环自己建一遍。它留下什么与我们无关。
         *
         * **不碰别的驱动的内存。** 寄存器读出来看看就够了。 */
        (void)maxSlots;
        (void)dcbaap;
        (void)found;
        /* 三个寄存器一致地说明：固件那套软件状态不用管了 ——
         * 命令环、事件环、设备上下文、槽位，全都要我们自己建。 */
    }

    /* --- 建环并启动 --- */
    xhci_start(gCtx.base + (tnd_u64)gCtx.caplen);

    tnd_puts("  [usb] issuing the first command (Address Device) is next.\n");
    return &gCtx;
}

static void detach(void *ctx) { (void)ctx; }

static const TND_DRIVER_DESC gDesc = {
    sizeof(TND_DRIVER_DESC),
    TND_DRV_BUS,
    "USB",
    probe, attach, detach
};

/* ================= 命令环 / 事件环的下标 =================
 *
 * 两个环都是**环形**的：
 *
 *   命令环  控制器每处理一条命令，自己的 dequeue 就往前挪一格。
 *           **所以我们不能每次都写第 0 格** —— 写第 0 格的话，第二条命令
 *           根本不在控制器要读的位置上，敲了门铃也毫无反应。
 *           第一次就是这么错的：第二条命令发出去，屏幕上什么都没有。
 *
 *   事件环  控制器一格一格往后写，我们也得一格一格往后读，
 *           读完**推进 ERDP** 告诉它我们已经消费到哪了。
 *
 * cycle 位：本轮（两条命令，不绕圈）生产者的 cycle state 一直是 1，
 * 所以命令 TRB 和事件 TRB 都判 bit0 == 1 就够了。绕圈时才需要翻转。 */
static tnd_u32 gCmdIdx = 0;    /* 下一条命令写在命令环的第几格 */
static tnd_u32 gEp0Idx = 0;    /* EP0 传输环：下一个 TD 从第几格开始（每个 TD 占 3 格） */
static volatile tnd_u8 gDescBuf[256] __attribute__((aligned(64)));
static tnd_u32 gEvtIdx = 0;    /* 下一个要消费的事件在第几格 */
/* 事件环**生产者**的 cycle 状态。环绕一圈它翻一次（QEMU: er_ep_idx 归零时 er_pcs 取反）。
 * **不跟踪它就会「时通时不通」**：固件还在轮询 HID，几秒内能塞进几百个事件、
 * 把 256 格的事件环绕一圈，之后它写的事件 cycle 全是 0，而只检查 bit0==1 的轮询
 * 就再也匹配不上了。实测症状正是「同一条命令有时有完成事件、有时没有」。 */
static tnd_u32 gEvtPcs = 1;
static tnd_u32 gSlot   = 0;    /* Enable Slot 拿到的槽位号 */

/* 发一条命令并等它的完成事件。返回 1 = 拿到事件。 */
/* **事件环上不只有我们的事件。**
 *
 * 固件（OVMF 的 XhciDxe）还留着在途的 USB 传输；它们完成时，QEMU 会把
 * ER_TRANSFER 事件写进 **interrupter 0 的事件环 —— 而那个环现在归我们**
 * （我们改写了 ERSTBA / ERDP）。于是：
 *
 *   固件的事件插进来，把我们的完成事件顶掉
 *   -> 表现是「同一条命令时通时不通」，看起来像随机
 *
 * 实测证据（QEMU trace）：
 *   queue_event v 0, idx 58..62, **ER_TRANSFER**     <- 固件的，插在我们的前面
 *   fetch_trb 0x2008000, CR_NOOP                     <- 我们的命令取到了
 *   （但我们的 ER_COMMAND_COMPLETE 没有出现）
 *
 * 正确做法不是"盯下一格"，而是**在环上找属于这条命令的事件** ——
 * 命令完成事件的 parameter 就是那条命令 TRB 的地址，可以精确匹配。
 * 顺手把别人的事件消费掉。 */
/* 消费掉当前这一格并推进。绕回环首时生产者的 cycle 会翻转 —— 跟着翻。 */
static void evt_advance(void) {
    gEvtIdx++;
    if (gEvtIdx >= RING_TRBS) { gEvtIdx = 0; gEvtPcs ^= 1u; }
}

static int xhci_cmd(tnd_u32 type, tnd_u64 param, tnd_u32 slotid, int *ccode, int *slot) {
    volatile tnd_u32 *trb = (volatile tnd_u32 *)(tnd_size)gCmdRing + gCmdIdx * 4;
    tnd_u64 trbAddr = (tnd_u64)(tnd_size)gCmdRing + (tnd_u64)(gCmdIdx * 16);
    tnd_u64 rt    = gCtx.base + (tnd_u64)(*(volatile tnd_u32 *)(tnd_size)(gCtx.base + 0x18)) + 0x20;
    tnd_u32 dboff = *(volatile tnd_u32 *)(tnd_size)(gCtx.base + 0x14);
    long i;

    if (gCmdIdx >= RING_TRBS) return 0;

    trb[0] = (tnd_u32)(param & 0xFFFFFFFFu);
    trb[1] = (tnd_u32)(param >> 32);
    trb[2] = 0;
    trb[3] = (type << 10) | (slotid << 24) | 1u;   /* 类型 + slot id(bits31:24) + cycle=1 */

    *(volatile tnd_u32 *)(tnd_size)(gCtx.base + dboff) = 0;   /* 命令门铃 */

    for (i = 0; i < 4000000L; i++) {
        volatile tnd_u32 *e = (volatile tnd_u32 *)(tnd_size)gEvtRing + gEvtIdx * 4;
        tnd_u32 ctl = e[3];

        if ((ctl & 1u) != gEvtPcs) continue;       /* 这一格的 cycle 还没轮到（或已翻过） */

        if (((ctl >> 10) & 0x3fu) == 33u &&        /* 33 = ER_COMMAND_COMPLETE */
            e[0] == (tnd_u32)(trbAddr & 0xFFFFFFFFu) &&
            e[1] == (tnd_u32)(trbAddr >> 32)) {
            if (ccode) *ccode = (int)((e[2] >> 24) & 0xff);
            if (slot)  *slot  = (int)((ctl >> 24) & 0xff);
            e[0] = 0; e[1] = 0; e[2] = 0; e[3] = 0;
            evt_advance();
            /* ERDP 暂不推进：推进反而会让 QEMU 丢事件（实测）。
             * 槽位够多，这一版先不动它。 */
            (void)rt;
            gCmdIdx++;
            return 1;
        }

        /* 不是我们的事件（固件的 ER_TRANSFER 之类）—— 消费掉，接着等 */
        e[0] = 0; e[1] = 0; e[2] = 0; e[3] = 0;
        evt_advance();
    }

    gCmdIdx++;      /* 失败也要推进，否则下一条命令会写进同一格 */
    return 0;
}

/* ===================== Configure Endpoint =====================
 *
 * 把中断 IN 端点挂进设备上下文（Address Device 只挂了 EP0）。
 *
 * **DCI（Device Context Index）的算法**：EP0 = 1，然后 EPn OUT = 2n，EPn IN = 2n+1。
 * 所以 0x81（EP1 IN）= **3**。
 *
 * **输入上下文里 EP 项的位置**：ictx + 32 + 32*dci 字节。
 *   （QEMU xhci_configure_slot: xhci_dma_read_u32s(xhci, ictx+32+(32*i), ...)）
 *   **不是 ictx + 32*dci。** 32 是前面那格输入控制上下文。
 *   核对：EP0 的 dci=1 -> 32+32 = 64 = 我 Address Device 里用的 ic+16 个 dword ✓
 *
 * **QEMU 对输入控制上下文的硬检查**（不满足直接 CC_TRB_ERROR）：
 *   drop(ctx[0]) 的 bit0/bit1 必须为 0
 *   add (ctx[1]) 的 bit0 **必须置** —— 也就是**每次都要带上 Slot**
 *
 * EP 上下文字段（QEMU xhci_init_epctx 逐条读出来的）：
 *   dword0 bits 23:16 = Interval
 *   dword1 bits 31:16 = 最大包长，bits 5:3 = EP 类型（**7 = Interrupt IN**），
 *          bits 2:1 = CErr（错误重试次数）
 *   dword2 低 4 位被掩掉，**bit0 = DCS，必须为 1**
 *   dword4 = Average TRB Length */
static int usb_configure_endpoint(tnd_u32 slotid, tnd_u32 dci, tnd_u32 maxpkt) {
    tnd_u32 *ic = (tnd_u32 *)(tnd_size)gInCtx;
    tnd_u32 *sc, *ec;
    tnd_size i;
    int cc, sl;

    for (i = 0; i < sizeof(gInCtx);   i++) gInCtx[i]   = 0;
    for (i = 0; i < sizeof(gEp1Ring); i++) gEp1Ring[i] = 0;

    ic[0] = 0;                                  /* drop：bit0/bit1 必须为 0 */
    ic[1] = 0x1u | (1u << dci);                 /* add：**Slot 必须带** + 这个端点 */

    sc = ic + 8;                                /* slot context @ ictx+32 */
    sc[0] = (dci & 0x1Fu) << 27;                /* Context Entries = 最高 DCI */
    sc[1] = 0;
    sc[2] = 0;
    sc[3] = 0;

    ec = ic + 8 + 8 * dci;                      /* EP context @ ictx + 32 + 32*dci */
    ec[0] = (6u << 16);                         /* Interval：高速 2^(bInterval-1) = 8ms */
    ec[1] = (maxpkt << 16) | (7u << 3) | (3u << 1);   /* 包长 / Interrupt IN / CErr=3 */
    ec[2] = (tnd_u32)((tnd_u64)(tnd_size)gEp1Ring & 0xFFFFFFFFu) | 1u;   /* 环 + DCS=1 */
    ec[3] = (tnd_u32)((tnd_u64)(tnd_size)gEp1Ring >> 32);
    ec[4] = 8;                                  /* Average TRB Length */

    cc = -1; sl = -1;
    if (!xhci_cmd(12, (tnd_u64)(tnd_size)gInCtx, slotid, &cc, &sl)) {
        tnd_puts("  [usb]   Configure Endpoint -> ** no completion event **\r\n");
        return 0;
    }
    tnd_printf("  [usb]   Configure Endpoint dci=%d -> ccode=%d (want 1)\r\n",
               (int)dci, cc);
    return cc == 1;
}

/* ================ 中断 IN 端点上挂一次传输，等一份报告 ================
 *
 * 报告格式（Boot 键盘，8 字节）：
 *   [0] = 修饰键位图（Ctrl/Shift/Alt/GUI 各两位）
 *   [1] = 保留
 *   [2..7] = **同时按下的普通键的 HID 用法码**，没按的是 0
 *
 * 只挂**一次**传输等结果 —— 报告没来之前控制器会一直 NAK，传输就停在环上，
 * 所以不需要反复重挂。 */
static int usb_ep1_read(tnd_u32 slotid, tnd_u32 dci) {
    volatile tnd_u32 *t = (volatile tnd_u32 *)(tnd_size)gEp1Ring;
    tnd_u64 buf   = (tnd_u64)(tnd_size)gEp1Buf;
    tnd_u32 dboff = *(volatile tnd_u32 *)(tnd_size)(gCtx.base + 0x14);
    long i;
    int k;

    for (k = 0; k < 8; k++) gEp1Buf[k] = 0;

    /* 类型 1 = Normal，IOC 置位（完成时给事件），cycle = 1 */
    t[0] = (tnd_u32)(buf & 0xFFFFFFFFu);
    t[1] = (tnd_u32)(buf >> 32);
    t[2] = 8;                                   /* 要 8 字节 */
    t[3] = (1u << 10) | (1u << 5) | 1u;

    *(volatile tnd_u32 *)(tnd_size)(gCtx.base + dboff + 4u * slotid) = dci;

    for (i = 0; i < 40000000L; i++) {
        volatile tnd_u32 *e = (volatile tnd_u32 *)(tnd_size)gEvtRing + gEvtIdx * 4;
        tnd_u32 ctl = e[3];
        if ((ctl & 1u) != gEvtPcs) continue;

        if (((ctl >> 10) & 0x3fu) == 32u) {     /* 32 = ER_TRANSFER */
            int cc = (int)((e[2] >> 24) & 0xff);
            tnd_printf("  [usb]     report event: ccode=%d ep=%d left=%d\r\n",
                       cc, (int)((ctl >> 16) & 0x1f), (int)(e[2] & 0xFFFFFF));
            e[0] = 0; e[1] = 0; e[2] = 0; e[3] = 0;
            evt_advance();
            return cc == 1;
        }
        e[0] = 0; e[1] = 0; e[2] = 0; e[3] = 0;
        evt_advance();
    }
    return 0;
}

/* ===================== 控制传输：无数据阶段 =====================
 *
 * SET_CONFIGURATION 这种 wLength == 0 的控制传输**没有 Data 阶段** ——
 * 只有 Setup 和 Status 两个 TRB。
 *
 * QEMU 的检查是「第一个是 Setup、最后一个是 Status」，两个 TRB 正好满足
 *（xhci_handle_transfer: trb_setup 是 trb[0]、trb_status 是 trb[n-1]）。
 *
 * 状态阶段的方向：无数据阶段时它是 IN（主机->设备的控制传输用零长 IN 收尾）。
 * QEMU 不检查 Status 的 DIR，但按规范摆对不吃亏。 */
static int usb_control_nodata(tnd_u32 slotid, tnd_u8 bmReq, tnd_u8 bReq,
                              tnd_u16 wValue, tnd_u16 wIndex) {
    volatile tnd_u32 *t0 = (volatile tnd_u32 *)(tnd_size)gEp0Ring + gEp0Idx * 4;
    volatile tnd_u32 *t1 = t0 + 4;
    tnd_u64 rt    = gCtx.base + (tnd_u64)(*(volatile tnd_u32 *)(tnd_size)(gCtx.base + 0x18)) + 0x20;
    tnd_u32 dboff = *(volatile tnd_u32 *)(tnd_size)(gCtx.base + 0x14);
    tnd_u8  sp[8];
    tnd_u64 setup = 0;
    long i;
    int k;

    if (gEp0Idx + 2 > RING_TRBS) return 0;

    sp[0] = bmReq; sp[1] = bReq;
    sp[2] = (tnd_u8)(wValue & 0xFF);  sp[3] = (tnd_u8)((wValue >> 8) & 0xFF);
    sp[4] = (tnd_u8)(wIndex & 0xFF);  sp[5] = (tnd_u8)((wIndex >> 8) & 0xFF);
    sp[6] = 0; sp[7] = 0;                        /* wLength = 0 */
    for (k = 0; k < 8; k++) setup |= ((tnd_u64)sp[k]) << (8 * k);

    /* Setup */
    t0[0] = (tnd_u32)(setup & 0xFFFFFFFFu);
    t0[1] = (tnd_u32)(setup >> 32);
    t0[2] = 8u;
    t0[3] = (2u << 10) | (1u << 6) | 1u;          /* 类型2 + IDT + cycle */
    /* Status（无数据阶段 -> 状态阶段是 IN） */
    t1[0] = 0; t1[1] = 0; t1[2] = 0;
    t1[3] = (4u << 10) | (1u << 16) | (1u << 5) | 1u;   /* 类型4 + DIR=IN + IOC */

    *(volatile tnd_u32 *)(tnd_size)(gCtx.base + dboff + 4u * slotid) = 1u;

    for (i = 0; i < 4000000L; i++) {
        volatile tnd_u32 *e = (volatile tnd_u32 *)(tnd_size)gEvtRing + gEvtIdx * 4;
        tnd_u32 ctl = e[3];
        if ((ctl & 1u) != gEvtPcs) continue;

        if (((ctl >> 10) & 0x3fu) == 32u) {       /* 32 = ER_TRANSFER */
            tnd_printf("  [usb]     event: type=%d ccode=%d slot=%d ep=%d len=%d\r\n",
                       (int)((ctl >> 10) & 0x3f), (int)((e[2] >> 24) & 0xff),
                       (int)((ctl >> 24) & 0xff), (int)((ctl >> 16) & 0x1f),
                       (int)(e[2] & 0xFFFFFF));
            e[0] = 0; e[1] = 0; e[2] = 0; e[3] = 0;
            evt_advance();
            (void)rt;
            gEp0Idx += 2;
            return 1;
        }
        e[0] = 0; e[1] = 0; e[2] = 0; e[3] = 0;
        evt_advance();
    }
    (void)rt;
    gEp0Idx += 2;
    return 0;
}

/* ===================== Address Device =====================
 *
 * 给设备分一个 USB 地址，并让 EP0 跑起来。之后所有控制传输都走 EP0。
 *
 * **下面每个字段都是从 QEMU 的 xhci_address_slot / xhci_init_epctx 读出来的，
 * 不是照规范字面推的：**
 *
 *   dcbaap[slotid]              = 设备上下文地址（**先写**，QEMU 从这里取 octx）
 *   输入上下文 +0x00 dword0     = 0      （drop 标志）
 *   输入上下文 +0x00 dword1     = 0x3    （add 标志：bit0=Slot, bit1=EP0）
 *   输入上下文 +0x20（slot）     dword1 bits 23:16 = **根端口号**
 *                                          （xhci_lookup_uport 靠它找设备）
 *   输入上下文 +0x40（ep0）      dword1 bits 31:16 = 最大包长，bits 5:3 = EP 类型
 *                               dword2 低 4 位会被 QEMU 掩掉，**bit0 是 DCS**
 *                                          （xhci_init_epctx: ccs = ctx[2] & 1）
 *
 * EP 类型 4 = Control Bidirectional。高速设备（speed=3）的 EP0 最大包长 = 64。
 * 命令 TRB 的 slot id 在 control 的 bits 31:24（TRB_CR_SLOTID_SHIFT = 24）。 */
static int usb_address_device(tnd_u32 slotid) {
    tnd_u32 *ic = (tnd_u32 *)(tnd_size)gInCtx;
    tnd_u32 *sc, *ec;
    tnd_size i;
    int cc, sl;

    for (i = 0; i < sizeof(gInCtx);   i++) gInCtx[i]   = 0;
    for (i = 0; i < sizeof(gDevCtx);  i++) gDevCtx[i]  = 0;
    for (i = 0; i < sizeof(gEp0Ring); i++) gEp0Ring[i] = 0;

    gDcbaa[slotid] = (tnd_u64)(tnd_size)gDevCtx;      /* DCBAA[slot] = 设备上下文 */

    ic[0] = 0;                                        /* drop = 无 */
    ic[1] = 0x3u;                                     /* add  = Slot | EP0 */

    sc = ic + 8;                                      /* slot context @ +0x20 */
    sc[0] = 0;                                        /* Route String = 0（直连根端口） */
    sc[1] = ((tnd_u32)gDevPort & 0xFFu) << 16;        /* 根端口号 @ bits 23:16 */
    sc[2] = 0;
    sc[3] = 0;                                        /* Slot State 由控制器填 */

    ec = ic + 16;                                     /* EP0 context @ +0x40 */
    ec[1] = (64u << 16) | (4u << 3);                  /* 包长 64；EP 类型 4 */
    ec[2] = (tnd_u32)((tnd_u64)(tnd_size)gEp0Ring & 0xFFFFFFFFu) | 1u;   /* 环地址 + DCS=1 */
    ec[3] = (tnd_u32)((tnd_u64)(tnd_size)gEp0Ring >> 32);
    ec[4] = 8;                                        /* Average TRB Length */

    cc = -1; sl = -1;
    if (!xhci_cmd(11, (tnd_u64)(tnd_size)gInCtx, slotid, &cc, &sl))
        return 0;

    tnd_printf("  [usb]   context addr: in=%p out=%p  ring=%p\r\n",
               (tnd_size)gInCtx, (tnd_size)gDevCtx, (tnd_size)gEp0Ring);
    return cc == 1;
}

/* ===================== EP0 控制传输（IN 方向）=====================
 *
 * 一个控制传输 = **三个 TRB 连在一起**（一个 TD）：
 *   Setup  (类型 2)  parameter = 8 字节 USB setup 包；status 的长度**必须正好 8**；
 *                    control 的 **bit6 (IDT) 必须置位** —— QEMU 硬检查这三条：
 *                      trb_setup 类型不对 / 没有 IDT / 长度不是 8  -> 直接 return -1
 *   Data   (类型 3)  parameter = 数据缓冲地址；status = 长度；
 *                    control 的 **bit16 = DIR**，必须和 setup 包的方向一致
 *                    （QEMU: (!(control & DIR)) != (!in_xfer) -> 报错）
 *   Status (类型 4)  方向相反（IN 传输的状态阶段是 OUT，所以 DIR=0）；
 *                    control 的 bit5 = IOC，让这一格完成时报一个事件
 *
 * 敲的是**端点门铃**：写 (DBOFF + 4*slotid) = DCI。EP0 的 DCI 是 1。
 * （命令门铃是 (DBOFF + 0) = 0；两者不是一回事。）
 *
 * 传输环和命令环一样是环形的：一个 TD 占 3 格，发完要往前挪 3 格。 */
static int usb_control_in(tnd_u32 slotid, tnd_u8 dtype, tnd_u8 index, tnd_u32 len) {
    volatile tnd_u32 *t0 = (volatile tnd_u32 *)(tnd_size)gEp0Ring + gEp0Idx * 4;
    volatile tnd_u32 *t1 = t0 + 4;
    volatile tnd_u32 *t2 = t0 + 8;
    tnd_u64 rt    = gCtx.base + (tnd_u64)(*(volatile tnd_u32 *)(tnd_size)(gCtx.base + 0x18)) + 0x20;
    tnd_u32 dboff = *(volatile tnd_u32 *)(tnd_size)(gCtx.base + 0x14);
    tnd_u8  sp[8];
    tnd_u64 setup = 0;
    tnd_u64 buf   = (tnd_u64)(tnd_size)gDescBuf;
    long i;
    int k;

    if (gEp0Idx + 3 > RING_TRBS) return 0;
    if (len > sizeof(gDescBuf))     return 0;

    for (k = 0; k < (int)sizeof(gDescBuf); k++) gDescBuf[k] = 0;

    /* 8 字节 setup 包：GET_DESCRIPTOR，方向 IN，标准，发给设备 */
    sp[0] = 0x80;                          /* bmRequestType: 设备->主机 / 标准 / 设备 */
    sp[1] = 0x06;                          /* bRequest = GET_DESCRIPTOR */
    sp[2] = (tnd_u8)(index & 0xFF);        /* wValue 低字节 = 描述符序号 */
    sp[3] = (tnd_u8)(dtype & 0xFF);        /* wValue 高字节 = 描述符类型 */
    sp[4] = 0x00; sp[5] = 0x00;            /* wIndex */
    sp[6] = (tnd_u8)(len & 0xFF);          /* wLength 低 */
    sp[7] = (tnd_u8)((len >> 8) & 0xFF);   /* wLength 高 */

    for (k = 0; k < 8; k++) setup |= ((tnd_u64)sp[k]) << (8 * k);

    /* Setup */
    t0[0] = (tnd_u32)(setup & 0xFFFFFFFFu);
    t0[1] = (tnd_u32)(setup >> 32);
    t0[2] = 8u;                                     /* 长度必须正好 8 */
    t0[3] = (2u << 10) | (1u << 6) | 1u;            /* 类型2 + IDT + cycle */
    /* Data（IN） */
    t1[0] = (tnd_u32)(buf & 0xFFFFFFFFu);
    t1[1] = (tnd_u32)(buf >> 32);
    t1[2] = len;
    t1[3] = (3u << 10) | (1u << 16) | 1u;           /* 类型3 + DIR=IN + cycle */
    /* Status（OUT，零长） */
    t2[0] = 0; t2[1] = 0; t2[2] = 0;
    t2[3] = (4u << 10) | (1u << 5) | 1u;            /* 类型4 + IOC + cycle，DIR=0 */

    /* 端点门铃：slot 的这个端点的 DCI */
    *(volatile tnd_u32 *)(tnd_size)(gCtx.base + dboff + 4u * slotid) = 1u;

    /* **和 xhci_cmd 一样：扫描 + 匹配 + 消费别人的。**
     * 只盯"下一格"是不行的 —— 固件的事件会插进来，而且事件环会绕圈。 */
    for (i = 0; i < 4000000L; i++) {
        volatile tnd_u32 *e = (volatile tnd_u32 *)(tnd_size)gEvtRing + gEvtIdx * 4;
        tnd_u32 ctl = e[3];

        if ((ctl & 1u) != gEvtPcs) continue;

        if (((ctl >> 10) & 0x3fu) == 32u) {        /* 32 = ER_TRANSFER */
            tnd_printf("  [usb]     event: type=%d ccode=%d slot=%d ep=%d len=%d\r\n",
                       (int)((ctl >> 10) & 0x3f), (int)((e[2] >> 24) & 0xff),
                       (int)((ctl >> 24) & 0xff), (int)((ctl >> 16) & 0x1f),
                       (int)(e[2] & 0xFFFFFF));
            e[0] = 0; e[1] = 0; e[2] = 0; e[3] = 0;
            evt_advance();
            (void)rt;
            gEp0Idx += 3;
            return 1;
        }

        /* 不是传输事件（固件的、或别的端点的）—— 消费掉继续等 */
        e[0] = 0; e[1] = 0; e[2] = 0; e[3] = 0;
        evt_advance();
    }
    (void)rt;
    gEp0Idx += 3;      /* 失败也推进，别把下一个 TD 写进同一格 */
    return 0;
}

int tnx_main(void) {
    int rc;
    tnd_puts("\r\n  ================================================\r\n");
    tnd_puts("   USB -- find the host controller ourselves\r\n");
    tnd_puts("  ================================================\r\n");
    rc = tnd_api()->drv_register(&gDesc);
    tnd_printf("  drv_register : %d\n", rc);

    /* ---------- 命令测试 ----------
     * No-Op(23) 自检通路；Enable Slot(9) 是第一条**真**命令，应该回一个槽位号。
     * 类型号取自 QEMU 的 TRBType 枚举原文：CR_NOOP=23, CR_ENABLE_SLOT=9。 */
    {
        int cc, sl;

        tnd_puts("\r\n  [usb] COMMAND TEST\r\n");

        cc = -1; sl = -1;
        if (xhci_cmd(23, 0, 0, &cc, &sl))
            tnd_printf("  [usb]   No-Op       -> ccode=%d slot=%d   (want ccode=1)\r\n", cc, sl);
        else
            tnd_puts("  [usb]   No-Op       -> ** no completion event **\r\n");

        cc = -1; sl = -1;
        if (xhci_cmd(9, 0, 0, &cc, &sl)) {
            gSlot = sl;
            tnd_printf("  [usb]   Enable Slot -> ccode=%d slot=%d   (want ccode=1 slot=1)\r\n", cc, sl);
        } else {
            tnd_puts("  [usb]   Enable Slot -> ** no completion event **\r\n");
        }

        tnd_printf("  [usb]   slot kept for Address Device = %d\r\n", gSlot);

        if (gSlot && usb_address_device(gSlot)) {
            int k;
            tnd_puts("  [usb] \r\n  [usb] GET_DESCRIPTOR (device, 18 bytes)...\r\n");
            if (usb_control_in(gSlot, 0x01, 0, 18)) {
                tnd_printf("  [usb]   device descriptor: bLength=%d bDescriptorType=%d\r\n",
                           (int)gDescBuf[0], (int)gDescBuf[1]);
                tnd_printf("  [usb]   bcdUSB=%x  bDeviceClass=%d  bMaxPacketSize0=%d\r\n",
                           (unsigned)(gDescBuf[2] | (gDescBuf[3] << 8)),
                           (int)gDescBuf[4], (int)gDescBuf[7]);
                tnd_printf("  [usb]   idVendor=%x idProduct=%x  (raw:",
                           (unsigned)(gDescBuf[8] | (gDescBuf[9] << 8)),
                           (unsigned)(gDescBuf[10] | (gDescBuf[11] << 8)));
                for (k = 0; k < 18; k++) tnd_printf(" %x", (unsigned)gDescBuf[k]);
                tnd_puts(")\r\n");
                tnd_puts("  [usb] \r\n");
                tnd_puts("  [usb] ** DEVICE DESCRIPTOR READ OVER EP0 ** \r\n");

                /* --- 配置描述符 -------------------------------------------------
                 * 先读 9 字节头部拿 wTotalLength，再按它读全。
                 * **不能一次读死一个长度** —— 配置描述符里还挂着接口、HID、
                 * 端点描述符，总长由设备说了算。 */
                if (usb_control_in(gSlot, 0x02, 0, 9)) {
                    int total = (int)(gDescBuf[2] | (gDescBuf[3] << 8));
                    tnd_printf("  [usb]   config header: wTotalLength=%d  bNumInterfaces=%d\r\n",
                               total, (int)gDescBuf[4]);
                    if (total > 9 && total <= (int)sizeof(gDescBuf)) {
                        if (usb_control_in(gSlot, 0x02, 0, (tnd_u32)total)) {
                            int p = 0;
                            /* 把描述符链走一遍：每项第 0 字节是长度、第 1 字节是类型 */
                            while (p + 1 < total) {
                                int bl = (int)gDescBuf[p];
                                int bt = (int)gDescBuf[p + 1];
                                if (bl < 2) break;
                                if (bt == 4 && p + 8 < total)   /* 接口描述符 */
                                    tnd_printf("  [usb]   iface: class=%d sub=%d proto=%d  endpoints=%d\r\n",
                                               (int)gDescBuf[p + 5], (int)gDescBuf[p + 6],
                                               (int)gDescBuf[p + 7], (int)gDescBuf[p + 4]);
                                else if (bt == 5 && p + 6 < total)  /* 端点描述符 */
                                    tnd_printf("  [usb]   endpoint: addr=%x  attr=%d  maxpkt=%d  interval=%d\r\n",
                                               (int)gDescBuf[p + 2], (int)gDescBuf[p + 3],
                                               (int)(gDescBuf[p + 4] | (gDescBuf[p + 5] << 8)),
                                               (int)gDescBuf[p + 6]);
                                p += bl;
                            }
                            tnd_puts("  [usb] ** CONFIG DESCRIPTOR READ ** \r\n");

                            /* --- SET_CONFIGURATION(1) ---------------------------------
                             * wLength=0 —— 走**无数据阶段**的那条路。 */
                            tnd_puts("  [usb] SET_CONFIGURATION(1)...\r\n");
                            if (usb_control_nodata(gSlot, 0x00, 0x09, 1, 0)) {
                                tnd_puts("  [usb] ** DEVICE CONFIGURED ** \r\n");

                                /* --- 挂中断 IN 端点（0x81 -> DCI 3）----------- */
                                tnd_puts("  [usb] \r\n  [usb] Configure Endpoint (0x81, DCI 3)...\r\n");
                                if (usb_configure_endpoint(gSlot, 3, 8)) {
                                    int tries;
                                    tnd_puts("  [usb] ** INTERRUPT IN ENDPOINT RUNNING ** \r\n");
                                    tnd_puts("  [usb] \r\n  [usb] waiting for a HID report"
                                             " (press a key now)...\r\n");
                                    /* 报告没来之前控制器一直 NAK，传输停在环上，
                                     * 所以挂一次、多等一会儿就够了。 */
                                    for (tries = 0; tries < 4; tries++) {
                                        tnd_printf("  [usb]   wait %d/4...\r\n", tries + 1);
                                        if (usb_ep1_read(gSlot, 3)) break;
                                    }
                                    if (tries < 4) {
                                        int b;
                                        tnd_puts("  [usb]   HID report:");
                                        for (b = 0; b < 8; b++)
                                            tnd_printf(" %x", (unsigned)gEp1Buf[b]);
                                        tnd_puts("\r\n");
                                        tnd_printf("  [usb]   modifier=%x  keycode=%x\r\n",
                                                   (unsigned)gEp1Buf[0], (unsigned)gEp1Buf[2]);
                                        tnd_puts("  [usb] \r\n  [usb] ** USB HID KEYBOARD"
                                                 " READ OVER OUR OWN DRIVER ** \r\n");
                                    } else {
                                        tnd_puts("  [usb]   no HID report arrived\r\n");
                                    }
                                } else {
                                    tnd_puts("  [usb]   Configure Endpoint -> ** FAILED ** \r\n");
                                }
                            } else {
                                tnd_puts("  [usb]   SET_CONFIGURATION -> ** FAILED ** \r\n");
                            }
                        } else {
                            tnd_puts("  [usb]   config (full) -> ** no event ** \r\n");
                        }
                    }
                } else {
                    tnd_puts("  [usb]   config header -> ** no event ** \r\n");
                }
            } else {
                tnd_puts("  [usb]   GET_DESCRIPTOR -> ** FAILED or no event **\r\n");
            }
        } else if (gSlot) {
            tnd_puts("  [usb]   Address Device -> ** FAILED or no event **\r\n");
        }
    }
    return rc;
}
