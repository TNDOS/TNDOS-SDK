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
static void dispi_wr(tnd_u64 bar2, tnd_u32 off, tnd_u16 v) {
    *(volatile tnd_u16 *)(tnd_size)(bar2 + off) = v;
}

/* ---------------------------------------------------------------- 设模式
 *
 * **顺序不能反。** XRES / YRES / BPP 三个先就位，**最后**写 ENABLE ——
 * 写下去的那一刻模式才生效。反过来的话会有一瞬间是「新的分辨率 + 旧的
 * 使能位」，控制器自己的状态就不一致了。
 *
 * ENABLE 的两个位：
 *   VBE_DISPI_ENABLED(0x01)  开
 *   VBE_DISPI_LFB(0x40)      用**线性帧缓冲**（而不是银行切换）
 * 不设 LFB 就得自己算银行号，那是给 16 位 DOS 时代用完的腔调。 */
static void vga_set_mode(tnd_u64 bar2, tnd_u16 x, tnd_u16 y, tnd_u16 bpp) {
    dispi_wr(bar2, DISPI_ENABLE, VBE_DISPI_DISABLED);
    dispi_wr(bar2, DISPI_XRES,   x);
    dispi_wr(bar2, DISPI_YRES,   y);
    dispi_wr(bar2, DISPI_BPP,    bpp);
    dispi_wr(bar2, DISPI_ENABLE, VBE_DISPI_ENABLED | VBE_DISPI_LFB);
}

/* -------------------------------------------------- 自己往帧缓冲里画
 *
 * 8 条竖彩条。**在不经过固件、不经过控制台的情况下写出的第一批像素** ——
 * 画面本身就是证据。
 *
 * 32bpp 的像素布局是 XRGB（小端）：低字节 B、然后 G、R、最高字节不用。
 * 所以 0x00RRGGBB 写进 u32 就是对的。 */
static void paint_bars(tnd_u64 fb, tnd_u32 w, tnd_u32 h) {
    static const tnd_u32 col[8] = {
        0x00FFFFFFu, 0x00FFFF00u, 0x0000FFFFu, 0x0000FF00u,
        0x00FF00FFu, 0x00FF0000u, 0x000000FFu, 0x00202020u
    };
    volatile tnd_u32 *p = (volatile tnd_u32 *)(tnd_size)fb;
    tnd_u32 x, y;

    if (!fb || !w || !h) return;
    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++)
            p[(tnd_size)y * w + x] = col[(x * 8u) / w];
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

    /* ----------------------------------------------------------------
     * **设模式。**
     *
     * 上一版到这里就停了，理由是「控制台还在用固件的 GOP 画屏，改了模式
     * 这块屏幕就花了」。这个理由是对的 —— 但现在有个新前提：
     * **绑定时内核已经把这个设备从固件的驱动手里摘掉了**（tnd_pci_own），
     * 而且内核的帧缓冲控制台只在启动时读一次 FrameBufferBase，
     * 之后直接往内存里写像素。所以摘掉 GOP 驱动不会让控制台崩。
     *
     * 花掉是必然的：控制台还按 1280x800 的参数画，而硬件已经是新分辨率。
     * **这正是「显示控制台还没归我们」这件事的可见后果** ——
     * 把控制台参数也接过来是下一步（C2）。
     *
     * 所以：先在屏幕上把话说清楚，再动手。 */
    tnd_puts("  [vga] ------------------------------------------------\n");
    tnd_puts("  [vga] setting 1024x768x32 and painting color bars\n");
    tnd_puts("  [vga] the console above will be garbled -- expected\n");
    tnd_puts("  [vga] ------------------------------------------------\n");

    vga_set_mode(gCtx.bar2, 1024, 768, 32);

    /* 读回来确认硬件真的换了 —— 这几个数字之后没法打在屏幕上（屏已经花了），
     * 但它们决定了**截图的分辨率**，那才是证据。 */
    gCtx.xres = dispi_rd(gCtx.bar2, DISPI_XRES);
    gCtx.yres = dispi_rd(gCtx.bar2, DISPI_YRES);
    gCtx.bpp  = dispi_rd(gCtx.bar2, DISPI_BPP);
    gCtx.enable = dispi_rd(gCtx.bar2, DISPI_ENABLE);

    paint_bars(gCtx.bar0, (tnd_u32)gCtx.xres, (tnd_u32)gCtx.yres);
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
