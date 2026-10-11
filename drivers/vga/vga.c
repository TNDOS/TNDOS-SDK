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

typedef struct {
    tnd_u32 vendor, device, class;
    tnd_u64 bar0, bar2;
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

    tnd_puts("  [vga] mode setting not implemented yet -- this release only\n");
    tnd_puts("        proves we can find the card ourselves.\n");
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
