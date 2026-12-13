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

/* **偏移取自 QEMU 的 NvmeBar 结构（include/block/nvme.h），不是凭记忆写的。**
 *
 *   typedef struct QEMU_PACKED NvmeBar {
 *       uint64_t cap;        // 0x00
 *       uint32_t vs;         // 0x08
 *       uint32_t intms;      // 0x0C
 *       uint32_t intmc;      // 0x10
 *       uint32_t cc;         // 0x14
 *       uint8_t  rsvd24[4];  // 0x18   <-- **4 字节保留**
 *       uint32_t csts;       // 0x1C   <-- **不是 0x18**
 *       uint32_t nssr;       // 0x20
 *       uint32_t aqa;        // 0x24   <-- **不是 0x20**
 *       uint64_t asq;        // 0x28
 *       uint64_t acq;        // 0x30
 *   };
 *
 * 这个结构体在 0x18 处有 4 字节保留 —— CC(4) 之后先垫 4 字节才轮到 CSTS。
 * **本驱动前几版把 CSTS 写成 0x18、AQA 写成 0x20，两处都错**：
 *   - 读 0x18 是保留字节，**永远返回 0** -> 「RDY 起不来」是个假象
 *   - 写 0x20 打到了 **NSSR** 上 -> 触发一次 NVM 子系统复位，把寄存器清光
 * 于是现象是「AQA 读回 0、CSTS 一直是 0、EN 好像没生效」——
 * 三条互相矛盾的说法其实是同一个偏移错误。 */
#define NVME_CAP   0x0000
#define NVME_VS    0x0008
#define NVME_CC    0x0014
#define NVME_CSTS  0x001C      /* <- 0x18 是保留 */
#define NVME_NSSR  0x0020      /* **只读不写**：写它会复位整个子系统 */
#define NVME_AQA   0x0024      /* <- 0x20 是 NSSR */
#define NVME_ASQ   0x0028
#define NVME_ACQ   0x0030

static tnd_u32 rd32(tnd_u64 b, tnd_u32 o) { return *(volatile tnd_u32 *)(tnd_size)(b + o); }
static tnd_u64 rd64(tnd_u64 b, tnd_u32 o) { return *(volatile tnd_u64 *)(tnd_size)(b + o); }
static void wr32(tnd_u64 b, tnd_u32 o, tnd_u32 v) { *(volatile tnd_u32 *)(tnd_size)(b + o) = v; }
static void wr64(tnd_u64 b, tnd_u32 o, tnd_u64 v) { *(volatile tnd_u64 *)(tnd_size)(b + o) = v; }
/* 前置声明：这三个定义在 attach 后面（管理队列那一段），
 * 但 attach 要用它们。C 不认识后面才出现的东西。 */
static void rd_str(tnd_u32 off, int len, char *out);
static int  nvme_enable(void);
static int  nvme_admin(tnd_u8 opcode, tnd_u32 nsid, tnd_u32 cdw10, tnd_u32 cdw11,
                       tnd_u64 prp1, tnd_u32 *result);
static tnd_u32 db_stride(void);
static int  nvme_create_io_queues(void);
static int  nvme_read(tnd_u32 nsid, tnd_u64 slba, tnd_u32 nlb, tnd_u64 buf);
static int  nvme_write(tnd_u32 nsid, tnd_u64 slba, tnd_u32 nlb, tnd_u64 buf);

/* 块设备的读回调：文件系统按 512 字节扇区问，这里按 namespace 的 LBA 答。
 * **两者的单位必须一致** —— 下面那个 1 就是"一次一个 LBA"，
 * 而单位是不是 512 取决于 namespace 的 LBA format。挂不上 FAT 就说明假设错了。 */
static int nvme_blk_read(tnd_u64 lba, tnd_u32 count, void *buf);
static int nvme_read_ctx(void *ctx, tnd_u64 lba, tnd_u32 count, void *buf);
static int nvme_write_ctx(void *ctx, tnd_u64 lba, tnd_u32 count, const void *buf);
static int nvme_blk_write(tnd_u64 lba, tnd_u32 count, const void *buf);

typedef struct {
    tnd_u64 base;
    tnd_u64 cap;
    tnd_u32 vs;
    tnd_u32 mqes, dstrd, timeout;

    /* ---- 属于这一块盘的队列 ---- */
    volatile tnd_u8 *asq, *acq, *iosq, *iocq;
    tnd_u32 sqTail, cqHead, cqPhase, cid;
    tnd_u32 ioSqTail, ioCqHead, ioCqPhase;
} NVME_CTX;

static NVME_CTX gCtx;

#define gAsq        (gCtx.asq)
#define gAcq        (gCtx.acq)
#define gIosq       (gCtx.iosq)
#define gIocq       (gCtx.iocq)
#define gSqTail     (gCtx.sqTail)
#define gCqHead     (gCtx.cqHead)
#define gCqPhase    (gCtx.cqPhase)
#define gCid        (gCtx.cid)
#define gIoSqTail   (gCtx.ioSqTail)
#define gIoCqHead   (gCtx.ioCqHead)
#define gIoCqPhase  (gCtx.ioCqPhase)

