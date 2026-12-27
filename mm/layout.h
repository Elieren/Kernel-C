#ifndef MM_LAYOUT_H
#define MM_LAYOUT_H

/* mm/layout.h — раскладка виртуальных адресов и преобразование PA <-> VA. */

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define PAGE_SHIFT        12
#define PAGE_SIZE         (1ULL << PAGE_SHIFT)
#define PAGE_MASK         (~(PAGE_SIZE - 1))
#define PAGE_ALIGN_UP(x)   (((x) + PAGE_SIZE - 1) & PAGE_MASK)
#define PAGE_ALIGN_DOWN(x) ((x) & PAGE_MASK)

#define HUGE_2M_SHIFT     21
#define HUGE_2M_SIZE      (1ULL << HUGE_2M_SHIFT)
#define HUGE_2M_MASK      (~(HUGE_2M_SIZE - 1))

#define HUGE_1G_SHIFT     30
#define HUGE_1G_SIZE      (1ULL << HUGE_1G_SHIFT)
#define HUGE_1G_MASK      (~(HUGE_1G_SIZE - 1))

/* Нижняя половина PML4 (слоты 0..255): только user.
   Последняя страница половины не выдаётся: int 0x80 в её конце сохранил бы
   неканонический RIP, и iretq упал бы с #GP уже в ядре. */
#define USER_TOP          0x00007FFFFFFFF000ULL

#define DIRECT_MAP_BASE   0xFFFF800000000000ULL
#define DIRECT_MAP_SIZE   0x0000400000000000ULL  /* 64 ТиБ */
#define DIRECT_MAP_END    (DIRECT_MAP_BASE + DIRECT_MAP_SIZE)

/* vmalloc, стеки ядра, per-CPU. PML4[384..447] = 32 ТиБ. */
#define VMALLOC_BASE      0xFFFFC00000000000ULL
#define VMALLOC_SIZE      0x0000200000000000ULL  /* 32 ТиБ */
#define VMALLOC_END       (VMALLOC_BASE + VMALLOC_SIZE)

/* Окно MMIO (LAPIC, IOAPIC, framebuffer, PCI BAR). PML4[448..479] = 16 ТиБ. */
#define MMIO_BASE         0xFFFFE00000000000ULL
#define MMIO_SIZE         0x0000100000000000ULL  /* 16 ТиБ */
#define MMIO_END          (MMIO_BASE + MMIO_SIZE)

#define KERNEL_VMA        0xFFFFFFFF80000000ULL  /* база «окна» ядра          */
#define KERNEL_LINK_BASE  0xFFFFFFFF80100000ULL  /* VMA первой высокой секции */
#define KERNEL_VIRT_BASE  KERNEL_VMA

#define PML4_USER_SLOTS   256u   /* 0..255   — user                        */
#define PML4_KERNEL_FIRST 256u   /* 256..511 — общая верхняя половина      */
#define PML4_DIRECT_MAP   256u   /* 256..383 — direct map                  */
#define PML4_VMALLOC      384u   /* 384..447 — vmalloc/стеки/per-CPU       */
#define PML4_MMIO         448u   /* 448..479 — окно MMIO                   */
#define PML4_KERNEL_IMAGE 511u   /* 511      — образ ядра (PDPT[510])      */

#define PML4_IDX(va)      (((uint64_t)(va) >> 39) & 0x1FF)
#define PDPT_IDX(va)      (((uint64_t)(va) >> 30) & 0x1FF)
#define PD_IDX(va)        (((uint64_t)(va) >> 21) & 0x1FF)
#define PT_IDX(va)        (((uint64_t)(va) >> 12) & 0x1FF)

#define PTE_P             (1ULL << 0)   /* Present                        */
#define PTE_W             (1ULL << 1)   /* Writable                       */
#define PTE_U             (1ULL << 2)   /* User-accessible (ring-3 может) */
#define PTE_PS            (1ULL << 7)   /* Page Size: 2 МиБ / 1 ГиБ       */
/* CoW: бит 9, свободен для софта. CoW-страница — present, PTE_W=0,
   PTE_COW=1; #PF с PF_W и PTE_COW=1 -> копия. */
#define PTE_COW           (1ULL << 9)
#define PTE_NX            (1ULL << 63)  /* No-Execute (нужен EFER.NXE)    */
#define PTE_ADDR          0x000FFFFFFFFFF000ULL  /* маска физического адреса */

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
