/* ============================================================================
 * TNDOS -- 存储后端接口（驱动侧）
 *
 * **类型定义在 tnd_api.h 里** —— 因为内核和驱动都要看同一个结构体版本。
 * 这个文件只是给驱动一个「我想写一个存储后端」的入口说明。
 *
 * 用法（阶段 B，tnx_main 里）：
 *
 *   static TND_STORAGE gVol;
 *   gVol.StructSize = sizeof(TND_STORAGE);
 *   gVol.Name       = "RAID0";
 *   gVol.Ctx        = &myState;          <- 读写第一个参数就是它
 *   gVol.Sectors    = 0;                 <- 不知道就填 0
 *   gVol.SectorSize = 512;
 *   gVol.Read       = my_read;
 *   gVol.Write      = my_write;
 *   tnd_api()->storage_register(&gVol);
 *
 * 内核会把它变成块设备：名字查重、只读、越界检查都在那边做。
 *
 * **判据**：这一层之上不许出现具体控制器名词（nvme / ahci 只活在实现里）。
 * ==========================================================================*/
#ifndef TND_STORAGE_H
#define TND_STORAGE_H

#include "tnd_api.h"

#endif /* TND_STORAGE_H */
