#include "mm/uaccess/uaccess.h"
#include "mm/paging/paging.h"
#include "mm/pmm/pmm.h"
#include "mm/vma.h"
#include "mm/fault.h"
#include "kernel/sched/multitask/multitask.h"
#include "lib/string/string.h"
#include <asm/extable.h>
#include <asm/smp.h>
#include <asm/cpu.h>


/* Проверка по VMA для ещё не выданных demand-страниц. */
static int page_is_vma_ok(const uint64_t *pml4, uint64_t va, int need_write)
{
    /* VMA известны только для текущей задачи. */
    task_t *cur = get_current_task();
    mm_t *mm = cur ? task_mm(cur) : NULL;

    if (!mm || mm->pml4 != pml4)
        return 0;
    if (va < mm->mmap_min_addr)
        return 0;

    vma_t *v = vma_find(mm, va);
    if (!v)
    {
        /* Стек: одна страница ниже начала в пределах stack_limit. */
        vma_t *n = vma_find_next(mm, va);
        if (!n || !(n->flags & VMA_GROWSDOWN))
            return 0;
        if (PAGE_ALIGN_DOWN(va) + PAGE_SIZE < n->start ||
            va < USER_TOP - mm->stack_limit)
            return 0;
        v = n;
    }
    if (v->prot & VMA_PROT_NONE)
        return 0;
    if (need_write && !(v->prot & VMA_W))
        return 0;
    return 1;
}
/* Страница доступна из ring-3: P|U на всех уровнях, W при записи. */
static int page_is_user(const uint64_t *pml4, uint64_t va, int need_write)
{
    uint64_t need = PTE_P | PTE_U | (need_write ? PTE_W : 0);

    uint64_t e = pml4[PML4_IDX(va)];
    if ((e & (need | PTE_PS)) != need)
        return ((e & PTE_P) == 0) ? page_is_vma_ok(pml4, va, need_write) : 0;

    const uint64_t *pdpt = phys_to_virt(e & PTE_ADDR);
    e = pdpt[PDPT_IDX(va)];
    if ((e & (need | PTE_PS)) != need)
        return ((e & PTE_P) == 0) ? page_is_vma_ok(pml4, va, need_write) : 0;

    const uint64_t *pd = phys_to_virt(e & PTE_ADDR);
    e = pd[PD_IDX(va)];
    if ((e & (need | PTE_PS)) != need)
        return ((e & PTE_P) == 0) ? page_is_vma_ok(pml4, va, need_write) : 0;

    const uint64_t *pt = phys_to_virt(e & PTE_ADDR);
    e = pt[PT_IDX(va)];
    if ((e & PTE_P) == 0)             /* лист ещё не выдан (demand) */
        return page_is_vma_ok(pml4, va, need_write);
    return (e & need) == need;
}

static int range_ok(uint64_t *pml4, uint64_t uaddr, size_t len, int need_write)
{
    if (!pml4)
        return 0;
    if (len == 0)
        return 1;
    if (uaddr >= USER_TOP || len > USER_TOP - uaddr)
        return 0;

    uint64_t end = uaddr + len;
    for (uint64_t page = uaddr & ~(PAGE_SIZE - 1); page < end; page += PAGE_SIZE)
    {
        if (!page_is_user(pml4, page, need_write))
            return 0;
    }
    return 1;
}

int user_range_ok(uint64_t *pml4, uint64_t uaddr, size_t len)
{
    return range_ok(pml4, uaddr, len, 0);
}

int user_range_ok_write(uint64_t *pml4, uint64_t uaddr, size_t len)
{
    return range_ok(pml4, uaddr, len, 1);
}

int user_range_ok_current(uint64_t uaddr, size_t len)
{
    task_t *cur = get_current_task();
    if (!cur)
        return 0;
    return user_range_ok(task_pml4(cur), uaddr, len);
}

int user_range_ok_current_write(uint64_t uaddr, size_t len)
{
    task_t *cur = get_current_task();
    if (!cur)
        return 0;
    return user_range_ok_write(task_pml4(cur), uaddr, len);
}

/* Копия через extable: при #PF fixup возвращает остаток n; при SMAP — stac/clac. */
static inline int ua_smap_on(void)
{
    return (cpu_read_cr4() & CR4_SMAP) != 0;
}

static size_t raw_copy_from(void *dst, const void *src, size_t n)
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

static size_t raw_copy_to(void *dst, void *src, size_t n)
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

/* Выдать demand-страницы и разорвать CoW перед копией. */
static void ua_fault_in(uint64_t uaddr, size_t len, int write)
{
    task_t *cur = get_current_task();
    mm_t *mm = cur ? task_mm(cur) : NULL;

    if (!mm || uaddr >= USER_TOP || len > USER_TOP - uaddr)
        return;
    (void)mm_fault_in(mm, uaddr, len, write);
}

