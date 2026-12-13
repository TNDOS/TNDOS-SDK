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


/* ============================================================================
 * **错误码：把「坏了」分成几种可以区分的情况。**
 *
 * 原来只有 -2/-3/-4 三个数字，屏幕上只有一句 read timed out —— 但「超时」、
 * 「设备报错」、「端口根本没起来」是三件完全不同的事：
 *
 *   超时         设备没回应：线缆、盘不认命令、电源
 *   设备错(TFES) 设备回应了但拒绝：坏扇区、越界、命令不被支持
 *   端口没起来   ST/CR/FRE 没置上：控制器本身或 MMIO 有问题
 *   没有盘       找不到 ATA 端口：模式不对（RAID/IDE）或盘没插
 *
 * 分不开，就只能整机卡死；分得开，上层才能决定是重试、是报错、还是换盘。 */
#define AHCI_E_ARG      (-1)   /* 参数 */
#define AHCI_E_DEV      (-2)   /* 设备报错 (TFES) */
#define AHCI_E_TIMEOUT  (-3)   /* 等不到完成 */
#define AHCI_E_NOTRUN   (-4)   /* 端口没进入运行状态 */
#define AHCI_E_NOPORT   (-5)   /* 没有可用的 ATA 端口 */

static const char *ahci_err_text(int rc) {
    switch (rc) {
    case AHCI_E_ARG:     return "bad argument";
    case AHCI_E_DEV:     return "device error (TFES)";
    case AHCI_E_TIMEOUT: return "timeout -- device did not answer";
    case AHCI_E_NOTRUN:  return "port did not start (ST/CR)";
    case AHCI_E_NOPORT:  return "no ATA port -- wrong SATA mode?";
    default:             return "unknown";
    }
}

typedef struct {
    tnd_u64 abar;
    tnd_u32 cap, pi, vs;
    int     ports;
    int     found;
    int     diskPort;   /* 第一个 ATA 硬盘所在的端口；-1 = 没有 */
    tnd_u64 sectors;    /* IDENTIFY 得到的容量，0 = 未知 */
} AHCI_CTX;

static AHCI_CTX gCtx;

/* ============================================================================
 * 读扇区
 *
 * **我们有个天然优势：没有分页，虚拟地址就是物理地址。** 所以 DMA 缓冲区
 * 直接把指针写进 PRDT 就行，不用做地址翻译 —— 这是"没有内存模型"换来的。
 *
 * 缓冲区都是**静态对齐的**（命令列表 1KB、命令表 128B、FIS 256B），
 * 因为分配器不保证对齐，而控制器要求这些。
 * ==========================================================================*/

#define P_CLB    0x00
#define P_CLBU   0x04
#define P_FB     0x08
#define P_FBU    0x0C
#define P_IS     0x10
#define P_IE     0x14
#define P_CMD    0x18
#define P_TFD    0x20
#define P_CI     0x38

#define CMD_ST   0x0001
#define CMD_FRE  0x0010
#define CMD_FR   0x4000
#define CMD_CR   0x8000

#define GHC_AE   0x80000000u

#define ATA_READ_DMA_EXT 0x25
#define ATA_WRITE_DMA_EXT 0x35
#define ATA_IDENTIFY     0xEC

static void mmio_write(tnd_u64 base, tnd_u32 off, tnd_u32 v) {
    *(volatile tnd_u32 *)(tnd_size)(base + off) = v;
}

/* 对齐要求来自规范：命令列表 1KB、FIS 接收区 256B、命令表 128B */
static volatile tnd_u8 gCmdList[1024]  __attribute__((aligned(1024)));
static volatile tnd_u8 gFis[256]       __attribute__((aligned(256)));
static volatile tnd_u8 gCmdTable[256]  __attribute__((aligned(128)));
static volatile tnd_u8 gBuf[512]       __attribute__((aligned(512)));

static void put16(volatile tnd_u8 *p, tnd_u16 v) { p[0] = (tnd_u8)v; p[1] = (tnd_u8)(v >> 8); }
static void put32(volatile tnd_u8 *p, tnd_u32 v) {
    p[0] = (tnd_u8)v; p[1] = (tnd_u8)(v >> 8); p[2] = (tnd_u8)(v >> 16); p[3] = (tnd_u8)(v >> 24);
}

/* 从端口 p 读 count 个扇区到 buf。返回 0 成功。 */
/* 前置声明：port_read 定义在下面，而 ahci_read 要用它。 */
static int port_rw(int port, tnd_u64 lba, tnd_u16 count, void *buf, int wr);

