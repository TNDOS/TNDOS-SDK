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

/* 认子类 0x0108（NVM）。**不是整个存储类** —— 那会把 AHCI 也认领了。 */
static int probe(const TND_DEVICE *dev) {
    return dev->Type == TND_DRV_BLOCK && (dev->Class >> 8) == 0x0108;
}

/* ============================================================================
 * 使能控制器 + 管理队列 + IDENTIFY
 *
 * 这是 NVMe 里最难的一段 —— **队列机制**。走通了，读扇区就只是再加一条命令。
 *
 * 步骤（对照规范 7.6 Controller Initialization）：
 *   1  CC.EN = 0，等 CSTS.RDY = 0        —— 先关掉
 *   2  设 AQA（两个队列的深度-1）
 *   3  设 ASQ / ACQ                      —— 队列的物理地址
 *   4  CC = IOSQES(6) | IOCQES(4) | EN=1 —— 提交项 64 字节，完成项 16 字节
 *   5  等 CSTS.RDY = 1
 *   6  IDENTIFY：往提交队列扔一条命令，等完成队列回话
 *
 * **没有分页，虚拟地址就是物理地址** —— PRP 直接写指针就行（和 AHCI 一样）。
 *
 * 位置说明：这一段**必须在 attach 之前**。上一版插在了 attach 后面，
 * 结果 attach 用到的每个名字都要额外声明一遍 —— 报一个补一个，补了四次。
 * **根因是位置，不是缺声明。**
 * ==========================================================================*/

#define NVME_INTMS  0x000C
#define NVME_INTMC  0x0010
#define NVME_CPL    0x1000      /* 门铃区从这里开始 */

#define CC_EN       0x00000001
#define CC_IOSQES   (6u << 16)  /* 提交队列项 = 2^6 = 64 字节 */
#define CC_IOCQES   (4u << 20)  /* 完成队列项 = 2^4 = 16 字节 */

#define ADMIN_IDENTIFY    0x06

#define QDEPTH 64               /* 队列深度。用不满，够用就行 */

/* **必须对齐**：队列和 IDENTIFY 缓冲都要求页对齐，而分配器不保证。
 * 用静态的，链接器按对齐要求放。 */
static volatile tnd_u8 gAsq[QDEPTH * 64] __attribute__((aligned(4096)));
static volatile tnd_u8 gAcq[QDEPTH * 16] __attribute__((aligned(4096)));
static volatile tnd_u8 gId[4096]         __attribute__((aligned(4096)));

static tnd_u32 gCqHead = 0;      /* 完成队列的消费位置 */
static tnd_u16 gCid    = 1;      /* 命令 id，每次加一 */
static tnd_u16 gPhase  = 1;      /* 完成项的 phase 位，绕一圈翻一次 */

static void wr32(tnd_u64 b, tnd_u32 o, tnd_u32 v) { *(volatile tnd_u32 *)(tnd_size)(b + o) = v; }
static void wr64(tnd_u64 b, tnd_u32 o, tnd_u64 v) { *(volatile tnd_u64 *)(tnd_size)(b + o) = v; }

/* 门铃：提交队列 0 在 0x1000，完成队列 0 在 0x1000 + (4 << DSTRD) */
static void doorbell(tnd_u64 b, tnd_u32 q, tnd_u32 v) {
    tnd_u32 stride = 4u << gCtx.dstrd;
    wr32(b, NVME_CPL + q * stride, v);
}

/* 等完成队列上出现一条完成的命令。返回状态码（0 = 成功）。 */
static tnd_u16 cq_wait(void) {
    for (int i = 0; i < 10000000; i++) {
        volatile tnd_u8 *e = gAcq + (tnd_u64)gCqHead * 16;
        tnd_u16 status = (tnd_u16)(e[14] | ((tnd_u16)e[15] << 8));
        /* **phase 位是完成队列的握手方式**：它每绕一圈翻转一次。
         * 不等它翻转，就会把上一轮的残留当成新完成。 */
        if ((status & 1) == gPhase) {
            tnd_u16 sc = (tnd_u16)((status >> 1) & 0x7FFF);
            gCqHead++;
            if (gCqHead >= QDEPTH) { gCqHead = 0; gPhase ^= 1; }
            doorbell(gCtx.base, 1, gCqHead);      /* 告诉控制器我们消费了 */
            return sc;
        }
    }
    return 0xFFFF;
}

