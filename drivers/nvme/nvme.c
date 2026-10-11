/* ============================================================================
 * TNDDOS 驱动：NVMe 第一版 —— 看得见控制器
 *
 * 和 AHCI / USB 的第一步同一个做法：**先证明我们真的在跟控制器对话**，
 * 再谈建队列、发命令、搬数据。
 *
 * NVMe 的寄存器在 BAR0：
 *   0x0000 CAP  (u64) —— bit0-15 MQES(队列深度)，bit32-35 DSTRD(门铃步长)
 *   0x0008 VS   (u32) —— 版本，高 16 位主版本
 *   0x000C INTMS / 0x0010 INTMC —— 中断掩码
 *   0x0014 CC   (u32) —— 配置（EN 位是 bit0）
 *   0x0018 CSTS (u32) —— 状态（RDY 位是 bit0）
 *   0x0020 AQA  / 0x0028 ASQ / 0x0030 ACQ —— 管理队列
 *   0x1000+ 是门铃区
 *
 * **DSTRD 是很硬的指纹**：它是门铃之间的字节间隔的对数（实际步长 = 4 << DSTRD）。
 * 读到离谱的值就说明这根本不是 NVMe 控制器。
 * ==========================================================================*/
#include "tndrt.h"

#define NVME_CAP   0x0000
#define NVME_VS    0x0008
#define NVME_CC    0x0014
#define NVME_CSTS  0x0018
#define NVME_AQA   0x0020
#define NVME_ASQ   0x0028
#define NVME_ACQ   0x0030

static tnd_u32 rd32(tnd_u64 b, tnd_u32 o) { return *(volatile tnd_u32 *)(tnd_size)(b + o); }
static tnd_u64 rd64(tnd_u64 b, tnd_u32 o) { return *(volatile tnd_u64 *)(tnd_size)(b + o); }

typedef struct {
    tnd_u64 base;
    tnd_u64 cap;
    tnd_u32 vs;
    tnd_u32 mqes, dstrd, timeout;
} NVME_CTX;

static NVME_CTX gCtx;

/* ####################################################################
 * 这个变量的读写在两处做，是**实验留下来的**，别当成普通代码删掉。
 *
 *   tnx_main 里：读它、写它          -> **完全正常**（实测 gTouch 在 0x2001E60）
 *   probe 里：  写它                -> **整个驱动 #GP**
 *
 * 结论：**不是那段内存的问题，是「在内核跨 ABI 回调进来的函数里写内存」的问题。**
 *
 * probe 由内核从 drv_scan 里回调（内核按 sysv_abi 调驱动窗口里的函数），
 * 而 tnx_main 是驱动内部被 tnx_entry 调的 —— 两者唯一的区别就在这里。
 *
 * 已经排除掉的（每一步都只改一个变量、都真的跑起来看）：
 *   对齐 / 映像大小 / BSS 体积 / 映像加载 / 驱动主体 / 存描述符 /
 *   结构体布局（两份 tnd_api.h SHA256 一致）/ 「用不用栈」（两版栈帧一样）
 * 收到最后这一句。
 * #################################################################### */
static volatile int gTouch;

/* 认子类 0x0108（NVM）。**不是整个存储类** —— 那会把 AHCI 也认领了。 */
static int probe(const TND_DEVICE *dev) {
    /* ####################################################################
     * **这一句是承重的，别删。**
     *
     * 不加它的时候，整个驱动 #GP（在读 BAR 之前就挂）。加了它，一切正常：
     * probe 被调用、attach 被调用、绑定成功、控制器信息全打出来。
     *
     * 也就是说 —— **这不是修复，是掩盖。** 一句话改变行为，
     * 典型的「编译器把什么优化掉了」或者「某个寄存器/栈的未定义状态
     * 被函数变复杂顺带遮住了」。
     *
     * 真正的原因还没查出来。它能跑是因为运气，不是因为对。
     * 记在这里，免得以后有人顺手删掉它、然后花一天找为什么又挂了。
     *
     * 已知线索：
     *   之前的 probe 是**纯函数**（只做比较 + ret），没有任何副作用；
     *   加一句 tnd_puts 之后函数有了栈帧和调用。
     *   怀疑方向：跨 ABI 回调（内核 sysv_abi 调驱动）时，
     *   返回值/int 的高位、或者调用者保存寄存器的状态。
     * #################################################################### */
    /* ####################################################################
     * **这一句是承重的，别删。** 而且原因还没查清 —— 记清楚。
     *
     * 三组对照，每次只改这一处：
     *
     *   A  probe 是纯函数（只比较然后 ret）            -> #GP
     *   B  A + 一句 tnd_puts（加了字符串 + 一次调用）  -> 正常
     *   C  A + 一句 volatile 自增（**没有字符串、没有调用，只有副作用**）
     *                                                  -> 正常   <- 就是现在这版
     *
     * **所以触发条件是「纯函数 vs 有副作用」，和字符串、段布局无关。**
     *
     * 典型的编译器代码生成差异：纯函数的 probe 只用 rdi 读参数、eax 返回，
     * 没有栈帧也不写任何内存；有副作用之后函数变复杂，寄存器/栈的用法都变了。
     * 怀疑方向仍然是跨 ABI 回调（内核按 sysv_abi 调驱动窗口里的函数）的边角。
     *
     * 为什么不能就这么算了：
     *   **AHCI 的 probe 和 NVMe 的几乎一模一样**（都是纯函数、都认
     *   TND_DRV_BLOCK、只差子类 0x0106 vs 0x0108），**而 AHCI 是好的**。
     *   同一个模式一个挂一个不挂，说明这里有个我们还没理解的东西 ——
     *   不查清楚，下一个驱动还会再踩一次。
     *
     * 下一步：把 A 版和 C 版各反汇编出来对比 probe 那几行。
     * #################################################################### */
    gTouch++;

    /* **实验：读 %rsp 看栈对齐。**
     * MS ABI 要求调用时 %rsp 32 字节对齐，SysV 只要求 16。
     * 跨 ABI 互调时这是最经典的坑 —— 被调函数用了 SSE 对齐指令（movaps）
     * 而栈没对齐，就会 #GP。而"纯函数不用 SSE、有副作用的函数会用"，
     * 正好对上观察到的现象。
     * 正常进入 SysV 函数时应该是 **rsp % 16 == 8**（call 压了 8 字节返回地址）。 */
    {
        tnd_u64 sp;
        __asm__ __volatile__("movq %%rsp, %0" : "=r"(sp));
        tnd_printf("  [nvme] probe:   rsp=%p  mod16=%d (want 8)\n",
                   (tnd_size)sp, (int)(sp & 0xF));
    }
    return dev->Type == TND_DRV_BLOCK && (dev->Class >> 8) == 0x0108;
}