static TND_ABI int ahci_st_read(void *ctx, tnd_u64 lba, tnd_u32 count, void *buf) {
    (void)ctx;
    if (gCtx.diskPort < 0) return TND_ST_E_NODEV;
    return port_rw(gCtx.diskPort, lba, (tnd_u16)count, buf, 0);
}

static TND_ABI int ahci_st_write(void *ctx, tnd_u64 lba, tnd_u32 count, const void *buf) {
    (void)ctx;
    if (gCtx.diskPort < 0) return TND_ST_E_NODEV;
    return port_rw(gCtx.diskPort, lba, (tnd_u16)count, (void *)buf, 1);
}
static int port_identify(int port, void *buf);

/* 块设备的读回调。**只读，不写** —— 写盘是下一步的事。 */
/* 带上下文的版本：单盘驱动，ctx 用不上，但走同一条新路。 */
/* **IDENTIFY DEVICE：问容量。**
 *
 * 0xEC 返回 512 字节，AHCI 下同样走 PRDT（不是那条 PIO 的老路）。
 * 容量看 word 100..103（LBA48）：低 16 位在 100、高 16 位在 101…
 * 简化：先看 word 60..61（LBA28），为 0 再看 100..103。
 *
 * 不填这个的话块层没法做边界检查（Sectors=0），分区工具也无从知道盘多大。 */
static int port_identify(int port, void *buf) {
    tnd_u64 pr = gCtx.abar + AHCI_PORT + (tnd_u64)port * AHCI_PORT_SZ;
    volatile tnd_u8 *hdr = gCmdList;
    volatile tnd_u8 *cfis = gCmdTable;
    volatile tnd_u8 *prdt = gCmdTable + 128;
    tnd_u32 cmd;
    int i;

    cmd = mmio_read(pr, P_CMD) & ~(CMD_ST | CMD_FRE);
    mmio_write(pr, P_CMD, cmd);
    for (i = 0; i < 100000; i++) if (!(mmio_read(pr, P_CMD) & (CMD_CR | CMD_FR))) break;
    mmio_write(pr, P_IS, 0xFFFFFFFFu);

    for (i = 0; i < 1024; i++) gCmdList[i] = 0;
    for (i = 0; i < 256; i++)  gFis[i] = 0;
    for (i = 0; i < 256; i++)  gCmdTable[i] = 0;

    mmio_write(pr, P_CLB,  (tnd_u32)(tnd_size)gCmdList);
    mmio_write(pr, P_CLBU, 0);
    mmio_write(pr, P_FB,   (tnd_u32)(tnd_size)gFis);
    mmio_write(pr, P_FBU,  0);

    put32(prdt + 0,  (tnd_u32)(tnd_size)buf);
    put32(prdt + 4,  0);
    put32(prdt + 8,  0);
    put32(prdt + 12, 511u);                /* 512 字节 - 1 */

    put16(hdr + 0, 5);
    put16(hdr + 2, 1);
    put32(hdr + 4, 512);
    put32(hdr + 8, (tnd_u32)(tnd_size)gCmdTable);
    put32(hdr + 12, 0);

    cfis[0] = 0x27;
    cfis[1] = 0x80;
    cfis[2] = ATA_IDENTIFY;
    cfis[3] = 0;
    cfis[7] = 0x40;

    mmio_write(pr, P_CMD, mmio_read(pr, P_CMD) | CMD_FRE);
    for (i = 0; i < 100000; i++) if (mmio_read(pr, P_CMD) & CMD_FR) break;
    mmio_write(pr, P_CMD, mmio_read(pr, P_CMD) | CMD_ST);
    for (i = 0; i < 100000; i++) if (mmio_read(pr, P_CMD) & CMD_CR) break;

    mmio_write(pr, P_CI, 1);
    for (i = 0; i < 1000000; i++) {
        if (mmio_read(pr, P_IS) & 0x40000000u) return AHCI_E_DEV;
        if (!(mmio_read(pr, P_CI) & 1)) return 0;
    }
    return -3;
}

