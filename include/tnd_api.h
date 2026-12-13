/* ============================================================================
 * TNDDOS -- TNX 程序能用的内核 API（v2）
 *
 * v1 只有 puts/alloc/free/ticks —— 那个规模什么都写不了，连 MORE 都不行
 * （它要读文件，而表里没有文件 API）。v2 把 DOS 的骨架补上：
 *
 *   句柄模型（fd 0/1/2）   ->  重定向、管道、工具组合
 *   文件 API               ->  真能读写
 *   目录遍历               ->  TREE / XCOPY / DELTREE
 *   参数与环境             ->  工具有输入
 *
 * ---------------------------------------------------------------------------
 * 两个和"调用约定"同一级别的坑，写在这里免得再踩：
 *
 * ① ABI 是 System V，不是 MS ABI。
 *    内核用 sysv_abi 适配（见下面的 TND_ABI）。
 *
 * ② **这个头文件里一个 long 都不能有。**
 *    x86_64-unknown-none 是 SysV 模型，long = 8 字节；
 *    内核的 x86_64-pc-windows-msvc 目标，long = 4 字节。
 *    同一个结构体在两边尺寸不同 —— 比调用约定还阴，因为结构体偏移会整体错位。
 *    所以全部用定宽类型：tnd_u32 / tnd_u64 / tnd_i64。
 * ---------------------------------------------------------------------------
 *
 * 零依赖：内核和 TNX 程序都包含本文件，所以只用朴素 C 类型。
 * ==========================================================================*/
#ifndef TND_API_H
#define TND_API_H

typedef unsigned int       tnd_u32;
typedef unsigned short     tnd_u16;
typedef unsigned char      tnd_u8;
typedef unsigned long long tnd_u64;
typedef long long          tnd_i64;
typedef unsigned long long tnd_size;

#if defined(_MSC_VER)
#  define TND_ABI __attribute__((sysv_abi))
#else
#  define TND_ABI
#endif

#define TND_API_VERSION 0x00020F00u   /* v2.15：加 storage_register（存储后端接口） */

/* ============================================================================
 * **存储后端接口（v2.15）。**
 *
 * 驱动只交「一个可读写的扇区区间」：Read / Write / Sectors。名字查重、只读、
 * 容量未知、越界检查都由内核的块设备层做 —— 不让每个驱动重写一遍。
 *
 * 这一层的用途是「同一块盘有多种走法」：NVMe namespace、RAID 卷、分区、
 * 测试桩。接口之上不许出现具体控制器名词。 */
typedef struct TND_STORAGE {
    tnd_u32     StructSize;
    const char *Name;          /* "NVME0" / "RAID0"；重名会被拒绝 */
    void       *Ctx;           /* 这个设备的私有状态，读写时原样传回 */
    tnd_u64     Sectors;       /* 0 = 未知 */
    tnd_u32     SectorSize;    /* 只接受 512 */

    /* 0 = 成功；负值见下面的 TND_ST_E_*。 */
    int (*TND_ABI Read) (void *ctx, tnd_u64 lba, tnd_u32 count, void *buf);
    int (*TND_ABI Write)(void *ctx, tnd_u64 lba, tnd_u32 count, const void *buf);

    /* 可选：出错后复位并允许重试一次。返回 0 = 可以重试。 */
    int (*TND_ABI Recover)(void *ctx);
} TND_STORAGE;

/* 与块设备层同一套错误码，不另立门户。 */
#define TND_ST_E_ARG     (-1)
#define TND_ST_E_RANGE   (-2)
#define TND_ST_E_IO      (-3)
#define TND_ST_E_RO      (-4)
#define TND_ST_E_TIMEOUT (-5)
#define TND_ST_E_STATE   (-6)
#define TND_ST_E_NODEV   (-7)

/* 阶段能力位 —— 程序用 caps() 查，而不是靠文档判断自己该在哪一阶段跑。
 *
 * 这是**对外契约**的一部分：新增一位是次版本，改语义是主版本。 */
/* tnx_devices() 的返回值之一：**这是 APP，不是驱动，把我释放掉。**
 *
 * 和 PE 头里那句「这不是 Windows 程序」是同一个道理：先由程序自己说清楚，
 * 再说「你可以把我丢掉了」。SDK 的缺省实现会打一行说明并返回这个值（-1，
 * 也就是全 1），内核看到它就释放这条记录 —— 不认领、阶段 B 也不运行。
 *
 * 反过来：**写了自定义 tnx_devices() 的，就是驱动。** */
