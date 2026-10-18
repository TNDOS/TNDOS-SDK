/* ============================================================================
 * FatFs 与 TNDDOS 的接合层 —— 对外只有两样东西
 * ==========================================================================*/
#ifndef TND_FATFS_H
#define TND_FATFS_H

/* 卷起点（物理 LBA）。fat.c 解析完 GPT/MBR 之后写进来，disk_read 会加上它。 */
extern unsigned long long gFatVolBase;

#endif
