/* ============================================================================
 * drvtest -- 驱动 SDK 的第一个活体自检
 *
 * 它什么硬件都不碰，只做一件事：**调 drv_register 登记一个空驱动**。
 * 要验证的是整条链：
 *
 *     TNX 链到驱动窗口(0x2000000) -> 内核加载它 -> 它登记 -> 内核收下
 *
 * **这个文件要用 -Base 0x2000000 构建。**
 * 用程序基址构建的话，内核会**拒绝**它 —— 那也是一种验证：
 * 程序窗口里的东西返回之后会被下一个程序清零，登记它等于留一个悬空指针。
 * ==========================================================================*/
#include "tndrt.h"

/* 什么设备都不认领 —— 这一版只验接口，不验硬件。 */
static int probe(const TND_DEVICE *dev)  { (void)dev; return 0; }
static void *attach(const TND_DEVICE *dev) { (void)dev; return 0; }
static void detach(void *ctx)            { (void)ctx; }

static const TND_DRIVER_DESC gDesc = {
    sizeof(TND_DRIVER_DESC),
    TND_DRV_BUS,          /* 先占个类型位 —— 它对设备没有主张 */
    "DRVTEST",
    probe, attach, detach
};

int tnx_main(void) {
    const TND_API_TABLE *api = tnd_api();
    tnd_u64 here = (tnd_u64)(tnd_size)&gDesc;
    int r;

    tnd_puts("\r\n");
    tnd_puts("  ================================================\r\n");
    tnd_puts("   DRVTEST -- driver SDK self-test\r\n");
    tnd_puts("  ================================================\r\n");
    tnd_printf("  descriptor at  : %p\n", here);
    tnd_printf("  driver window  : 0x2000000 .. 0x2800000\n");
    tnd_printf("  API version    : 0x%x\n", (unsigned)api->Version);
    tnd_printf("  API table size : %d bytes   DRIVER_DESC: %d bytes\n",
               (int)api->StructSize, (int)sizeof(TND_DRIVER_DESC));

    if (here < 0x2000000ULL || here >= 0x2800000ULL) {
        tnd_puts("  NOTE: built for the PROGRAM window.\r\n");
        tnd_puts("        the kernel MUST reject this registration.\r\n");
    }

    r = api->drv_register(&gDesc);
    tnd_printf("  drv_register   : %d\n", r);
    tnd_puts(r == 0 ? "  -> registered. check 'drivers' in the shell.\r\n"
                    : "  -> rejected (reason is in the serial log).\r\n");
    return r;
}
