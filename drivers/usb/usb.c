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

    tnd_puts("  [usb] device enumeration (rings, slots, TRBs) is the next step.\n");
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
