#ifndef MM_MEMMAP_H
#define MM_MEMMAP_H

#include <stdint.h>
#include <stdbool.h>
#include <boot/bootinfo.h>

/* нижний 1 МиБ резервируется (BIOS, VGA, EBDA) */
#define MEMMAP_LOW_RESERVED 0x100000ULL
#define MEMMAP_PAGE_SIZE 4096ULL
/* Предел физических адресов: PFN 32-битный, 0xFFFFFFFF = PMM_PFN_NONE, до 2^32-1 страниц (~16 TiB). */
#define MEMMAP_MAX_PHYS ((1ULL << 44) - MEMMAP_PAGE_SIZE)

/* построить карту из записей загрузчика; raw == NULL — fallback по basic meminfo */
int memmap_build(boot_info_t *out,
                 const boot_mmap_rec_t *raw, uint32_t raw_count,
                 const boot_module_t *mods, uint32_t mod_count,
                 bool meminfo_present, uint32_t mem_lower_kib,
                 uint32_t mem_upper_kib,
                 uint64_t bootinfo_addr, uint64_t bootinfo_size);

/* вырезать [base, base+size) из карты, присвоив usable-части тип new_type */
void memmap_reserve_range(boot_info_t *bi, uint64_t base, uint64_t size,
                          uint32_t new_type);

void memmap_reserve_kernel(boot_info_t *bi); /* [_kernel_start, _kernel_end) */
void memmap_reserve_low_memory(boot_info_t *bi);
void memmap_reserve_bootinfo(boot_info_t *bi, uint64_t addr, uint64_t size);
void memmap_reserve_modules(boot_info_t *bi, const boot_module_t *m, uint32_t n);


#endif /* MM_MEMMAP_H */