/* ------------------------------------------------ 管理队列的存储（前置）
 *
 * 提交队列项 **64 字节**，完成队列项 **16 字节**，两个缓冲都必须 **4KB 对齐**。
 * 管理队列只有一对，固定编号 0。
 *
 * 放在这里而不是和函数放一起，是因为 attach 要用到它们的地址（打印 + 命令）。
 * 函数可以靠前置声明解决，**变量不行**。 */
#define AQ_DEPTH 4

/* **每块盘一份队列内存。**
 *
 * 原来这四块是文件级 static —— 所有控制器共用同一份管理队列和 I/O 队列。
 * 后果：起第二块盘时，它的命令写进了第一块盘的队列，第一块盘的门铃被敲，
 * 于是「命令发出去了，完成永远不回」（实测 `** rw: no completion **`）。
 *
 * 现在按控制器分槽；gCtx 里存指向自己那一份的指针，换卷时随 gCtx 一起换。 */
#define NVME_MAX_CTL 4

/* **每一行都要 4KB 对齐，不只是第一行。**
 *
 * NVMe 要求队列内存在 4KB 边界上。直接写 [4][AQ_DEPTH*64] 时行距只有
 * 256 字节 —— 第 0 行对齐，第 1..3 行全部错位，控制器直接不认。
 * 把行宽向上取整到 4096 就解决了。 */
#define AQ_SQ_BYTES (((AQ_DEPTH * 64) + 4095) & ~4095)
#define AQ_CQ_BYTES (((AQ_DEPTH * 16) + 4095) & ~4095)
#define IO_SQ_BYTES (((IO_DEPTH * 64) + 4095) & ~4095)
#define IO_CQ_BYTES (((IO_DEPTH * 16) + 4095) & ~4095)
static volatile tnd_u8 gAsqPool[NVME_MAX_CTL][AQ_SQ_BYTES] __attribute__((aligned(4096)));
static volatile tnd_u8 gAcqPool[NVME_MAX_CTL][AQ_CQ_BYTES] __attribute__((aligned(4096)));
static volatile tnd_u8 gIdBuf[4096]        __attribute__((aligned(4096)));

/* 这些计数器和队列指针属于**某一块盘**，所以住在 gCtx 里。
 * 下面四个 #define 让原来那些直接用名字的代码不用改一行。 */

/* I/O 队列：一对，编号 **1**（0 号是管理队列）。 */
#define IO_DEPTH 4
static volatile tnd_u8 gIosqPool[NVME_MAX_CTL][IO_SQ_BYTES] __attribute__((aligned(4096)));
static volatile tnd_u8 gIocqPool[NVME_MAX_CTL][IO_CQ_BYTES] __attribute__((aligned(4096)));
static volatile tnd_u8 gBlk[4096]           __attribute__((aligned(4096)));
/* 跨页传输的中转缓冲（见 nvme_blk_read 里的说明）。 */
static tnd_u8 gBounce[512]                  __attribute__((aligned(4096)));


static tnd_u32 db_stride(void) { return 4u << ((gCtx.cap >> 32) & 0xF); }

/* 门铃布局：**每个队列两个**，提交队列的 tail 在前、完成队列的 head 在后。
 *   SQn tail = 0x1000 + 2n * 步长
 *   CQn head = 0x1000 + (2n+1) * 步长
 * 所以 0 号队列就是 0x1000 / 0x1000+步长（管理队列用的就是这两个）。 */
static tnd_u32 sq_db(tnd_u32 qid) { return 0x1000 + (qid * 2u) * db_stride(); }
static tnd_u32 cq_db(tnd_u32 qid) { return 0x1000 + (qid * 2u + 1u) * db_stride(); }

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
/* 每块盘一份上下文；下标就是 blk_register 的设备号。
 *
 * **gCtx 仍然是「当前盘的工作副本」**，和内核那边的卷表是同一个套路：
 * 切盘的时候把副本存回对应的格子、把目标格子的内容换进来。
 * 这样用到 gCtx 的那几百行一行都不用改。 */
static NVME_CTX gCtxPool[4];      /* 按**控制器**索引（队列属于控制器） */
static int      gCtxActive = 0;   /* 当前换入的是哪个**设备**（-1 = 没有） */
static int      gBlkUsed[4];      /* 控制器占位 */
static int      gCtxValid[4];

/* **一个控制器可以带多个 namespace。**
 *
 * VMware / VirtualBox 挂第二块盘，给的不是第二个控制器，而是同一个控制器下的
 * namespace 2 —— 我们原来写死 NSID=1，所以第二块盘永远是隐形的。
 *
 * gDevCtl/gDevNsid 就是「设备号 -> (控制器, nsid)」这张表；读写用它定位。 */