/* 发一条管理命令。cdw10 是命令特有的参数。 */
static tnd_u16 admin_cmd(tnd_u8 opcode, tnd_u32 nsid, tnd_u64 prp1, tnd_u32 cdw10) {
    volatile tnd_u8 *cmd = gAsq;                  /* 只有一条命令在飞，用槽 0 */
    for (int i = 0; i < 64; i++) cmd[i] = 0;
    cmd[0] = opcode;
    cmd[2] = (tnd_u8)(gCid & 0xFF);
    cmd[3] = (tnd_u8)(gCid >> 8);
    cmd[4] = (tnd_u8)(nsid);      cmd[5] = (tnd_u8)(nsid >> 8);
    cmd[6] = (tnd_u8)(nsid >> 16); cmd[7] = (tnd_u8)(nsid >> 24);
    for (int i = 0; i < 8; i++) cmd[24 + i] = (tnd_u8)(prp1 >> (8 * i));   /* PRP1 */
    for (int i = 0; i < 4; i++) cmd[40 + i] = (tnd_u8)(cdw10 >> (8 * i));  /* CDW10 */

    gCid++;
    doorbell(gCtx.base, 0, 1);                    /* 提交队列 0：有新命令了 */
    return cq_wait();
}

/* 把定长 ASCII 打出来（IDENTIFY 里的型号/序列号都不带结束符） */
static void puts_fixed(const volatile tnd_u8 *p, int n) {
    int last = n - 1;
    while (last > 0 && p[last] == ' ') last--;
    for (int i = 0; i <= last; i++) {
        tnd_u8 c = p[i];
        tnd_putc((c >= 32 && c < 127) ? (char)c : '.');
    }
}

static int nvme_enable(void) {
    tnd_u32 cc;
    int i;

    cc = rd32(gCtx.base, NVME_CC);
    if (cc & CC_EN) {
        wr32(gCtx.base, NVME_CC, cc & ~CC_EN);
        for (i = 0; i < 1000000; i++) if (!(rd32(gCtx.base, NVME_CSTS) & 1)) break;
        if (rd32(gCtx.base, NVME_CSTS) & 1) { tnd_puts("  [nvme] controller will not disable\n"); return 0; }
    }

    wr32(gCtx.base, NVME_AQA, ((tnd_u32)(QDEPTH - 1) << 16) | (tnd_u32)(QDEPTH - 1));
    wr64(gCtx.base, NVME_ASQ, (tnd_u64)(tnd_size)gAsq);
    wr64(gCtx.base, NVME_ACQ, (tnd_u64)(tnd_size)gAcq);
    tnd_printf("  [nvme] ASQ=%p ACQ=%p  depth %d\n", (tnd_size)gAsq, (tnd_size)gAcq, QDEPTH);

    wr32(gCtx.base, NVME_CC, CC_IOSQES | CC_IOCQES | CC_EN);
    for (i = 0; i < 10000000; i++) if (rd32(gCtx.base, NVME_CSTS) & 1) break;
    if (!(rd32(gCtx.base, NVME_CSTS) & 1)) { tnd_puts("  [nvme] controller will not enable\n"); return 0; }
    tnd_puts("  [nvme] controller enabled, RDY set\n");
    return 1;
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

    if (!nvme_enable()) return 0;

    /* IDENTIFY 控制器（CNS=1）。0x04 起是序列号(20)，0x18 起是型号(40)，
     * 都是定长 ASCII。读到它，就说明**整条队列机制是通的**。 */
    {
        tnd_u16 sc = admin_cmd(ADMIN_IDENTIFY, 0, (tnd_u64)(tnd_size)gId, 1);
        tnd_printf("  [nvme] IDENTIFY status = %x\n", (unsigned)sc);
        if (sc != 0) { tnd_puts("  [nvme] IDENTIFY failed\n"); return &gCtx; }
        tnd_puts("  [nvme] serial: ");   puts_fixed(gId + 4, 20);  tnd_puts("\n");
        tnd_puts("  [nvme] model : ");   puts_fixed(gId + 24, 40); tnd_puts("\n");
        tnd_puts("  [nvme] firmware: "); puts_fixed(gId + 64, 8);  tnd_puts("\n");
        tnd_printf("  [nvme] MDTS = %d\n", (int)gId[77]);
    }

    tnd_puts("  [nvme] I/O queues and namespace reads are the next step.\n");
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
    rc = tnd_api()->drv_register(&gDesc);
    tnd_printf("  drv_register : %d\n", rc);
    return rc;
}