static int port_rw(int port, tnd_u64 lba, tnd_u16 count, void *buf, int wr) {
    tnd_u64 pr = gCtx.abar + AHCI_PORT + (tnd_u64)port * AHCI_PORT_SZ;
    volatile tnd_u8 *hdr = gCmdList;          /* 命令头，32 字节 */
    volatile tnd_u8 *cfis = gCmdTable;        /* 命令表前 64 字节是 CFIS */
    volatile tnd_u8 *prdt = gCmdTable + 128;  /* PRDT 从命令表的 128 字节偏移开始 */
    tnd_u32 cmd;
    int i;

    if (count == 0) return AHCI_E_ARG;
    if (gCtx.diskPort < 0) {
        tnd_puts("  [ahci] no ATA port -- check the SATA mode in firmware setup\n");
        return AHCI_E_NOPORT;
    }



    /* --- 1. 停这个端口 --- */
    cmd = mmio_read(pr, P_CMD);
    cmd &= ~(CMD_ST | CMD_FRE);
    mmio_write(pr, P_CMD, cmd);
    /* 等 CR/FR 真的落下 —— 不等就改地址，控制器会用旧的 */
    for (i = 0; i < 100000; i++) {
        if (!(mmio_read(pr, P_CMD) & (CMD_CR | CMD_FR))) break;
    }
    mmio_write(pr, P_IS, 0xFFFFFFFFu);        /* 清中断状态 */

    /* --- 2. 命令列表和 FIS 接收区 --- */
    for (i = 0; i < 1024; i++) gCmdList[i] = 0;
    for (i = 0; i < 256; i++)  gFis[i] = 0;
    for (i = 0; i < 256; i++)  gCmdTable[i] = 0;

    mmio_write(pr, P_CLB,  (tnd_u32)(tnd_size)gCmdList);
    mmio_write(pr, P_CLBU, 0);
    mmio_write(pr, P_FB,   (tnd_u32)(tnd_size)gFis);
    mmio_write(pr, P_FBU,  0);

    /* --- 3. PRDT：一块，指向数据缓冲区。
     *
     * **PRDT 项是 16 字节，DBC 在偏移 0x0C 而不是 0x08**：
     *     0x00 DBA (4) | 0x04 DBAU (4) | 0x08 Reserved (4) | 0x0C DBC (4)
     * 写错一格的话，Reserved 拿到字节数、**DBC 是 0** ——
     * 控制器就搬 0 字节。而 IS 里照样有 DHRS，看起来命令执行过了，
     * 只是数据没动。这就是上一轮读回全 0 的原因。 */
    put32(prdt + 0,  (tnd_u32)(tnd_size)buf);      /* DBA      */
    put32(prdt + 4,  0);                           /* DBAU     */
    put32(prdt + 8,  0);                           /* Reserved */
    put32(prdt + 12, (tnd_u32)(count * 512) - 1);  /* DBC：字节数-1，bit31 才是中断位 */

    /* --- 4. 命令头 --- */
    put16(hdr + 0, 5);                            /* CFL = 5 个 dword（20 字节 FIS） */
    put16(hdr + 2, 1);                            /* PRDTL = 1 项 */
    put32(hdr + 4, (tnd_u32)(count * 512));       /* PRDBC：这次要搬多少字节 */
    put32(hdr + 8, (tnd_u32)(tnd_size)gCmdTable);
    put32(hdr + 12, 0);

    /* --- 5. CFIS：Host to Device，READ DMA EXT --- */
    cfis[0] = 0x27;                 /* FIS 类型 */
    cfis[1] = 0x80;                 /* 命令位（写的话这里还要 |0x80 的位序，读就是它） */
    cfis[2] = wr ? ATA_WRITE_DMA_EXT : ATA_READ_DMA_EXT;
    cfis[3] = 0;                    /* feature */
    cfis[4] = (tnd_u8)(lba);
    cfis[5] = (tnd_u8)(lba >> 8);
    cfis[6] = (tnd_u8)(lba >> 16);
    cfis[7] = 0x40;                 /* device: LBA 模式 */
    cfis[8]  = (tnd_u8)(lba >> 24);
    cfis[9]  = (tnd_u8)(lba >> 32);
    cfis[10] = (tnd_u8)(lba >> 40);
    cfis[12] = (tnd_u8)(count);
    cfis[13] = (tnd_u8)(count >> 8);

    /* --- 6. 起 ---
     * **FRE 和 ST 要分两次写。** 规范要求 ST 置起时 FRE 必须已经是 1，
     * 一次写进去在有些实现上两个位都不生效 —— 症状是 PxCI 写了不置起，
     * 命令压根没发出去，而且没有任何报错。 */
    mmio_write(pr, P_CMD, mmio_read(pr, P_CMD) | CMD_FRE);
    for (i = 0; i < 100000; i++) if (mmio_read(pr, P_CMD) & CMD_FR) break;
    mmio_write(pr, P_CMD, mmio_read(pr, P_CMD) | CMD_ST);
    for (i = 0; i < 100000; i++) if (mmio_read(pr, P_CMD) & CMD_CR) break;

    /* 原来这里每条命令打一行 PxCMD —— 定位问题时有用，但正常工作时会刷满屏。
     * 现在只在**命令没发出去**（CR/FR 没起来）时才报。 */
    if (!(mmio_read(pr, P_CMD) & CMD_CR))
        tnd_printf("  [ahci] port not running after start (CMD=%x)\n",
                   (unsigned)mmio_read(pr, P_CMD));

    /* --- 6.5 把摆好的结构原样打出来。
     * 这类错误**只能靠看字节发现** —— 凭记忆摆结构体，摆错一格看不出来，
     * 但症状会跑到十万八千里外（上一个 bug 就是 DBC 写进了 Reserved）。 --- */
    /* --- 7. 发命令，等它完成 --- */
    mmio_write(pr, P_CI, 1);                      /* 端口 0 的命令槽 */

    /* **先等它被置起，再等它清掉。**
     * 控制器要几个周期才会把这一位读回 1；直接等它清零的话，第一次读就是 0，
     * 循环立刻退出 —— 命令根本没发出去，而且**看起来一切正常**，
     * 缓冲区里是清零过的东西（第一次就是这么错的：LBA 0 读出来全是 0）。 */
    for (i = 0; i < 100000; i++) {
        if (mmio_read(pr, P_CI) & 1) break;
    }
    if (i >= 100000) {
        tnd_printf("  [ahci] command did not complete (CI=%x CMD=%x TFD=%x IS=%x)\n",
                   (unsigned)mmio_read(pr, P_CI), (unsigned)mmio_read(pr, P_CMD),
                   (unsigned)mmio_read(pr, P_TFD), (unsigned)mmio_read(pr, P_IS));
        return AHCI_E_NOTRUN;
    }

    for (i = 0; i < 1000000; i++) {
        tnd_u32 is = mmio_read(pr, P_IS);
        if (is & 0x40000000u) {                   /* TFES：任务文件错误 */
            tnd_printf("  [ahci] read failed, IS=%x TFD=%x\n",
                       (unsigned)is, (unsigned)mmio_read(pr, P_TFD));
            return AHCI_E_DEV;
        }
        if (!(mmio_read(pr, P_CI) & 1)) break;    /* 命令位清了 = 干完了 */
    }
    if (i >= 1000000) { tnd_puts("  [ahci] timeout: no completion\n"); return AHCI_E_TIMEOUT; }

    return 0;
}

