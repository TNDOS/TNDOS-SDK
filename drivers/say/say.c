/* ============================================================================
 * SAY —— 最小的 TNX 驱动：只打印，不碰硬件
 *
 * 它存在的唯一目的：**让"驱动到底有没有加载、加载成了什么样"一眼可见**。
 *
 * 一个驱动要能跑起来，下面这些必须同时成立：
 *   1  TNX 加载器读到了映像、校验通过、复制到窗口
 *   2  窗口基址正确（每个驱动一个槽，同槽会被拒绝）
 *   3  入口被调用，C 运行时准备好（tndrt 里的 tnd_puts 能用）
 *   4  API 表指针有效（tnd_api() 拿得到，版本号对得上）
 *   5  drv_register 接受描述符（类型、名字、回调）
 *
 * 任何一环坏了，这个驱动就打印不出东西 —— 而打印出来的内容
 * 又能告诉你是哪一环坏了。比看日志猜要直接得多。
 * ==========================================================================*/
#include "tndrt.h"

/* 每个驱动的上下文。**这段内存属于驱动自己的窗口**，
 * 所以它一直有效（程序加载只清程序窗口，不碰驱动窗口）。 */
typedef struct {
    int  calls;
} SAY_CTX;

static SAY_CTX gCtx;

static int TND_ABI probe(const TND_DEVICE *dev) {
    (void)dev;
    /* **一个都不认领。**
     *
     * 第一版这里写的是 return 1，结果它把 PS2、NVMe 和四个 PCI 设备
     * 全绑了（日志里 bindings=6）—— 一个诊断驱动不该占用任何硬件。
     * 它只是打印一行字，证明驱动模型是通的，然后就该安静待着。 */
    return 0;
}

static void *TND_ABI attach(const TND_DEVICE *dev) {
    (void)dev;
    gCtx.calls++;
    return &gCtx;
}

static void TND_ABI detach(void *ctx) { (void)ctx; }

static const TND_DRIVER_DESC gDesc = {
    sizeof(TND_DRIVER_DESC),
    TND_DRV_BUS,                 /* 总线类：不产出设备，也不占用硬件 */
    "SAY",
    probe, attach, detach
};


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

    tnd_puts("\n");
    tnd_puts("  ==================================================\n");
    tnd_puts("   SAY.TNX -- the smallest possible TNX driver\n");
    tnd_puts("  ==================================================\n");

    /* **1 映像被加载了**：能跑到这里就说明加载器、校验、复制都成了 */
    tnd_puts("   1 image loaded          OK\n");

    /* **2 窗口基址**：这个地址应该落在驱动窗口的某个槽里 */
    tnd_printf("   2 image base           %p\n", (tnd_u64)(tnd_size)&gDesc);

    /* **3 C 运行时**：tnd_puts 本身就在用，能打出来就是好的 */
    tnd_puts("   3 C runtime            OK\n");

    /* **4 API 表**：版本号能对上，说明头文件和内核是同一版 */
    tnd_printf("   4 API version          0x%x  (this build expects 0x%x)\n",
               (unsigned)(api ? api->Version : 0), (unsigned)TND_API_VERSION);
    if (!api) {
        tnd_puts("   ** API table is NULL -- the driver cannot do anything **\n");
        return 1;
    }
    if (api->Version != TND_API_VERSION) {
        tnd_puts("   ** version mismatch -- header and kernel are out of sync **\n");
        return 1;
    }

    /* **5 登记**：内核会检查类型、名字重复、窗口槽占用 */
    {
        int rc = api->drv_register(&gDesc);
        tnd_printf("   5 drv_register         %d\n", rc);
        if (rc != 0) {
            tnd_puts("   ** rejected -- see the kernel log for the reason **\n");
            return 1;
        }
    }

    tnd_puts("  --------------------------------------------------\n");
    tnd_puts("   all five checks passed. the driver model works.\n");
    tnd_puts("  ==================================================\n");

    return 0;
}