#define NVME_MAX_DEV 8
static tnd_u32  gDevCtl[NVME_MAX_DEV];
static tnd_u32  gDevNsid[NVME_MAX_DEV];
static int      gDevCount = 0;
static TND_BLOCK bsd[NVME_MAX_DEV];
static const char *names[NVME_MAX_DEV] = {
    "NVME0", "NVME1", "NVME2", "NVME3", "NVME4", "NVME5", "NVME6", "NVME7"
};
static tnd_u32  gCurNsid = 1;     /* 本次读写用哪个 namespace */

/* 把工作副本存回它自己的格子。 */
static void ctx_save(void) {
    if (gCtxActive >= 0 && gCtxActive < gDevCount) {
        tnd_u32 ctl = gDevCtl[gCtxActive];
        if (ctl < 4) { gCtxPool[ctl] = gCtx; gCtxValid[ctl] = 1; }
    }
}

/* 换到第 i 块盘。 */
/* 换到第 i 个**设备**（不是控制器）。 */
static void ctx_use(int i) {
    tnd_u32 ctl;
    if (i < 0 || i >= gDevCount) return;
    ctl = gDevCtl[i];
    if (ctl > 3 || !gCtxValid[ctl]) return;
    gCurNsid = gDevNsid[i];
    if (i == gCtxActive) return;
    ctx_save();
    gCtx = gCtxPool[ctl];
    gCtxActive = i;
}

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
    int k, slot = -1;

    /* **先占一个槽，再把属于它的队列接上。**
     *
     * 队列以前是文件级 static，两个控制器共用一份 —— 第二块盘的命令写进
     * 第一块盘的队列，门铃却敲在第一块盘上，于是完成永远不回。
     *
     * 现在每块盘有自己的队列内存（gAsqPool 等），下面这四行把它挑出来。 */
    for (k = 0; k < NVME_MAX_CTL; k++) if (!gBlkUsed[k]) { slot = k; break; }
    if (slot < 0) { tnd_puts("  [nvme] no free controller slot\n"); return 0; }

    gCtx.asq   = gAsqPool[slot];
    gCtx.acq   = gAcqPool[slot];
    gCtx.iosq  = gIosqPool[slot];
    gCtx.iocq  = gIocqPool[slot];
    gCtx.sqTail = gCtx.cqHead = gCtx.cqPhase = gCtx.cid = 0;
    gCtx.ioSqTail = gCtx.ioCqHead = gCtx.ioCqPhase = 0;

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

    /* ---------------------------------------------------------------- 建队列 */
    tnd_puts("  [nvme] \r\n  [nvme] bringing the controller up (admin queues)...\r\n");
    if (!nvme_enable()) {
        tnd_puts("  [nvme] ** controller never came ready (CSTS.RDY stayed 0) **\r\n");
        return &gCtx;
    }
    tnd_printf("  [nvme] ready: cc=%x csts=%x\r\n",
               (unsigned)rd32(gCtx.base, NVME_CC), (unsigned)rd32(gCtx.base, NVME_CSTS));
    tnd_printf("  [nvme] ASQ=%p ACQ=%p  depth %d  doorbell stride %d\r\n",
               (tnd_size)gAsq, (tnd_size)gAcq, (int)AQ_DEPTH, (int)db_stride());

    /* ------------------------------------------------- IDENTIFY Controller
     * CNS=1 取控制器信息，4096 字节。型号在偏移 0x14（40 字节）。 */
    {
        char sn[64], mn[64], fr[64];
        tnd_u32 k;
        for (k = 0; k < 4096; k++) gIdBuf[k] = 0;

        tnd_puts("  [nvme] IDENTIFY controller (CNS=1)...\r\n");
        if (nvme_admin(0x06, 0, 1, 0, (tnd_u64)(tnd_size)gIdBuf, 0)) {
            rd_str(0x04, 20, sn);      /* SN：序列号 */
            rd_str(0x14, 40, mn);      /* MN：型号 */
            rd_str(0x24,  8, fr);      /* FR：固件版本 */
            tnd_printf("  [nvme]   model    : %s\r\n", mn);
            tnd_printf("  [nvme]   serial   : %s\r\n", sn);
            tnd_printf("  [nvme]   firmware : %s\r\n", fr);
            tnd_puts("  [nvme] ** IDENTIFY CONTROLLER OK **\r\n");
        } else {
            tnd_puts("  [nvme]   IDENTIFY controller FAILED\r\n");
        }
    }

    /* -------------------------------------------------- IDENTIFY Namespace
     * CNS=0 取 namespace 信息（NSID=1）。开头 24 字节是三个 u64：
     *   0x00 NSZE 容量（以 LBA 计）  0x08 NCAP  0x10 NUSE
     * 块大小在 LBAF[0]（偏移 0x80）的 bits 15:0——**存的是对数值**。 */
    {
        tnd_u32 k;
        for (k = 0; k < 4096; k++) gIdBuf[k] = 0;

        tnd_puts("  [nvme] IDENTIFY namespace (NSID=1)...\r\n");
        if (nvme_admin(0x06, 1, 0, 0, (tnd_u64)(tnd_size)gIdBuf, 0)) {
            tnd_u64 nsze = 0;
            tnd_u32 lbads;
            for (k = 0; k < 8; k++) nsze |= (tnd_u64)gIdBuf[k] << (8 * k);
            lbads = (tnd_u32)gIdBuf[0x80] | ((tnd_u32)gIdBuf[0x81] << 8);

            tnd_printf("  [nvme]   namespace size : %u LBAs\r\n", (unsigned)nsze);
            tnd_printf("  [nvme]   LBA size       : %d bytes (2^%d)\r\n",
                       (int)(1u << lbads), (int)lbads);
            if (lbads >= 9 && lbads <= 20)
                tnd_printf("  [nvme]   capacity       : %u MB\r\n",
                           (unsigned)((nsze * (1u << lbads)) >> 20));
            tnd_puts("  [nvme] ** IDENTIFY NAMESPACE OK **\r\n");

            /* LBA 格式诊断：上一轮读出 LBADS=0（说 LBA 只有 1 字节），
             * 和「64MB / 32768 个 LBA」对不上。先看原始字节再下结论。 */
            tnd_printf("  [nvme]   nlbaf=%d flbas=%d  lbaf[0] raw: %x %x %x %x\r\n",
                       (int)gIdBuf[0x19], (int)gIdBuf[0x1A],
                       (unsigned)gIdBuf[0x80], (unsigned)gIdBuf[0x81],
                       (unsigned)gIdBuf[0x82], (unsigned)gIdBuf[0x83]);

            /* ------------------------------------------------- I/O 队列 + 读 */
            tnd_puts("  [nvme] \r\n  [nvme] creating I/O queue pair #1...\r\n");
            if (nvme_create_io_queues()) {
                tnd_puts("  [nvme] ** I/O QUEUE PAIR 1 READY **\r\n");
                tnd_puts("  [nvme] reading LBA 0...\r\n");
                for (k = 0; k < 4096; k++) gBlk[k] = 0;
                if (nvme_read(1, 0, 1, (tnd_u64)(tnd_size)gBlk)) {
                    tnd_puts("  [nvme]   LBA 0 first 16 bytes:");
                    for (k = 0; k < 16; k++) tnd_printf(" %x", (unsigned)gBlk[k]);
                    tnd_puts("\r\n");
                    tnd_puts("        (host wrote 00 01 02 ... ff at image offset 0)\r\n");
                    tnd_puts("  [nvme] \r\n  [nvme] ** NVME READ WORKS **\r\n");
                }
            }
        } else {
            tnd_puts("  [nvme]   IDENTIFY namespace FAILED\r\n");
        }
    }
    /* ---------------------------------------------------------------
     * **把「读 LBA」交给内核。**
     *
     * 这台目标机器是 NVMe，所以这一条比 AHCI 那条更要紧 —— 少了它，
     * ExitBootServices 之后那台机器就**没有文件系统**。
     * --------------------------------------------------------------- */
    {
        /* **一个控制器，多个 namespace。**
         *
         * 先用 Identify Namespace List（CNS=2，NSID=0）问「你有哪些 namespace」，
         * 再逐个 Identify Namespace 取容量，每个都注册成一个块设备。
         *
         * 这就是 VMware / VirtualBox 挂第二块盘时缺的那一步：它们给的是同一个
         * 控制器下的 nsid 2，而旧代码只认 nsid 1。 */
        /* **用控制器里的 NN（namespace 数量）来枚举。**
         *
         * 先试过 CNS=2（Namespace List），但这台 QEMU 上它没返回，于是退回
         * nsid=1 —— 而 nsid 1 未必是启动盘，结果挂上了另一块盘、DP 都读不到。
         *
         * Identify Controller 的偏移 0x204 是 NN（Number of Namespaces），
         * 逐个数 nsid 比问列表更笨，但更可靠：问不到就试，试不通就跳过。 */
        tnd_u32 nn = 0;
        tnd_u32 nsid;
        tnd_u32 i;

        for (i = 0; i < 4096; i++) gIdBuf[i] = 0;
        if (nvme_admin(0x06, 0, 1, 0, (tnd_u64)(tnd_size)gIdBuf, 0)) {
            nn = (tnd_u32)gIdBuf[0x204] | ((tnd_u32)gIdBuf[0x205] << 8) |
                 ((tnd_u32)gIdBuf[0x206] << 16) | ((tnd_u32)gIdBuf[0x207] << 24);
        }
        tnd_printf("  [nvme] controller reports NN = %u namespace(s)\n", (unsigned)nn);
        /* **不信 NN，自己试。**
         *
         * 实测 QEMU 用 nvme-ns 挂第二块盘时，NN 不一定报 2；而「试到没有为止」
         * 的代价只是几条 Identify。反过来，漏掉一个 namespace 就是一块盘
         * 完全不出现 —— 那才是难查的。 */
        if (nn < 4) nn = 4;
        if (nn > NVME_MAX_DEV) nn = NVME_MAX_DEV;

        for (nsid = 1; nsid <= nn; nsid++) {

            tnd_u64 nsze = 0;
            tnd_u32 lbads = 9;
            int dev, brc;

            if (nsid == 0) continue;

            for (i = 0; i < 4096; i++) gIdBuf[i] = 0;
            if (nvme_admin(0x06, nsid, 0, 0, (tnd_u64)(tnd_size)gIdBuf, 0)) {
                tnd_u32 k;
                for (k = 0; k < 8; k++) nsze |= (tnd_u64)gIdBuf[k] << (8 * k);
                lbads = (tnd_u32)gIdBuf[0x80] | ((tnd_u32)gIdBuf[0x81] << 8);
                if (lbads < 9 || lbads > 20) lbads = 9;
            }
            (void)lbads;

            /* **容量 0 = 这个 nsid 不存在。** 试到没有为止的策略会撞上几个
             * 空槽，注册它们只会在块设备表里留下 sectors=0 的幽灵，
             * 让分区扫描和盘符都多一层噪音。跳过。 */
            if (nsze == 0) continue;

            if (gDevCount >= NVME_MAX_DEV) break;
            dev = gDevCount++;
            gDevCtl[dev]  = (tnd_u32)slot;
            gDevNsid[dev] = nsid;

            bsd[dev].StructSize = sizeof(TND_BLOCK);
            bsd[dev].Name       = names[dev];
            bsd[dev].SectorSize = 512;
            bsd[dev].Reserved   = (tnd_u32)dev;
            bsd[dev].Sectors    = nsze;      /* **容量上报**，块层才能做边界检查 */
            bsd[dev].Ctx        = (void *)(tnd_size)dev;   /* 设备号就是上下文 */
            bsd[dev].ReadCtx    = nvme_read_ctx;
            bsd[dev].WriteCtx   = nvme_write_ctx;
            bsd[dev].Read       = 0;    /* 只走 ReadCtx/WriteCtx（v2.14） */
            bsd[dev].Write      = 0;
            brc = tnd_api()->blk_register(&bsd[dev]);
            tnd_printf("  [nvme] blk_register %s  nsid=%u  %u sectors : %d\n",
                       names[dev], (unsigned)nsid, (unsigned)nsze, brc);
        }

        /* 控制器上下文存回控制器自己的格子；下次 Read 会按设备号换进来。 */
        if (slot >= 0) {
            gCtxPool[slot] = gCtx;
            gCtxValid[slot] = 1;
            gCtxActive = -1;
        }

        tnd_puts("  [nvme] ** the kernel can now read these disks without any firmware **\n");
    }

    return &gCtx;
}

