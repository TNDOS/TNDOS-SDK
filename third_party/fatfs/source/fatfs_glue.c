/* ============================================================================
 * FatFs 与 TNDDOS 的接合层
 *
 * FatFs 只需要五个回调：disk_status / disk_initialize / disk_read /
 * disk_write / disk_ioctl。这里把它们接到内核的 blk 层。
 *
 * **故意不 include "tnd.h"。** 那个头会把 efi.h 拉进来，而 efi.h 里的
 * `typedef void VOID` 和 Windows SDK 的 `#define VOID void` 撞名 ——
 * 编译错误看起来完全和 FatFs 无关。这一层其实只需要几个函数声明，
 * 自己写出来比拉一大堆头干净得多。
 *
 * **只读。** disk_write 直接返回 RES_WRPRT —— 写盘是后面单独一步。
 * ==========================================================================*/
#include "ff.h"
#include "diskio.h"

/* 内核 blk 层的三个函数（签名见 tnd.h / tnd_api.h） */
extern int  blk_count(void);
extern int  blk_read(int idx, unsigned long long lba, unsigned int count, void *buf);
extern int  blk_write(int idx, unsigned long long lba, unsigned int count, const void *buf);
extern void *t_memcpy(void *d, const void *s, unsigned long long n);

/* ============================================================================
 * **卷起点：FatFs 挂的是"驱动器"，而我们要挂的是分区。**
 *
 * FatFs 的 disk_read 收到的是**卷内相对扇区号**（0 = 引导扇区）。
 * 而真实盘上，ESP 在 GPT 的某个分区里，起点不是 0。
 *
 * FatFs 有个 FF_MULTI_PARTITION 能按分区挂，但那个只认 MBR —— GTP 盘上
 * 它看到的是一张保护性 MBR（类型 0xEE），用不了。
 *
 * 所以这里走另一条：**由 fat.c 自己用 GPT/MBR 解析找到卷起点**，
 * 记在下面这个变量里，disk_read 把它加回去。职责很干净：
 *   fat.c     负责"卷在哪"（GPT/MBR/探测）
 *   这一层    负责"卷内偏移 -> 物理 LBA"
 * ==========================================================================*/
unsigned long long gFatVolBase = 0;

/* 一个物理驱动器对应一个已注册的块设备 */
static int drive_to_blk(BYTE pdrv) {
    if ((int)pdrv >= blk_count()) return -1;
    return (int)pdrv;
}

DSTATUS disk_status(BYTE pdrv) {
    return (drive_to_blk(pdrv) < 0) ? STA_NOINIT : 0;
}

DSTATUS disk_initialize(BYTE pdrv) {
    return (drive_to_blk(pdrv) < 0) ? STA_NOINIT : 0;
}

DRESULT disk_read(BYTE pdrv, BYTE *buff, LBA_t sector, UINT count) {
    int b = drive_to_blk(pdrv);
    if (b < 0) return RES_PARERR;
    if (blk_read(b, gFatVolBase + (unsigned long long)sector,
                 (unsigned int)count, buff) != 0) return RES_ERROR;
    return RES_OK;
}

DRESULT disk_write(BYTE pdrv, const BYTE *buff, LBA_t sector, UINT count) {
    int b = drive_to_blk(pdrv);
    if (b < 0) return RES_PARERR;
    if (blk_write(b, gFatVolBase + (unsigned long long)sector,
                  (unsigned int)count, buff) != 0) return RES_ERROR;
    return RES_OK;
}

DRESULT disk_ioctl(BYTE pdrv, BYTE cmd, void *buff) {
    (void)pdrv;
    switch (cmd) {
    case CTRL_SYNC:
        return RES_OK;
    case GET_SECTOR_SIZE:
        *(WORD *)buff = 512;
        return RES_OK;
    case GET_BLOCK_SIZE:
        *(DWORD *)buff = 1;
        return RES_OK;
    case GET_SECTOR_COUNT:
        return RES_ERROR;   /* 驱动不报容量时由 FatFs 自己探测 */
    default:
        return RES_PARERR;
    }
}

/* ============================================================================
 * FatFs 需要的 libc 子集
 *
 * **用标准名字，不改名。**
 *
 * 走过两次弯路，两条都记下来：
 *
 *   弯路一 在 ffconf.h 里 #define memcpy ff_memcpy
 *          -> 那个宏会漏进 <string.h>，把 Windows SDK 自己的声明也改了名，
 *             于是报 "conflicting types for 'ff_memset'"，而错误指向 SDK 头文件。
 *
 *   弯路二 用 -Dmemcpy=ff_memcpy 传编译参数
 *          -> 影响整个编译单元，内核其余部分也被牵连。
 *
 * 正解就是**直接用标准名字**：内核里根本没有 memcpy 这个符号（我们叫 t_memcpy），
 * 所以不会撞车；而 <string.h> 的声明恰好和这里的定义一致。
 *
 * 签名必须和 size_t 对齐 —— Win64 上 size_t 是 unsigned long long。
 * 这一条也踩过：写成 unsigned int 会报 "conflicting types"，
 * 而那个错误离"我在给 FatFs 配 libc"看起来很远。
 * ==========================================================================*/
void *memcpy(void *d, const void *s, unsigned long long n) {
    return t_memcpy(d, s, (unsigned long long)n);
}
void *memset(void *d, int c, unsigned long long n) {
    unsigned char *p = (unsigned char *)d;
    while (n--) *p++ = (unsigned char)c;
    return d;
}
int memcmp(const void *a, const void *b, unsigned long long n) {
    const unsigned char *x = (const unsigned char *)a, *y = (const unsigned char *)b;
    while (n--) { if (*x != *y) return (int)*x - (int)*y; x++; y++; }
    return 0;
}
/* f_chdir / f_getcwd 要用 strchr（FF_FS_RPATH = 2） */
char *strchr(const char *s, int c) {
    while (*s) {
        if (*s == (char)c) return (char *)s;
        s++;
    }
    return (c == 0) ? (char *)s : 0;
}
