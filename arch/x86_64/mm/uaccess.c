/* uaccess.c — обход таблиц страниц и копирование user-памяти (x86_64). */

#include <asm/uaccess.h>
#include <asm/extable.h>
#include <asm/cpu.h>
#include <asm/pgtable.h>
#include "mm/layout.h"

int arch_user_page_lookup(const uint64_t *pt_root, uint64_t va, int need_write)
{
    if (!pt_root)
        return ARCH_PAGE_ABSENT;

    uint64_t need = PTE_P | PTE_U | (need_write ? PTE_W : 0);

    uint64_t e = pt_root[PML4_IDX(va)];
    if ((e & (need | PTE_PS)) != need)
        return (e & PTE_P) ? ARCH_PAGE_DENIED : ARCH_PAGE_ABSENT;

    const uint64_t *pdpt = phys_to_virt(e & PTE_ADDR);
    e = pdpt[PDPT_IDX(va)];
    if ((e & (need | PTE_PS)) != need)
        return (e & PTE_P) ? ARCH_PAGE_DENIED : ARCH_PAGE_ABSENT;

    const uint64_t *pd = phys_to_virt(e & PTE_ADDR);
    e = pd[PD_IDX(va)];
    if ((e & (need | PTE_PS)) != need)
        return (e & PTE_P) ? ARCH_PAGE_DENIED : ARCH_PAGE_ABSENT;

    const uint64_t *pt = phys_to_virt(e & PTE_ADDR);
    e = pt[PT_IDX(va)];
    if ((e & PTE_P) == 0)             /* лист ещё не выдан (demand) */
        return ARCH_PAGE_ABSENT;
    return (e & need) == need ? ARCH_PAGE_OK : ARCH_PAGE_DENIED;
}

/* Supervisor-страница: U=0 хотя бы на одном уровне. */
static int page_is_kernel(const uint64_t *pt_root, uint64_t va, int need_write)
{
    uint64_t need = PTE_P | (need_write ? PTE_W : 0);
    int user_ok = 1; /* эффективный U/S = AND по всем уровням */

    uint64_t e = pt_root[PML4_IDX(va)];
    if ((e & need) != need || (e & PTE_PS))
        return 0;
    user_ok &= !!(e & PTE_U);
    const uint64_t *pdpt = phys_to_virt(e & PTE_ADDR);

    e = pdpt[PDPT_IDX(va)];
    if ((e & need) != need)
        return 0;
    user_ok &= !!(e & PTE_U);
    if (e & PTE_PS)
        return !user_ok; /* 1 ГиБ страница */
    const uint64_t *pd = phys_to_virt(e & PTE_ADDR);

    e = pd[PD_IDX(va)];
    if ((e & need) != need)
        return 0;
    user_ok &= !!(e & PTE_U);
    if (e & PTE_PS)
        return !user_ok; /* 2 МиБ страница */
    const uint64_t *pt = phys_to_virt(e & PTE_ADDR);

    e = pt[PT_IDX(va)];
    if ((e & need) != need)
        return 0;
    user_ok &= !!(e & PTE_U);
    return !user_ok; /* supervisor-страница: U=0 хотя бы на одном уровне */
}

int arch_kernel_page_ok(uint64_t uaddr, size_t len, int need_write)
{
    uint64_t cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    const uint64_t *pt_root = phys_to_virt(cr3 & PTE_ADDR);

    uint64_t end = uaddr + len;
    for (uint64_t page = uaddr & PAGE_MASK; page < end; page += PAGE_SIZE)
    {
        if (!page_is_kernel(pt_root, page, need_write))
            return 0;
    }
    return 1;
}

static inline int ua_smap_on(void)
{
    return (cpu_read_cr4() & CR4_SMAP) != 0;
}

size_t arch_raw_copy_user(void *dst, const void *src, size_t n)
{
    int ac = ua_smap_on();

    if (ac)
        stac();
    __asm__ volatile(
        "1: rep movsb\n"
        "2:\n"
        _ASM_EXTABLE(1b, 2b)
        : "+D"(dst), "+S"(src), "+c"(n)
        :
        : "memory");
    if (ac)
        clac();
    return n;
}