int user_strlen(const char *s, size_t cap)
{
    task_t *cur = get_current_task();
    if (!s || cap == 0 || !cur || !task_pml4(cur))
        return -1;

    uint64_t addr = (uint64_t)(uintptr_t)s;
    size_t i = 0;
    char buf[64];

    while (i < cap)
    {
        uint64_t cur_addr = addr + i;
        if (cur_addr >= USER_TOP)
            return -1;
        ua_fault_in(cur_addr, 1, 0);
        if (!page_is_user(task_pml4(cur), cur_addr, 0))
            return -1;

        /* Читаем страницу через extable-копию. */
        size_t in_page = (size_t)(PAGE_SIZE - (cur_addr & (PAGE_SIZE - 1)));
        if (in_page > cap - i)
            in_page = cap - i;
        if (in_page > sizeof(buf))
            in_page = sizeof(buf);

        if (raw_copy_from(buf, (const void *)(uintptr_t)cur_addr, in_page))
            return -1;

        for (size_t k = 0; k < in_page; k++)
        {
            if (buf[k] == '\0')
                return (int)(i + k);
        }
        i += in_page;
    }
    return -1;
}


/* Supervisor-страница текущей таблицы: U=0 хотя бы на одном уровне. */
static int page_is_kernel(const uint64_t *pml4, uint64_t va, int need_write)
{
    uint64_t need = PTE_P | (need_write ? PTE_W : 0);
    int user_ok = 1; /* эффективный U/S = AND по всем уровням */

    uint64_t e = pml4[PML4_IDX(va)];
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

/* Страницы supervisor в текущей таблице. */
static int ua_pages_are_supervisor(uint64_t uaddr, size_t len, int need_write)
{
    uint64_t cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    const uint64_t *pml4 = phys_to_virt(cr3 & PTE_ADDR);

    uint64_t end = uaddr + len;
    for (uint64_t page = uaddr & PAGE_MASK; page < end; page += PAGE_SIZE)
    {
        if (!page_is_kernel(pml4, page, need_write))
            return 0;
    }
    return 1;
}

/* 1, если буфер принадлежит ядру, а не user-памяти. */
int ua_is_kernel_buf(const void *p, size_t len)
{
    uint64_t va = (uint64_t)(uintptr_t)p;

    if (!p)
        return 0;
    if (va >= USER_TOP)
        return 1;
    if (len == 0)
        len = 1;
    if (len > USER_TOP - va)
        return 0;
    return ua_pages_are_supervisor(va, len, 0);
}

/* Найти fixup в __ex_table для rip. */

int fixup_exception(uint64_t *rip)
{
    if (!rip)
        return 0;

    for (const struct exception_table_entry *e = __ex_table_start;
         e < __ex_table_end; e++)
    {
        if (ex_insn(e) != *rip)
            continue;

        *rip = ex_fixup(e);
        return 1;
    }
    return 0;
}

int copy_from_user(void *dst, const void *src, size_t n)
{
    if (n == 0)
        return UACCESS_OK;
    if (!dst || !src)
        return UACCESS_EFAULT;

    uint64_t ua = (uint64_t)(uintptr_t)src;
    /* src пришёл из ring-3: только user-половина. Адрес ядра здесь — всегда
       отказ; ядро свои буферы копирует обычным memcpy(). */
    ua_fault_in(ua, n, 0);

    /* Предпроверка диапазона. */
    if (!user_range_ok_current(ua, n))
        return UACCESS_EFAULT;

    /* extable: ошибка доступа -> EFAULT. */
    return raw_copy_from(dst, src, n) ? UACCESS_EFAULT : UACCESS_OK;
}

int copy_to_user(void *dst, const void *src, size_t n)
{
    if (n == 0)
        return UACCESS_OK;
    if (!dst || !src)
        return UACCESS_EFAULT;

    uint64_t ua = (uint64_t)(uintptr_t)dst;
    ua_fault_in(ua, n, 1);

    if (!user_range_ok_current_write(ua, n))
        return UACCESS_EFAULT;

    return raw_copy_to(dst, (void *)src, n) ? UACCESS_EFAULT : UACCESS_OK;
}

int strncpy_from_user(char *dst, const char *src, size_t cap)
{
    if (!dst || !src || cap == 0)
        return UACCESS_EFAULT;

    int len = user_strlen(src, cap); /* постранично + поиск '\0' */

    if (len < 0)
        return UACCESS_EFAULT;

    /* Не memcpy: при SMAP нужны stac/clac и extable. */
    if (len > 0 && raw_copy_from(dst, src, (size_t)len))
        return UACCESS_EFAULT;
    dst[len] = '\0';
    return len;
}
