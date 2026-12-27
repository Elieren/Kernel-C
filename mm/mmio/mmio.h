#ifndef MM_MMIO_H
#define MM_MMIO_H

/* Окно MMIO: PML4[448..479], U/S=0, NX; атрибуты UC/WT/WB/WC (PAT[4]=WC). */

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define MMIO_UC        0x1u   /* PCD|PWT */
#define MMIO_WT        0x2u   /* PWT */
#define MMIO_WB        0x3u   /* без PCD/PWT */
#define MMIO_WC        0x4u   /* PAT-бит (PAT[4] = WC) */
#define MMIO_DEVICE    MMIO_UC
#define MMIO_NOCACHE   0x100u /* алиас MMIO_UC */

/* отобразить [phys, phys+size) в окно; NULL — ошибка. Дубликат возвращает прежний VA */
void *mmio_map(uint64_t phys, size_t size, uint32_t flags);

/* снять отображение; таблицы не освобождаются */
void mmio_unmap(void *va, size_t size);

/* физический адрес по MMIO-VA; 0 — не замаплен */
uint64_t mmio_to_phys(const void *va);

/* IA32_PAT: запись 4 -> WC; вызывать на каждом ядре */
void mmio_init_pat(void);

/* 1 — WC реально записан в IA32_PAT */
bool mmio_pat_wc_ok(void);

/* барьер для MMIO */
void mmio_barrier(void);


#endif /* MM_MMIO_H */
