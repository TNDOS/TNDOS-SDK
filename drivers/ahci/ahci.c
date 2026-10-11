/* ============================================================================
 * TNDDOS 驱动：AHCI（SATA）
 *
 * 这一版**只做到「看得见盘」**：读控制器能力、列出实现了的端口、
 * 从每个端口的签名判断挂的是什么（SATA 硬盘 / ATAPI 光驱 / 没有）。
 *
 * **还不读盘** —— 那要做命令列表、命令表、DMA 和中断。一步一步来：
 * 先证明我们真的在跟控制器对话，再谈搬数据。
 *
 * 寄存器基址是 **BAR5**（ABAR），不是 BAR0 —— 这就是 TND_DEVICE 得带
 * 六个 BAR 的原因。
 * ==========================================================================*/
#include "tndrt.h"

/* ---------------------------------------------------------- AHCI 寄存器
 * 全在 ABAR 里，按规范布局。常量写名字，好对照手册。 */
#define AHCI_CAP   0x00   /* 能力：bit0-4 端口数-1，bit31 是否支持 64 位 */
#define AHCI_GHC   0x04   /* 全局控制 */
#define AHCI_PI    0x0C   /* 端口实现位图 —— 32 位，一位一个端口 */
#define AHCI_VS    0x10   /* 版本 */
#define AHCI_PORT  0x100  /* 端口寄存器从这里开始，每个 0x80 */
#define AHCI_PORT_SZ 0x80

#define P_SIG      0x24   /* 签名：认设备种类就靠它 */
#define P_SSTS     0x28   /* 状态：bit0-3 设备在位，bit4-7 供电 */

static tnd_u32 mmio_read(tnd_u64 base, tnd_u32 off) {
    return *(volatile tnd_u32 *)(tnd_size)(base + off);
}

static int probe(const TND_DEVICE *dev) {
    /* 类型是内核按 PCI class 定的 —— 驱动不该自己去猜类代码。
     * 只认存储类；是不是 AHCI 要在 attach 里读 CAP/VS 才知道。 */
    return dev->Type == TND_DRV_BLOCK;
}

typedef struct {
    tnd_u64 abar;
    tnd_u32 cap, pi, vs;
    int     ports;
    int     found;
} AHCI_CTX;

static AHCI_CTX gCtx;

static const char *sig_name(tnd_u32 sig) {
    switch (sig) {
    case 0x00000101: return "ATA disk";
    case 0xEB140101: return "ATAPI (cdrom)";
    case 0xC33C0101: return "enclosure";
    case 0x96690101: return "port multiplier";
    default:         return "(unknown)";
    }
}

static void *attach(const TND_DEVICE *dev) {
    tnd_u32 pi;

    gCtx.abar = dev->Bar[5] & ~(tnd_u64)0x1F;   /* ABAR 低 5 位是标志，不是地址 */
    if (!gCtx.abar) {
        tnd_puts("  [ahci] BAR5 is zero -- not an AHCI controller?\n");
        return 0;
    }

    gCtx.cap = mmio_read(gCtx.abar, AHCI_CAP);
    gCtx.pi  = mmio_read(gCtx.abar, AHCI_PI);
    gCtx.vs  = mmio_read(gCtx.abar, AHCI_VS);
    gCtx.ports = (int)(gCtx.cap & 0x1F) + 1;

    tnd_printf("  [ahci] ABAR = %p\n", (tnd_size)gCtx.abar);
    tnd_printf("  [ahci] version %x.%x  ports %d  pi %x\n",
               (unsigned)((gCtx.vs >> 16) & 0xFFFF), (unsigned)(gCtx.vs & 0xFFFF),
               gCtx.ports, (unsigned)gCtx.pi);

    pi = gCtx.pi;
    for (int p = 0; p < gCtx.ports && p < 32; p++) {
        tnd_u64 pr = gCtx.abar + AHCI_PORT + (tnd_u64)p * AHCI_PORT_SZ;
        tnd_u32 ssts, sig;

        if (!(pi & (1u << p))) continue;         /* 控制器没实现这个端口 */

        ssts = mmio_read(pr, P_SSTS);
        sig  = mmio_read(pr, P_SIG);

        /* bit0-3 = 设备在位（3 表示已就绪，1 表示有设备但还没通） */
        tnd_printf("  [ahci] port %d: ssts=%x  sig=%x  %s\n",
                   p, (unsigned)ssts, (unsigned)sig, sig_name(sig));
        if ((ssts & 0x0F) == 0x03) gCtx.found++;
    }

    tnd_printf("  [ahci] %d device(s) present\n", gCtx.found);
    tnd_puts("  [ahci] reading sectors needs command lists and DMA -- next step.\n");
    return &gCtx;
}

static void detach(void *ctx) { (void)ctx; }

static const TND_DRIVER_DESC gDesc = {
    sizeof(TND_DRIVER_DESC),
    TND_DRV_BLOCK,
    "AHCI",
    probe, attach, detach
};

int tnx_main(void) {
    int rc;
    tnd_puts("\r\n  ================================================\r\n");
    tnd_puts("   AHCI -- talk to the SATA controller directly\r\n");
    tnd_puts("  ================================================\r\n");
    rc = tnd_api()->drv_register(&gDesc);
    tnd_printf("  drv_register : %d\n", rc);
    return rc;
}
