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

/* 认串行总线类下面的 **USB 子类（0x0C03）**。
 *
 * **只看大类 0x0C 是不够的** —— SMBus 也是 0x0C（0x0C05），
 * 只看大类会把主板的 SMBus 控制器一起认领，然后对着它的 BAR0
 * 读 xHCI 寄存器，读到一堆 0。第一次就是这么错的。 */
static int probe(const TND_DEVICE *dev) {
    return dev->Type == TND_DRV_BUS && (dev->Class >> 8) == 0x0C03;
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
            if (ccs) connected++;
            tnd_printf("  [usb] port %d: PORTSC=%x  %s%s  speed=%d\n",
                       i + 1, (unsigned)sc,
                       ccs ? "connected" : "empty",
                       ped ? " enabled" : "", spd);
        }
        tnd_printf("  [usb] %d port(s) with a device\n", connected);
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
        tnd_u64 dcbaap = rd64(gCtx.base, (tnd_u32)gCtx.caplen + 0x18);
        tnd_u32 hcsp1  = rd(gCtx.base, 0x04);                                 /* 能力区，对的 */
        tnd_u32 cfg    = rd(gCtx.base, (tnd_u32)gCtx.caplen + 0x20);
        int maxSlots   = (int)(hcsp1 & 0xFF);
        int maxEn      = (int)(cfg & 0xFF);
        int found      = 0;

        tnd_printf("  [usb] DCBAAP = %p   MaxSlots=%d  MaxSlotsEn=%d\n",
                   (tnd_size)dcbaap, maxSlots, maxEn);

        /* 顺便看一眼控制器在不在跑 —— RS 位（USBCMD bit0）。
         * 如果没在跑，下面的设备上下文就不该信。 */
        {
            tnd_u32 usbcmd = rd(gCtx.base, (tnd_u32)gCtx.caplen + 0x00);
            tnd_u32 usbsts = rd(gCtx.base, (tnd_u32)gCtx.caplen + 0x04);
            tnd_u64 crcr   = rd64(gCtx.base, (tnd_u32)gCtx.caplen + 0x10);
            /* ERSTBA 是 64 位，在 op+0x30（不是 0x2C —— 0x2C 是它的低半，
             * 直接按 u64 读会跨到 ERDP 上去） */
            tnd_u64 erstba = rd64(gCtx.base, (tnd_u32)gCtx.caplen + 0x30);
            tnd_u32 erstsz = rd(gCtx.base, (tnd_u32)gCtx.caplen + 0x28);
            tnd_printf("  [usb] USBCMD=%x (RS=%d)  USBSTS=%x (HCH=%d)\n",
                       (unsigned)usbcmd, usbcmd & 1,
                       (unsigned)usbsts, usbsts & 1);
            tnd_printf("  [usb] CRCR=%p  ERSTSZ=%d  ERSTBA=%p\n",
                       (tnd_size)crcr, (int)erstsz, (tnd_size)erstba);
        }

        if (dcbaap && dcbaap != ~(tnd_u64)0) {
            for (int s = 1; s <= maxSlots && s <= 32; s++) {
                /* 数组每项占 64 字节（xHCI 要求 64 字节对齐），只用前 8 字节 */
                tnd_u64 dc = 0;
                tnd_u32 dw1, dw3, speed, port, state;

                for (int b = 0; b < 8; b++)
                    dc |= (tnd_u64)((volatile tnd_u8 *)(tnd_size)(dcbaap + (tnd_u64)s * 64))[b] << (8 * b);
                if (!dc) continue;

                /* Slot Context 就在设备上下文开头 */
                dw1   = *(volatile tnd_u32 *)(tnd_size)(dc + 4);
                dw3   = *(volatile tnd_u32 *)(tnd_size)(dc + 12);
                speed = (dw3 >> 20) & 0xF;
                port  = (dw1 >> 16) & 0xFF;
                state = (dw3 >> 27) & 0x1F;

                tnd_printf("  [usb] slot %d: dc=%p  port=%d  speed=%d  state=%d%s\n",
                           s, (tnd_size)dc, (int)port, (int)speed, (int)state,
                           state == 3 ? "  (configured)" : "");
                found++;
            }
        }
        /* 用**正确偏移**读出来的三个寄存器，一致地说明同一件事：
         *   MaxSlotsEn(op+0x20) = 0   没有使能的槽位
         *   CRCR      (op+0x10) = 0   命令环没了
         *   ERSTSZ    (op+0x28) = 0   事件环段表没了
         * 固件的 xHCI 驱动**彻底拆掉了它的软件状态**。
         * 端口还保持 PED 是硬件行为，不代表固件还占着。
         * -> 命令环、事件环、设备上下文、槽位，全都要我们自己建。 */
        tnd_printf("  [usb] %d slot(s) already set up by the firmware\n", found);
    }

    tnd_puts("  [usb] reading descriptors over the existing endpoint rings is next.\n");
    return &gCtx;
}

static void detach(void *ctx) { (void)ctx; }

static const TND_DRIVER_DESC gDesc = {
    sizeof(TND_DRIVER_DESC),
    TND_DRV_BUS,
    "USB",
    probe, attach, detach
};

int tnx_main(void) {
    int rc;
    tnd_puts("\r\n  ================================================\r\n");
    tnd_puts("   USB -- find the host controller ourselves\r\n");
    tnd_puts("  ================================================\r\n");
    rc = tnd_api()->drv_register(&gDesc);
    tnd_printf("  drv_register : %d\n", rc);
    return rc;
}