static int probe(const TND_DEVICE *dev) {
    /* **认子类 0x0106（SATA），不是整个存储类。**
     * 只看 TND_DRV_BLOCK 的话 NVMe（0x0108）也会被认领 —— 那个设备没有
     * BAR5，attach 会失败。看起来"能用"，但那是碰巧，不是正确：
     * 它会给日志里留一句莫名其妙的 attach 失败。 */
    return dev->Type == TND_DRV_BLOCK && (dev->Class >> 8) == 0x0106;
}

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

    gCtx.diskPort = -1;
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
        if ((ssts & 0x0F) != 0x03) continue;
        gCtx.found++;

        /* **只挑 ATA 硬盘。**
         *
         * 0x00000101 = ATA 设备；0xEB140101 = ATAPI（光驱）；0xC33C0101 = SATA 桥。
         * 原来不判签名、直接拿端口 0 去读 —— 而 QEMU/真机上端口 0 未必是硬盘，
         * 很可能是个光驱：于是 READ DMA EXT 发给 ATAPI，永远等不到完成，
         * 屏幕上一句 read timed out。**这不是超时，是问错了设备。** */
        if (sig == 0x00000101u && gCtx.diskPort < 0) gCtx.diskPort = p;
    }

    tnd_printf("  [ahci] %d device(s) present\n", gCtx.found);

    /* --- 使能 AHCI --- */
    mmio_write(gCtx.abar, AHCI_GHC, mmio_read(gCtx.abar, AHCI_GHC) | GHC_AE);

    /* --- 读 LBA 2048 试试 ---
     * **这个盘就是正在跑的这个系统**（ESP 挂在 SATA 口 0 上）。
     *
     * 注意是 2048 不是 0：esp.img 前面 1 MiB 是空的，文件系统从
     * **字节 1048576 = LBA 2048** 开始（EB 3C 90 MSDOS5.0）。
     * 一开始读 LBA 0 拿到全 0，我以为是驱动坏了 —— 其实是问错了地方：
     * **LBA 0 本来就全是 0。** 教训：拿不到预期数据时，
     * 先确认"那里到底该有什么"。 */
    if (gCtx.diskPort < 0) {
        tnd_puts("  [ahci] no ATA disk on any port -- nothing to register\n");
        return &gCtx;
    }

    if (port_rw(gCtx.diskPort, 2048, 1, (void *)gBuf, 0) == 0) {
        tnd_puts("  [ahci] LBA 2048 =");
        for (int i = 0; i < 16; i++) tnd_printf(" %x", (unsigned)gBuf[i]);
        tnd_puts("\n");

        if (gBuf[0] == 0xEB && gBuf[2] == 0x90) {
            tnd_puts("  [ahci] ** that is a FAT boot sector -- read straight off the disk **\n");
            /* 没有 %.8s，逐字符打 —— OEM 名正好 8 个字符，不带结束符 */
            tnd_puts("  [ahci] OEM: ");
            for (int k = 0; k < 8; k++) {
                tnd_u8 c = gBuf[3 + k];
                tnd_putc((c >= 32 && c < 127) ? (char)c : '.');
            }
            tnd_puts("\n");
        } else {
            tnd_puts("  [ahci] not a FAT boot sector (unexpected)\n");
        }
    }

    /* ---------------------------------------------------------------
     * **把「读扇区」交给内核。**
     *
     * 这一句是 DIR 能在 ExitBootServices 之后继续工作的前提：
     * 在那之前内核的文件系统一直走固件的 SimpleFileSystem，退出后就没。
     * 内核那边有 blk 层接住这个回调，fat 层在它上面挂 FAT16。
     *
     * 驱动只管读扇区，**不管文件系统** —— 谁换谁都不影响对方。
     * --------------------------------------------------------------- */
    {
        /* **走存储接口，不再直接碰块设备表。**
         * AHCI 是最简单的后端（单盘、单命名空间），用它验证接口够不够用：
         * 如果它都要特殊处理，说明接口设计错了。 */
        static TND_STORAGE st;
        int rc;
        st.StructSize = sizeof(TND_STORAGE);
        st.Name       = "AHCI0";
        st.Ctx        = &gCtx;
        st.Sectors    = 0;
        st.SectorSize = 512;
        st.Read       = ahci_st_read;
        st.Write      = ahci_st_write;
        st.Recover    = 0;

        /* **容量必须在注册前问出来。** 原来这段随旧块一起被我删了，
         * 结果 st.Sectors 一直是 0（块层就不做越界检查了）。 */
        {
            static tnd_u8 idbuf[512];
            tnd_u32 w;
            tnd_u64 cap48 = 0, cap28 = 0;
            if (port_identify(gCtx.diskPort, idbuf) == 0) {
                for (w = 0; w < 4; w++)
                    cap48 |= (tnd_u64)((tnd_u32)idbuf[200 + w * 2] |
                                       ((tnd_u32)idbuf[200 + w * 2 + 1] << 8)) << (16 * w);
                cap28 = (tnd_u64)((tnd_u32)idbuf[120] | ((tnd_u32)idbuf[121] << 8)) |
                        ((tnd_u64)((tnd_u32)idbuf[122] | ((tnd_u32)idbuf[123] << 8)) << 16);
                if (cap48 == 0) cap48 = cap28;
                gCtx.sectors = cap48;
                tnd_printf("  [ahci] capacity: %u sectors\n", (unsigned)cap48);
            }
        }
        st.Sectors = gCtx.sectors;

        rc = tnd_api()->storage_register(&st);
        tnd_printf("  [ahci] storage_register : %d (%s)\n", rc, ahci_err_text(rc));
        if (rc == 0)
            tnd_puts("  [ahci] ** registered through the storage interface **\n");
    }

    tnd_printf("  [ahci] using port %d as the disk\n", gCtx.diskPort);
    tnd_puts("  [ahci] writing is not implemented yet.\n");
    return &gCtx;
}

static void detach(void *ctx) { (void)ctx; }

static const TND_DRIVER_DESC gDesc = {
    sizeof(TND_DRIVER_DESC),
    TND_DRV_BLOCK,
    "AHCI",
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
    tnd_puts("   AHCI -- talk to the SATA controller directly\r\n");
    tnd_puts("  ================================================\r\n");
    rc = tnd_api()->drv_register(&gDesc);
    tnd_printf("  drv_register : %d\n", rc);
    return rc;
}