static int nvme_blk_write(tnd_u64 lba, tnd_u32 count, const void *buf) {
    const tnd_u8 *p = (const tnd_u8 *)buf;
    tnd_u32 i, k;
    if (count == 0 || count > 128) return -1;
    /* 和读一样按扇区拆；跨页的走中转（PRP1 只覆盖一页，见读那边的说明）。 */
    for (i = 0; i < count; i++) {
        const tnd_u8 *src = p + (tnd_size)i * 512;
        if ((((tnd_u64)(tnd_size)src) & 0xFFFu) + 512u > 4096u) {
            for (k = 0; k < 512; k++) gBounce[k] = src[k];
            if (!nvme_write(gCurNsid, lba + i, 1, (tnd_u64)(tnd_size)gBounce)) return -1;
        } else {
            if (!nvme_write(gCurNsid, lba + i, 1, (tnd_u64)(tnd_size)src)) return -1;
        }
    }
    return 0;
}

/* **带上下文的读写。** ctx 就是注册时填的设备号，驱动不再去问内核。 */
static int nvme_read_ctx(void *ctx, tnd_u64 lba, tnd_u32 count, void *buf) {
    ctx_use((int)(tnd_size)ctx);
    return nvme_blk_read(lba, count, buf);
}

static int nvme_write_ctx(void *ctx, tnd_u64 lba, tnd_u32 count, const void *buf) {
    ctx_use((int)(tnd_size)ctx);
    return nvme_blk_write(lba, count, buf);
}