#define TND_CLAIM_NOT_A_DRIVER  (-1)

#define TND_CAP_FW_FS     0x0001u   /* 固件文件系统还活着（阶段 A） */
#define TND_CAP_FW_POOL   0x0002u   /* 固件内存池可用（阶段 A） */
#define TND_CAP_FB        0x0004u   /* 自己的帧缓冲控制台（两阶段都有） */
#define TND_CAP_BLK       0x0008u   /* 自己的块设备（阶段 B） */
#define TND_CAP_HANDOFF   0x0010u   /* 交接区可用（两阶段都有） */

/* 光标。UEFI 只能显隐，**不能设形状** —— 所以 DOS 的"下划线/整块"
 * 没法照搬，固件给什么形状就是什么形状。
 * 想要整块只能自己用反白画（EDIT 的覆盖模式就是这么做的）。 */

/* ------------------------------------------------------------ 颜色
 * UEFI 的 EFI_TEXT_ATTR(fg, bg) 就是 fg | (bg << 4) —— 和 DOS 的 VGA
 * 属性字节**恰好一模一样**（连调色板的顺序都一样）。
 * 所以下面这些 DOS 常量可以原样用，不需要任何翻译层。 */
#define TND_BLACK         0
#define TND_BLUE          1
#define TND_GREEN         2
#define TND_CYAN          3
#define TND_RED           4
#define TND_MAGENTA       5
#define TND_BROWN         6
#define TND_LIGHTGRAY     7
#define TND_DARKGRAY      8
#define TND_LIGHTBLUE     9
#define TND_LIGHTGREEN   10
#define TND_LIGHTCYAN    11
#define TND_LIGHTRED     12
#define TND_LIGHTMAGENTA 13
#define TND_YELLOW       14
#define TND_WHITE        15

#define TND_ATTR(fg, bg) ((int)(fg) | ((int)(bg) << 4))

/* ------------------------------------------------------------ 屏幕与键盘
 * v2.0 只有控制台输出 —— 那写不了全屏程序。EDIT 一上手就暴露了：
 * 没有 cls/gotoxy，光标没法定位；读键也拿不到方向键（扫描码被丢掉了）。 */
#define TND_KEY(c)   ((int)((c) & 0xFFFF))
#define TND_SCAN(c)  ((int)(((c) >> 16) & 0xFFFF))

/* UEFI 的扫描码（EFI_INPUT_KEY.ScanCode），直接沿用 */
#define TND_S_UP      0x01
#define TND_S_DOWN    0x02
#define TND_S_RIGHT   0x03
#define TND_S_LEFT    0x04
#define TND_S_HOME    0x05
#define TND_S_END     0x06
#define TND_S_INSERT  0x07
#define TND_S_DELETE  0x08
#define TND_S_PGUP    0x09
#define TND_S_PGDN    0x0A
#define TND_S_ESC     0x17

/* ------------------------------------------------------------------ 句柄 */
#define TND_STDIN   0
#define TND_STDOUT  1
#define TND_STDERR  2

/* open 的 flags */
#define TND_O_RDONLY  0x0001
#define TND_O_WRONLY  0x0002
#define TND_O_RDWR    0x0003
#define TND_O_CREATE  0x0010
#define TND_O_TRUNC   0x0020

/* seek 的 whence */
#define TND_SEEK_SET  0
#define TND_SEEK_CUR  1
#define TND_SEEK_END  2

/* stat 的 Attr 位 */
#define TND_ATTR_DIR     0x0001
#define TND_ATTR_RDONLY  0x0002

#define TND_NAME_MAX     64
#define TND_PATH_MAX     256

typedef struct {
    tnd_u32 Size;
    tnd_u32 Attr;
    tnd_u32 Year;
    tnd_u32 Month;
    tnd_u32 Day;
    tnd_u32 Hour;
    tnd_u32 Minute;
    tnd_u32 Reserved;
} TND_STAT;

typedef struct {
    char    Name[TND_NAME_MAX];
    tnd_u32 Size;
    tnd_u32 Attr;
    tnd_u32 Reserved;
} TND_FIND;

/* --------------------------------------------------- 批量原语用的类型（v2.4）
 * 对照 Win32 控制台的 CHAR_INFO：一个格子 = 字符 + 属性。 */