static void *attach(const TND_DEVICE *dev) {
    tnd_u32 cc, csts;

    gCtx.base = dev->Bar[0] & ~(tnd_u64)0x3FFF;   /* 寄存器区要 16KB 对齐 */
    if (!gCtx.base) {
        tnd_puts("  [nvme] BAR0 is zero -- not a usable controller\n");
        return 0;
    }

    gCtx.cap  = rd64(gCtx.base, NVME_CAP);
    gCtx.vs   = rd32(gCtx.base, NVME_VS);
    cc        = rd32(gCtx.base, NVME_CC);
    csts      = rd32(gCtx.base, NVME_CSTS);

    gCtx.mqes    = (tnd_u32)(gCtx.cap & 0xFFFF);          /* 队列深度-1 */
    gCtx.dstrd   = (tnd_u32)((gCtx.cap >> 32) & 0xF);     /* 门铃步长 = 4 << dstrd */
    gCtx.timeout = (tnd_u32)((gCtx.cap >> 24) & 0xFF);    /* 超时，单位 500ms */

    tnd_printf("  [nvme] BAR0 = %p\n", (tnd_size)gCtx.base);
    tnd_printf("  [nvme] version %x.%x\n",
               (unsigned)((gCtx.vs >> 16) & 0xFFFF), (unsigned)(gCtx.vs & 0xFFFF));
    tnd_printf("  [nvme] cap %p\n", (tnd_size)gCtx.cap);
    tnd_printf("  [nvme] queue depth %d  doorbell stride %d bytes\n",
               (int)(gCtx.mqes + 1), (int)(4u << gCtx.dstrd));
    tnd_printf("  [nvme] cc=%x csts=%x\n", (unsigned)cc, (unsigned)csts);

    /* DSTRD 的合理范围是 0..7（步长 4..512 字节）。离谱就说明认错设备了。 */
    if (gCtx.dstrd > 7) {
        tnd_printf("  [nvme] doorbell stride %d looks wrong -- not NVMe?\n", (int)gCtx.dstrd);
        return 0;
    }

    tnd_puts("  [nvme] controller looks alive.\n");
    if (csts & 1) tnd_puts("  [nvme] CSTS.RDY is set (controller already enabled)\n");
    else          tnd_puts("  [nvme] CSTS.RDY is clear (controller not enabled yet)\n");

    tnd_puts("  [nvme] admin queues, IDENTIFY and I/O are the next step.\n");
    return &gCtx;
}

static void detach(void *ctx) { (void)ctx; }

static const TND_DRIVER_DESC gDesc = {
    sizeof(TND_DRIVER_DESC),
    TND_DRV_BLOCK,
    "NVME",
    probe, attach, detach
};

int tnx_main(void) {
    int rc;
    tnd_puts("\r\n  ================================================\r\n");
    tnd_puts("   NVMe -- find the controller ourselves\r\n");
    tnd_puts("  ================================================\r\n");
    /* 实验的对照点：**在跨 ABI 回调之前**先读写一次同一段内存。
     * 实测这里正常，而 probe 里写它会让整个驱动挂 —— 见上面 gTouch 的注释。 */
    /* 对照点：tnx_main 是驱动内部被 tnx_entry 调的，栈对齐应该是正常的 */
    {
        tnd_u64 sp;
        __asm__ __volatile__("movq %%rsp, %0" : "=r"(sp));
        tnd_printf("  [nvme] tnx_main: rsp=%p  mod16=%d (want 8)\n",
                   (tnd_size)sp, (int)(sp & 0xF));
    }
    tnd_printf("  [nvme] gTouch at %p  value %d\n", (tnd_size)&gTouch, (int)gTouch);
    gTouch = 7;
    tnd_printf("  [nvme] wrote it, now %d\n", (int)gTouch);

    rc = tnd_api()->drv_register(&gDesc);
    tnd_printf("  drv_register : %d\n", rc);
    return rc;
}