static int nvme_blk_read(tnd_u64 lba, tnd_u32 count, void *buf) {
    /* **先换入「这块盘」的上下文。**
     *
     * 内核在调 Read 之前把设备号写进 blk_ctx()，所以这里能知道该用哪份。
     * 不换的话第二块盘会用第一块的队列门铃地址，读出来的是另一块盘的数据

     * —— 而且看起来完全正常，极难查。 */
    /* **这里不再问全局。**
     *
     * 带上下文的路径已经在进来之前 ctx_use(ctx) 好了；这里再问一次全局，
     * 会用陈旧的值把它覆盖回去 —— 实测：第二块盘读出来是第一块盘的数据。
     * 老路径（Read）由下面的 nvme_blk_read_legacy 负责切上下文。 */
    /* **必须支持多扇区。**
     *
     * 原来这里写着 count != 1 就返回失败，理由是"文件系统一次只要一个" ——
     * 那是错的：GPT 解析要一次读 8 个扇区（分区表项数组），于是
     * find_esp_gpt 必然失败，退回探测，而 GPT 盘上探测是探测不到的。
     * 真机的 ESP 就在 GPT 分区里 —— 这条不修，前面找控制器找得再对也白搭。
     *
     * nvme_read 本来就支持 nlb > 1，直接把 count 传下去就行。 */
    /* **一扇区一扇区地读，循环凑够。**
     *
     * 不能直接把 count 传给 nvme_read —— 那个函数只填 PRP1（PRP2 恒为 0），
     * 所以一次命令的数据必须落在**同一个 4 KB 页**里。而文件系统的缓冲不保证
     * 页对齐：fat.c 里的 GPT 分区表项数组是 static UINT8[4096]，对齐只有 8，
     * 一次读 8 个扇区必然跨页 —— 读回来的会是错的东西，还不会报错。
     *
     * 真机上就是 GPT + NVMe，这条路上必须稳。所以按 512 字节拆开：
     * 单个扇区永远在页内，不需要 PRP 列表。做 PRP 列表是下一步的事。 */
    {
        tnd_u8 *p = (tnd_u8 *)buf;
        tnd_u32 i, k;
        if (count == 0 || count > 128) return -1;   /* 128 * 512 = 64 KB */
        for (i = 0; i < count; i++) {
            tnd_u8 *dst = p + (tnd_size)i * 512;
            /* **跨页的必须中转。**
             *
             * PRP1 只能覆盖「起始地址所在的那一页之内」。一个 512 字节的
             * 传输只要落在页尾（偏移 0xF00 起），后半截根本没有落点 ——
             * 控制器写满当前页就结束，**不报错**。
             *
             * 实测症状：fat.c 的 gSec[512] 只按 16 字节对齐，恰好跨页，于是
             * 每个扇区只回来 256 字节，而 blk_read 返回成功。文件读到 256
             * 字节就变成零，批处理在第七行停住 —— 看上去像脚本坏了。
             *
             * 对齐是调用方的事，但**正确性是驱动的事**：这里用一块 4 KB 对齐的
             * 中转缓冲兜住，任何调用方传什么指针都不会错。 */
            if ((((tnd_u64)(tnd_size)dst) & 0xFFFu) + 512u > 4096u) {
                if (!nvme_read(gCurNsid, lba + i, 1, (tnd_u64)(tnd_size)gBounce)) return -1;
                for (k = 0; k < 512; k++) dst[k] = gBounce[k];
            } else {
                if (!nvme_read(gCurNsid, lba + i, 1, (tnd_u64)(tnd_size)dst)) return -1;
            }
        }
        return 0;
    }
}

