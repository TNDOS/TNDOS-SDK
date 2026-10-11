/* ============================================================================
 * TNDDOS 驱动：通用显卡（第一版：找得到、说得清，还不设模式）
 *
 * 现在显示是借固件 GOP 的帧缓冲。这个驱动要做的第一件事是
 * **自己从 PCI 找到显卡** —— 不靠固件的句柄。
 *
 * **这一版不设模式。** 设模式要摸 QEMU stdvga 的 Bochs VBE Dispi 接口
 * （BAR2 的 MMIO），那是下一步。先把「自己找到显卡」做扎实：
 * 找不到设备，后面设什么模式都是空的。
 * ==========================================================================*/
#include "tndrt.h"

/* 只关心显卡。类代码 0x03xxxx 是显示控制器。 */
static int probe(const TND_DEVICE *dev) {
    return dev->Type == TND_DRV_DISPLAY;
}

/* ---------------------------------------------------- Bochs VBE Dispi 接口
 *
 * QEMU 的 stdvga（1234:1111）把模式设置寄存器映射在 **BAR2 + 0x500**。
 * 每个寄存器 16 位，写各寄存器就是往对应偏移写 u16。
 *
 * 读 ID 是很硬的指纹：0xB0C0/0xB0C1 = VBE 2.0，0xB0C2/0xB0C3 = VBE 3.0。 */
#define DISPI_ID      0x500
#define DISPI_XRES    0x502
#define DISPI_YRES    0x504
#define DISPI_BPP     0x506
#define DISPI_ENABLE  0x508
#define DISPI_BANK    0x50A

#define VBE_DISPI_DISABLED 0x00
#define VBE_DISPI_ENABLED  0x01
#define VBE_DISPI_LFB      0x40

static tnd_u16 dispi_rd(tnd_u64 bar2, tnd_u32 off) {
    return *(volatile tnd_u16 *)(tnd_size)(bar2 + off);
}
/* 写寄存器这一步先留着不调用 —— 设模式要等控制台归我们（见下面）。
 * 但**不能删**：它是下一步的全部内容。标 unused 免得 warning 把构建挡掉。 */
static void __attribute__((unused)) dispi_wr(tnd_u64 bar2, tnd_u32 off, tnd_u16 v) {
    *(volatile tnd_u16 *)(tnd_size)(bar2 + off) = v;
}

typedef struct {
    tnd_u32 vendor, device, class;
    tnd_u64 bar0, bar2;
    tnd_u16 dispiId, xres, yres, bpp, enable;
} VGA_CTX;

static VGA_CTX gCtx;

/* PCI 配置空间读的是**内核**的 ECAM 路径 —— 驱动这边拿不到。
 * 所以 attach 只用设备描述里已经有的东西：Vendor/Device/Class/Base。
 * 需要更多字段的时候再往 API 上加。 */
static void *attach(const TND_DEVICE *dev) {
    gCtx.vendor = dev->Vendor;
    gCtx.device = dev->Device;
    gCtx.class  = dev->Class;
    gCtx.bar0   = dev->Base;
    gCtx.bar2   = 0;                 /* 多 BAR 还没往 API 上放，先留空 */

    tnd_printf("  [vga] vendor %x  device %x  class %x\n",
               (unsigned)gCtx.vendor, (unsigned)gCtx.device, (unsigned)gCtx.class);
    tnd_printf("  [vga] BAR0 = %p  (linear framebuffer)\n", (tnd_size)gCtx.bar0);

    /* 类代码的低字节是 prog-if —— 对显示控制器来说它区分 VGA 兼容与否 */
    if ((gCtx.class & 0xFF) == 0x00)
        tnd_puts("  [vga] VGA-compatible controller\n");
    else
        tnd_printf("  [vga] prog-if 0x%x (not plain VGA)\n", (unsigned)(gCtx.class & 0xFF));

    /* --- 把六个 BAR 都报出来。
     * 显卡的有趣寄存器不一定在 BAR0：帧缓冲是 BAR0，模式设置是 BAR2。 --- */
    for (int b = 0; b < 6; b++) {
        if (!dev->Bar[b]) continue;
        tnd_printf("  [vga] BAR%d = %p\n", b, (tnd_size)dev->Bar[b]);
    }

    gCtx.bar2 = dev->Bar[2];
    if (!gCtx.bar2) {
        tnd_puts("  [vga] no BAR2 -- cannot reach the mode registers\n");
        return &gCtx;
    }

    /* --- 读模式寄存器。**这一步不改变任何东西。** ---
     *
     * **为什么先不设模式**：控制台现在还在用固件的 GOP 画屏，而 GOP 的
     * 帧缓冲和这里的 BAR0 是同一块。改了模式，正在打印的这块屏幕就花了 ——
     * 那是「我们要往上写字的屏幕」。所以要设模式，得**先让显示控制台归我们**，
     * 否则改完就没地方看结果了。这个顺序不能颠倒。 */
    gCtx.dispiId = dispi_rd(gCtx.bar2, DISPI_ID);
    gCtx.xres    = dispi_rd(gCtx.bar2, DISPI_XRES);
    gCtx.yres    = dispi_rd(gCtx.bar2, DISPI_YRES);
    gCtx.bpp     = dispi_rd(gCtx.bar2, DISPI_BPP);
    gCtx.enable  = dispi_rd(gCtx.bar2, DISPI_ENABLE);

    tnd_printf("  [vga] Dispi id=%x  enable=%x\n",
               (unsigned)gCtx.dispiId, (unsigned)gCtx.enable);
    tnd_printf("  [vga] current mode: %d x %d x %d\n",
               (int)gCtx.xres, (int)gCtx.yres, (int)gCtx.bpp);

    if ((gCtx.dispiId & 0xFFF0) == 0xB0C0)
        tnd_puts("  [vga] ** Bochs VBE interface -- we can reach the mode registers **\n");
    else
        tnd_printf("  [vga] Dispi id %x is not a Bochs VBE id\n", (unsigned)gCtx.dispiId);

    tnd_puts("  [vga] setting a mode has to wait until the console is ours:\n");
    tnd_puts("        the GOP console draws through the same framebuffer.\n");
    return &gCtx;
}

static void detach(void *ctx) { (void)ctx; }

static const TND_DRIVER_DESC gDesc = {
    sizeof(TND_DRIVER_DESC),
    TND_DRV_DISPLAY,
    "VGA",
    probe, attach, detach
};

int tnx_main(void) {
    int rc;
    tnd_puts("\r\n  ================================================\r\n");
    tnd_puts("   VGA -- find the display adapter ourselves\r\n");
    tnd_puts("  ================================================\r\n");
    rc = tnd_api()->drv_register(&gDesc);
    tnd_printf("  drv_register : %d\n", rc);
    return rc;
}