typedef struct {
    tnd_u32 Ch;      /* 字符。现在只用低 8 位（CP437）；宽字符是下一步 */
    tnd_u32 Attr;    /* TND_ATTR(fg, bg) */
} TND_CELL;

/* 屏幕状态一次拿全 —— 对照 GetConsoleScreenBufferInfo。
 * 分开问 cols/rows/getattr/getxy 要四次调用，每次重画都问一遍太浪费。 */
typedef struct {
    tnd_u32 StructSize;
    int     X, Y;            /* 光标所在格 */
    int     Cols, Rows;      /* 网格 */
    int     Attr;            /* 当前属性 */
    int     CursorVisible;
    tnd_u32 Reserved;
} TND_SCREEN;

/* ------------------------------------------------------------------ 驱动（v2.5）
 *
 * 驱动和程序是**同一件事**：都是 TNX 程序，都从 tnx_main 进。
 * 区别只在驱动会调 drv_register 登记自己，然后**留着不走**。
 *
 * 为什么不做成另一种文件类型：那要动 TNX 格式。
 * **能用入口说清的事，不动格式** —— 和包管理器那次是同一个教训。
 *
 * 驱动住在 0x2000000 那个窗口（见 tnd.h 的 TNX_DRIVER_BASE），**常驻**：
 * 程序加载时只清自己的窗口，碰不到它。这就是多窗口的全部意义。
 */

/* 驱动类型 */
#define TND_DRV_DISPLAY 1
#define TND_DRV_INPUT   2
#define TND_DRV_BLOCK   3
#define TND_DRV_BUS     4    /* 总线，产出设备交给别的驱动 */

/* 设备描述。**现在是扁平的，没有设备树** —— 总线驱动的产物就是这些东西。 */
/* ------------------------------------------------ 块设备（v2.7）
 *
 * 一个块设备就是"能按扇区读的一大片存储"。内核的 FAT 挂在它上面。
 * **驱动只管读扇区，不管文件系统** —— 那两层分开，谁换谁都不影响对方。
 */
typedef struct {
    tnd_u32     StructSize;
    const char *Name;          /* "AHCI0" / "NVME0" —— 重名会被拒绝 */
    tnd_u32     SectorSize;    /* 512 */
    tnd_u32     Reserved;
    tnd_u64     Sectors;       /* 总扇区数；0 = 未知 */
    /* 从 lba 起读 count 个扇区到 buf。返回 0 = 成功。 */
    int (*TND_ABI Read)(tnd_u64 lba, tnd_u32 count, void *buf);
    /* 写（v2.8）。**可以为 NULL** —— 只读设备就这么留空，blk_write 会返回 -4。
     * 文件系统看到的是"这块盘不能写"，而不是"写失败了"—— 这两件事不一样。 */
    int (*TND_ABI Write)(tnd_u64 lba, tnd_u32 count, const void *buf);

    /* --- 设备上下文（v2.13 追加）
     *
     * **驱动自己的那一份状态，原样传回来。** 一个驱动绑两块盘时，两块盘的
     * Read 是同一个函数指针，它必须知道「这次是哪块盘」。
     *
     * 原来这件事靠内核的一个全局（blk_ctx()）+ 驱动去问 —— 那个做法不可重入，
     * 而且换盘时全局和驱动状态谁先谁后全靠调用顺序（踩过两次）。
     *
     * 现在：注册时把 Ctx 填好，内核对这个设备的每次读写都把它传进来。
     * **ReadCtx/WriteCtx 非空时优先用它们**，Read/Write 只作为过渡保留。 */
    void *Ctx;
    int (*TND_ABI ReadCtx)(void *ctx, tnd_u64 lba, tnd_u32 count, void *buf);
    int (*TND_ABI WriteCtx)(void *ctx, tnd_u64 lba, tnd_u32 count, const void *buf);
} TND_BLOCK;