/* ===================== 管理队列（Admin Queue）=====================
 *
 * NVMe 的一切都从两个环开始：提交队列（SQ）和完成队列（CQ）。
 * 管理队列**只有一对**，固定编号 0；I/O 队列才是 1..N。
 *
 * 提交队列项 **64 字节**，完成队列项 **16 字节**，两个缓冲都必须 **4KB 对齐**。
 *
 * **顺序上有一条硬规矩**：AQA / ASQ / ACQ 必须在 **CC.EN = 1 之前**写好 ——
 * 控制器使能的那一刻就去读它们。先使能再填，它读到的就是空的。
 *
 * 门铃在 0x1000 往后：每个队列两个（SQ 的 tail、CQ 的 head），
 * 间隔 = 4 << DSTRD 字节。0 号队列的两个门铃就是 0x1000 和 0x1000 + 间隔。
 * **门铃写的是下标本身**，不是地址。 */
/* 使能控制器。返回 1 = CSTS.RDY 起来了。 */
static int nvme_enable(void) {
    long i;
    tnd_u32 k;

    /* --- 1  先关掉。固件可能停在「EN=1 但 RDY=0」这种中间态（本机实测就是这样），
     * 直接往下走会对着一个没准备好的控制器发命令。 --- */
    wr32(gCtx.base, NVME_CC, rd32(gCtx.base, NVME_CC) & ~1u);
    for (i = 0; i < 20000000L; i++)
        if (!(rd32(gCtx.base, NVME_CSTS) & 1u)) break;
    tnd_printf("  [nvme]   after EN=0: cc=%x csts=%x\r\n",
               (unsigned)rd32(gCtx.base, NVME_CC), (unsigned)rd32(gCtx.base, NVME_CSTS));

    /* --- 2  曾经在这里试过 CC.NSSR（控制器复位，bit14）。**去掉了。**
     *
     * 实测：置上之后 CC 读回 0x400 —— **NSSR 一直没自清**，而规范说控制器
     * 复位完成后会把它清回 0。更糟的是下一次读 AQA 拿到 **0**：
     * 也就是说复位在 QEMU 里是**异步**的，它在我写完 AQA 之后才真正把
     * 寄存器清掉，把我的写入抹了。
     *
     * 结论：**这一步不该在这里做。** 清 EN 已经足以回到已知状态。 */
    (void)i;

    for (k = 0; k < (tnd_u32)(AQ_DEPTH * 64); k++) gAsq[k] = 0;
    for (k = 0; k < (tnd_u32)(AQ_DEPTH * 16); k++) gAcq[k] = 0;
    gSqTail = 0; gCqHead = 0; gCqPhase = 1; gCid = 0;   /* 完成队列的相位从 1 开始 */

    /* AQA：ASQS 在 bits 11:0，ACQS 在 bits 27:16，都是「深度-1」 */
    wr32(gCtx.base, NVME_AQA, (AQ_DEPTH - 1) | ((tnd_u32)(AQ_DEPTH - 1) << 16));
    wr64(gCtx.base, NVME_ASQ, (tnd_u64)(tnd_size)gAsq);
    wr64(gCtx.base, NVME_ACQ, (tnd_u64)(tnd_size)gAcq);

    /* CC：EN | CSS=0(NVM) | MPS=0(4KB) | AMS=0 | IOSQES=6(2^6=64) | IOCQES=4(2^4=16) */
    wr32(gCtx.base, NVME_CC, 1u | (6u << 16) | (4u << 20));

    /* 写下去之后立刻读回来 —— 「写进去的值读不回来」和「读得回来但不理你」
     * 是两回事，先分清。 */
    tnd_printf("  [nvme]   aqa=%x asq=%p acq=%p cc=%x\r\n",
               (unsigned)rd32(gCtx.base, NVME_AQA), (tnd_size)rd64(gCtx.base, NVME_ASQ),
               (tnd_size)rd64(gCtx.base, NVME_ACQ), (unsigned)rd32(gCtx.base, NVME_CC));

    for (i = 0; i < 20000000L; i++)
        if (rd32(gCtx.base, NVME_CSTS) & 1u) return 1;
    tnd_printf("  [nvme]   RDY never came: csts=%x\r\n", (unsigned)rd32(gCtx.base, NVME_CSTS));
    return 0;
}

