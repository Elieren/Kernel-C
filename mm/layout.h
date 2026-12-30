#ifndef MM_LAYOUT_H
#define MM_LAYOUT_H

/* mm/layout.h — размеры страниц, проверки диапазонов и PA <-> VA. */

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <asm/layout.h>

#define PAGE_SHIFT        12
#define PAGE_SIZE         (1ULL << PAGE_SHIFT)
#define PAGE_MASK         (~(PAGE_SIZE - 1))
#define PAGE_ALIGN_UP(x)   (((x) + PAGE_SIZE - 1) & PAGE_MASK)
#define PAGE_ALIGN_DOWN(x) ((x) & PAGE_MASK)

/* Смещение direct map; меняется только в dmap_init(). */
extern uint64_t g_dmap_off;

static inline bool is_direct_map_addr(uint64_t va)
{
    return va >= DIRECT_MAP_BASE && va < DIRECT_MAP_END;
}

static inline bool is_vmalloc_addr(uint64_t va)
{
    return va >= VMALLOC_BASE && va < VMALLOC_END;
}

static inline bool is_mmio_addr(uint64_t va)
{
    return va >= MMIO_BASE && va < MMIO_END;
}

/* Адрес образа ядра (верхняя половина целиком, включая vmalloc/MMIO). */
static inline bool is_kernel_image_addr(uint64_t va)
{
    return va >= KERNEL_VMA;
}

/* Любая верхняя половина (direct map, vmalloc, MMIO, образ ядра). */
static inline bool is_kernel_addr(uint64_t va)
{
    return va >= DIRECT_MAP_BASE;   /* 0xFFFF800000000000 — начало верха */
}

static inline bool is_user_addr(uint64_t va)
{
    return va < USER_TOP;
}

/* PA -> указатель ядра (только для RAM, не для MMIO). */
static inline void *phys_to_virt(uint64_t pa)
{
    return (void *)(uintptr_t)(pa + g_dmap_off);
}

/* Указатель ядра -> PA: образ ядра, direct map или identity. */
static inline uint64_t virt_to_phys(const void *va)
{
    uint64_t v = (uint64_t)(uintptr_t)va;

    if (v >= KERNEL_VMA)                       /* образ ядра               */
        return v - KERNEL_VMA;
    if (is_direct_map_addr(v))                 /* direct map               */
        return v - g_dmap_off;
    return v;                                  /* identity                 */
}

#endif /* MM_LAYOUT_H */