typedef struct {
    tnd_u32 StructSize;
    tnd_u32 Type;
    tnd_u32 Unit;          /* 同类里第几个，从 0 起 */
    tnd_u32 Flags;
    tnd_u64 Base;          /* 简要基址：内置设备是端口号；PCI 设备等于 Bar[0] */
    tnd_u64 Size;
    /* PCI 的六个 BAR。**不能只看 BAR0** —— AHCI 的寄存器基址是 BAR5，
     * 显卡的线性帧缓冲常常是 BAR0，网卡又各不一样。Base 保留是给
     * 内置设备（8042 那种只有端口号的）用的。 */
    tnd_u64 Bar[6];
    tnd_u32 Irq;           /* **现在恒为 0** —— 没有 IDT，位置先留着 */
    tnd_u32 Vendor;
    tnd_u32 Device;
    tnd_u32 Class;         /* PCI 类代码（高 24 位有意义），非 PCI 设备为 0 */
    char    Name[16];      /* 给人看：VGA / PS2 / AHCI */

    /* --- v2.6：PCI 的 bus / dev / fun
     * 驱动可以用它调 tnd_pci_own 把设备从**固件的驱动**手里摘下来。
     * 非 PCI 设备（内置的 8042 那种）全为 0。 */
    tnd_u32 Bus, Dev, Fun;
} TND_DEVICE;

/* 驱动描述 —— 驱动填好交给 drv_register。
 *
 * probe / attach / detach 的形状借自 EDK II 的 DriverBinding，但那套形状是对的，
 * 不是巧合。差别：我们暂时不做 RemainingDevicePath（没有设备树）。
 *
 * **状态不要放全局变量** —— 一个驱动可能绑多个设备（两块显卡、两个串口）。
 * attach 返回的那个指针是**绑定实例**，每个设备一份，状态挂在它上面。 */
typedef struct TND_DRIVER_DESC {
    tnd_u32      StructSize;
    tnd_u32      Type;
    const char  *Name;
    int  (*TND_ABI probe)(const TND_DEVICE *dev);    /* 这个设备你要不要 */
    void *(*TND_ABI attach)(const TND_DEVICE *dev);  /* 要了就初始化，返回实例 */
    void (*TND_ABI detach)(void *ctx);               /* 放开。暂时没人调 */
} TND_DRIVER_DESC;

/* ------------------------------------------------------------------ 输入后端（v2.5）
 *
 * 和 TND_CONSOLE 一个路数：**上层只问「当前后端」**，不问固件。
 * 现在只有固件的 ConIn；PS/2 驱动注册一个之后就优先用它 ——
 * 那就是「键盘不再依赖固件」的那一步。
 *
 * **驱动返回之后这个后端依然有效** —— 它住在驱动窗口，加载程序时不清零。
 * 这是多窗口那个改动的直接收益。 */
typedef struct {
    tnd_u32     StructSize;
    const char *Name;
    /* 取一个键。0 = 现在没有；非 0 = (扫描码 << 16) | UnicodeChar ——
     * 和固件 EFI_INPUT_KEY 的拼法一致，上层不用分两种情况。
     * 拿不到字形时 UnicodeChar 可以是 0（方向键）。 */
    int (*TND_ABI GetKey)(void);
} TND_INPUT;