/* 发一条管理命令并等完成。返回 1 = 成功，*result 收 CQE 的 dword0。 */
static int nvme_admin(tnd_u8 opcode, tnd_u32 nsid, tnd_u32 cdw10, tnd_u32 cdw11,
                      tnd_u64 prp1, tnd_u32 *result) {
    volatile tnd_u32 *sq = (volatile tnd_u32 *)(tnd_size)gAsq + (tnd_size)gSqTail * 16;
    tnd_u32 cid = ++gCid;
    long i;

    sq[0]  = (tnd_u32)opcode | (cid << 16);   /* opcode 在 bits 7:0，CID 在 bits 31:16 */
    sq[1]  = nsid;
    sq[2]  = 0; sq[3]  = 0;                   /* 保留 */
    sq[4]  = 0; sq[5]  = 0;                   /* MPTR */
    sq[6]  = (tnd_u32)(prp1 & 0xFFFFFFFFu);   /* PRP1：数据缓冲物理地址 */
    sq[7]  = (tnd_u32)(prp1 >> 32);
    sq[8]  = 0; sq[9]  = 0;                   /* PRP2 */
    sq[10] = cdw10; sq[11] = cdw11;
    sq[12] = 0; sq[13] = 0; sq[14] = 0; sq[15] = 0;

    gSqTail = (gSqTail + 1u) % AQ_DEPTH;
    wr32(gCtx.base, 0x1000, gSqTail);         /* SQ0 tail doorbell */

    for (i = 0; i < 20000000L; i++) {
        volatile tnd_u32 *cq = (volatile tnd_u32 *)(tnd_size)gAcq + (tnd_size)gCqHead * 4;
        tnd_u32 dw3 = cq[3];
        /* CQE dword3：bits 15:0 = CID，bits 31:16 = 状态。
         * 状态字段的 **bit0 是相位位（P）**，bits 15:1 才是状态码。 */
        if (((dw3 >> 16) & 1u) == gCqPhase) {
            tnd_u32 st = (dw3 >> 17) & 0x7Fu;
            if (result) *result = cq[0];
            gCqHead++;
            if (gCqHead >= AQ_DEPTH) { gCqHead = 0; gCqPhase ^= 1u; }
            wr32(gCtx.base, 0x1000 + db_stride(), gCqHead);   /* CQ0 head doorbell */
            if (st) { tnd_printf("  [nvme]   completion status %d\n", (int)st); return 0; }
            return 1;
        }
    }
    tnd_puts("  [nvme]   ** no completion -- controller did not answer **\n");
    return 0;
}

/* ===================== I/O 队列 + 读写 =====================
 *
 * 管理命令只能管控制器；**真正搬数据要用 I/O 队列**，而且是**自己建的**。
 *
 * 两条管理命令，**完成队列必须先建** —— 提交队列要指向它：
 *
 *   建完成队列（opcode 0x05）
 *     cdw10 = QID(15:0) | (QSIZE-1)(31:16)
 *     cdw11 = PC(bit0，物理连续) | IEN(bit1，中断使能，我们不用) | IV(31:16)
 *     PRP1  = 队列基址（4KB 对齐）
 *
 *   建提交队列（opcode 0x01）
 *     cdw10 = QID(15:0) | (QSIZE-1)(31:16)
 *     cdw11 = PC(bit0) | QPRIO(2:1) | **CQID(31:16)**
 *     PRP1  = 队列基址
 *
 * **PC 位必须置**：我们给的是一个连续的物理地址块，没有 PRP 列表。
 * （没有分页，物理地址就是虚拟地址，这一点让我们省掉一整层。） */