/* ------------------------------------------------------------------ API 表 */
typedef struct {
    tnd_u32 StructSize;
    tnd_u32 Version;

    /* --- 控制台快捷方式（等价于写 fd 1） --- */
    void (*TND_ABI puts)(const char *s);
    void (*TND_ABI putc)(int c);
    void (*TND_ABI putu)(tnd_u64 v);
    void (*TND_ABI putx)(tnd_u64 v);

    /* --- 程序环境 --- */
    int         (*TND_ABI argc)(void);
    const char *(*TND_ABI argv)(int i);
    const char *(*TND_ABI env)(const char *name);

    /* --- 句柄 I/O --- */
    int    (*TND_ABI open)(const char *path, int flags);
    int    (*TND_ABI close)(int fd);
    tnd_i64 (*TND_ABI read)(int fd, void *buf, tnd_i64 count);
    tnd_i64 (*TND_ABI write)(int fd, const void *buf, tnd_i64 count);
    tnd_i64 (*TND_ABI seek)(int fd, tnd_i64 offset, int whence);

    /* --- 文件系统 --- */
    int (*TND_ABI unlink)(const char *path);
    int (*TND_ABI mkdir)(const char *path);
    int (*TND_ABI rmdir)(const char *path);
    int (*TND_ABI rename)(const char *from, const char *to);
    int (*TND_ABI stat)(const char *path, TND_STAT *st);

    /* --- 目录遍历（DOS 式 findfirst/findnext） --- */
    int (*TND_ABI findfirst)(const char *pattern, TND_FIND *out);
    int (*TND_ABI findnext)(int fh, TND_FIND *out);
    int (*TND_ABI findclose)(int fh);

    /* --- 内存 / 时间 --- */
    void    *(*TND_ABI alloc)(tnd_size n);
    void     (*TND_ABI free)(void *p);
    tnd_u64  (*TND_ABI ticks)(void);

    /* --- 屏幕与键盘（v2.1 追加）
     * 一律加在**表尾** —— StructSize 让老程序能安全地不认识新字段。 */
    void (*TND_ABI cls)(void);
    void (*TND_ABI gotoxy)(int x, int y);
    int  (*TND_ABI getkey)(void);   /* 阻塞。返回 (扫描码 << 16) | UnicodeChar */
    int  (*TND_ABI cols)(void);
    int  (*TND_ABI rows)(void);

    /* --- 颜色（v2.2 追加）--- */
    void (*TND_ABI setattr)(int attr);   /* TND_ATTR(fg, bg) */
    int  (*TND_ABI getattr)(void);

    /* --- 光标（v2.3 追加）--- */
    void (*TND_ABI cursor)(int visible);

    /* --- 批量原语（v2.4 追加）
     * 对照 Win32 控制台：WriteConsoleOutput / FillConsoleOutputCharacter /
     * ScrollConsoleScreenBuffer / GetConsoleScreenBufferInfo。
     * microsoft/edit 用的就是那一套（windows-sys 的 Win32_System_Console）。
     *
     * 为什么必须有：EDIT 这类程序每次重画几百个格子。逐格 gotoxy + putc
     * 光是调用开销就吃掉一切 —— 这不是"高级功能"，是性能底线。
     *
     * 坐标一律相对屏幕左上角，越界部分自动裁掉，不报错。 */
    void (*TND_ABI writecells)(int x, int y, int w, int h, const TND_CELL *cells, int stride);
    void (*TND_ABI fill)      (int x, int y, int w, int h, int ch, int attr);
    void (*TND_ABI scroll)    (int x, int y, int w, int h, int dy, int ch, int attr);
    void (*TND_ABI screen)    (TND_SCREEN *out);   /* 返回 StructSize 填充后的状态 */

    /* --- 驱动（v2.5 追加）
     * 驱动调它登记自己。返回 0 成功；名字重复也返回失败 ——
     * **不静默覆盖**，覆盖是 bug 的温床。 */
    int  (*TND_ABI drv_register)(const TND_DRIVER_DESC *desc);

    /* --- 输入后端（v2.5）
     * 注册一个输入后端。**上层从此不再直连固件 ConIn。** */
    int  (*TND_ABI in_register)(const TND_INPUT *in);

    /* --- PCI 设备归属（v2.6）
     * 把「bus:dev.fun」这个 PCI 设备**从固件的驱动手里摘下来**
     * （DisconnectController）。返回被摘掉的驱动个数；
     * 0 表示没找到那个设备，<0 表示内核这边出错。
     *
     * 为什么需要：Boot Services 还活着时固件的驱动仍然拥有设备，两边抢同一个
     * 硬件。**PS/2 输入接管和 USB 都被这件事挡住过。**
     *
     * **只对自己那个设备调** —— GOP 挂在 00:01.0 上，摘了它屏幕就黑。 */
    int  (*TND_ABI pci_own)(int bus, int dev, int fun);

    /* --- 块设备（v2.7）
     * 驱动把「读扇区」交出来，内核的文件系统就能在它上面挂 FAT。
     *
     * **这是 ExitBootServices 之后还能 DIR 的前提** —— 在那之前文件系统一直
     * 是固件的 SimpleFileSystem，退出之后它就没了。
     *
     * Read(lba, count, buf)：从 lba 起读 count 个 512 字节扇区到 buf，
     * 返回 0 表示成功。**扇区大小现在恒为 512**，所有驱动都一样。
     * 名字重复返回失败（不静默覆盖）。 */
    /* 块设备只由**驱动**通过 blk_register 交上来；文件系统在内核里，
 * 所以 blk_write 不需要出现在 API 表里 —— 那是内核内部的事。 */
    int  (*TND_ABI blk_register)(const TND_BLOCK *b);

    /* **存储后端注册（v2.15）。**
     *
     * 和 blk_register 的区别：这一层只要求「读/写/容量」，不要求驱动知道
     * 块设备表、名字查重、只读标志这些边界。内核负责把它们变成块设备。
     *
     * 为什么要两条路并存：blk_register 是已经能用的老路，storage_register 是
     * 给「同一块盘有多种走法」（namespace / 阵列卷 / 测试桩）准备的。
     * 驱动可以先用后者，行为与前者一致。 */
    int  (*TND_ABI storage_register)(const TND_STORAGE *st);

    
    /* --- 分区（v2.10 追加）
     *
     * **分区就是一块子块设备。** 它把读写转发给父设备、加上起始偏移 ——
     * 于是文件系统完全不需要知道「分区表」是什么东西：它只挂块设备，
     * 挂不上的自然不是 FAT。
     *
     * 这样职责才分得干净：
     *   驱动（NVME/AHCI）  只报「我扫到一块盘」
     *   DP.TNX            读 MBR/GPT，用这个函数切出分区
     *   fat.c             挂载每一个块设备
     *
     * parent 是父设备的块设备号，lba 相对父设备。返回新块设备号，<0 失败。 */
    int  (*TND_ABI blk_part)(int parent, tnd_u64 lba, tnd_u64 sectors, const char *name);

    /* --- 块设备读写（v2.10 追加）
     *
     * **给 DP.TNX 这类工具用的。** 分区表解析本来就不该在文件系统里 ——
     * 那是个独立的活：读扇区、看懂 MBR/GPT、把分区登记出去。
     *
     * 这四个就是它需要的全部：有多少块设备、每块多大、怎么读写扇区。
     * 返回值约定和内核内部一致：0 成功，<0 失败。 */
    int     (*TND_ABI blk_count)(void);
    tnd_u64 (*TND_ABI blk_sectors)(int idx);
    int     (*TND_ABI blk_read)(int idx, tnd_u64 lba, tnd_u32 count, void *buf);
    int     (*TND_ABI blk_write)(int idx, tnd_u64 lba, tnd_u32 count, const void *buf);

    /* --- 交接区（v2.11 追加）
     *
     * **跨 exitboot 的唯一合法载体。** 边界之前 put，边界之后 get；
     * 它只接受 POD 数据，不接受指针 —— 引用别处必须用相对本块的偏移。
     *
     * 为什么需要：边界之后固件的内存池全部作废，驱动想把自己已经配好的
     * 东西（帧缓冲参数、控制器状态）带过去，只能放在我们自己拥有的内存里。
     *
     * put 的语义：同名槽位已存在就**失败**，不覆盖 —— 覆盖是 bug 的温床。
     * 返回值：0 成功，<0 失败（表满 / 重名 / 越界）。 */
    int (*TND_ABI handoff_put)(const char *tag, const void *src, tnd_u32 len);

    /* get：把槽位内容拷到 dst。slot 给第几个同名槽（通常 0）。
     * 返回值：>=0 表示拿到的字节数，<0 表示没有。 */
    int (*TND_ABI handoff_get)(const char *tag, void *dst, tnd_u32 cap);

    /* --- 阶段能力（v2.11 追加）
     *
     * 程序按它决定自己能不能跑，**而不是靠文档约定**。
     * 每一位对应一种「只在某一阶段存在」的东西，见 TND_CAP_*。
     * 返回位掩码；0 表示什么都没有（基本不可能）。 */
    tnd_u32 (*TND_ABI caps)(void);

    /* --- 固件入口（v2.12 追加）
     *
     * **阶段 A 才非 0。** 驱动在 tnx_devices() 里可以直接用标准 UEFI 协议：
     * BlockIO、DiskIO、DevicePath、PCI IO —— 不必等内核替它包一层。
     *
     * 为什么这么做：分区表、磁盘几何、设备路径这些东西本来就是固件解析好
     * 放在那儿的。内核再包一套「盘/分区列表」，等于把同一件事实现第三遍。
     * 给表，让驱动按 UEFI 的方式自己做。
     *
     * **只能在阶段 A 用。** exitboot 之后这两个都返回 0 —— 那时固件已经
     * 不在位，拿到的指针全是野的。 */
    const void *(*TND_ABI fw_table)(void);        /* EFI_SYSTEM_TABLE* 或 0 */
    void       *(*TND_ABI fw_image_handle)(void); /* 内核的 EFI_HANDLE 或 0 */

} TND_API_TABLE;

#endif /* TND_API_H */