static int nvme_create_io_queues(void) {
    tnd_u32 k;
    tnd_u32 qsz = (IO_DEPTH - 1u) << 16;

    for (k = 0; k < (tnd_u32)(IO_DEPTH * 64); k++) gIosq[k] = 0;
    for (k = 0; k < (tnd_u32)(IO_DEPTH * 16); k++) gIocq[k] = 0;
    gIoSqTail = 0; gIoCqHead = 0; gIoCqPhase = 1;

    if (!nvme_admin(0x05, 0, 1u | qsz, 1u /* PC */,
                    (tnd_u64)(tnd_size)gIocq, 0)) {
        tnd_puts("  [nvme]   create I/O CQ FAILED\r\n");
        return 0;
    }
    if (!nvme_admin(0x01, 0, 1u | qsz, 1u | (1u << 16) /* PC | CQID=1 */,
                    (tnd_u64)(tnd_size)gIosq, 0)) {
        tnd_puts("  [nvme]   create I/O SQ FAILED\r\n");
        return 0;
    }
    return 1;
}

/* 从 namespace 读 nlb 个块到 buf。
 *
 * 读命令（**I/O opcode 0x02**）：
 *   NSID  = sq[1]
 *   PRP1  = 数据缓冲
 *   cdw10 = SLBA 低 32 位       cdw11 = SLBA 高 32 位
 *   cdw12 = **NLB（0 基）**，也就是「块数 - 1」
 *
 * 完成队列的相位位和 CQ0 是同一套规矩，只是下标独立。 */
static int nvme_rw(tnd_u8 opc, tnd_u32 nsid, tnd_u64 slba, tnd_u32 nlb, tnd_u64 buf) {
    volatile tnd_u32 *sq = (volatile tnd_u32 *)(tnd_size)gIosq + (tnd_size)gIoSqTail * 16;
    tnd_u32 cid = ++gCid;
    long i;

    /* **读和写只差 opcode**：0x02 = Read，0x01 = Write。
     * 其余字段（NSID / PRP1 / SLBA / NLB）完全一样，所以合成一个函数。
     * 两个函数各抄一遍的话，改一处忘一处是迟早的事。 */
    sq[0]  = (tnd_u32)opc | (cid << 16);
    sq[1]  = nsid;
    sq[2]  = 0; sq[3]  = 0; sq[4]  = 0; sq[5]  = 0;
    sq[6]  = (tnd_u32)(buf & 0xFFFFFFFFu);
    sq[7]  = (tnd_u32)(buf >> 32);
    sq[8]  = 0; sq[9]  = 0;
    sq[10] = (tnd_u32)(slba & 0xFFFFFFFFu);
    sq[11] = (tnd_u32)(slba >> 32);
    sq[12] = (nlb > 0) ? (nlb - 1u) : 0u;
    sq[13] = 0; sq[14] = 0; sq[15] = 0;

    gIoSqTail = (gIoSqTail + 1u) % IO_DEPTH;
    wr32(gCtx.base, sq_db(1), gIoSqTail);

    for (i = 0; i < 20000000L; i++) {
        volatile tnd_u32 *cq = (volatile tnd_u32 *)(tnd_size)gIocq + (tnd_size)gIoCqHead * 4;
        tnd_u32 dw3 = cq[3];
        if (((dw3 >> 16) & 1u) == gIoCqPhase) {
            tnd_u32 st = (dw3 >> 17) & 0x7Fu;
            gIoCqHead++;
            if (gIoCqHead >= IO_DEPTH) { gIoCqHead = 0; gIoCqPhase ^= 1u; }
            wr32(gCtx.base, cq_db(1), gIoCqHead);
            if (st) { tnd_printf("  [nvme]   rw status %d\n", (int)st); return 0; }
            return 1;
        }
    }
    tnd_puts("  [nvme]   ** rw: no completion **\n");
    return 0;
}

static int nvme_read(tnd_u32 nsid, tnd_u64 slba, tnd_u32 nlb, tnd_u64 buf) {
    return nvme_rw(0x02, nsid, slba, nlb, buf);
}

static int nvme_write(tnd_u32 nsid, tnd_u64 slba, tnd_u32 nlb, tnd_u64 buf) {
    return nvme_rw(0x01, nsid, slba, nlb, buf);
}

/* 把 gIdBuf 里的一段定长 ASCII 打出来（去掉尾部空格） */
static void rd_str(tnd_u32 off, int len, char *out) {
    int i;
    for (i = 0; i < len && i < 63; i++) {
        char c = (char)gIdBuf[off + i];
        out[i] = (c >= 32 && c < 127) ? c : ' ';
    }
    while (i > 0 && out[i - 1] == ' ') i--;
    out[i] = 0;
}

static void detach(void *ctx) { (void)ctx; }

static const TND_DRIVER_DESC gDesc = {
    sizeof(TND_DRIVER_DESC),
    TND_DRV_BLOCK,
    "NVME",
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