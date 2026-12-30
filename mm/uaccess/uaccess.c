#include "mm/uaccess/uaccess.h"
#include "mm/vma.h"
#include "mm/fault.h"
#include "kernel/sched/multitask/multitask.h"
#include <asm/uaccess.h>


/* Проверка по VMA для ещё не выданных demand-страниц. */
static int page_is_vma_ok(const uint64_t *pt_root, uint64_t va, int need_write)
{
    /* VMA известны только для текущей задачи. */
    task_t *cur = get_current_task();
    mm_t *mm = cur ? task_mm(cur) : NULL;

    if (!mm || mm->pt_root != pt_root)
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
static int page_is_user(const uint64_t *pt_root, uint64_t va, int need_write)
{
    int r = arch_user_page_lookup(pt_root, va, need_write);

    if (r == ARCH_PAGE_OK)
        return 1;
    if (r == ARCH_PAGE_ABSENT)
        return page_is_vma_ok(pt_root, va, need_write);
    return 0;
}

static int range_ok(uint64_t *pt_root, uint64_t uaddr, size_t len, int need_write)
{
    if (!pt_root)
        return 0;
    if (len == 0)
        return 1;
    if (uaddr >= USER_TOP || len > USER_TOP - uaddr)
        return 0;

    uint64_t end = uaddr + len;
    for (uint64_t page = uaddr & ~(PAGE_SIZE - 1); page < end; page += PAGE_SIZE)
    {
        if (!page_is_user(pt_root, page, need_write))
            return 0;
    }
    return 1;
}

int user_range_ok(uint64_t *pt_root, uint64_t uaddr, size_t len)
{
    return range_ok(pt_root, uaddr, len, 0);
}

int user_range_ok_write(uint64_t *pt_root, uint64_t uaddr, size_t len)
{
    return range_ok(pt_root, uaddr, len, 1);
}

int user_range_ok_current(uint64_t uaddr, size_t len)
{
    task_t *cur = get_current_task();
    if (!cur)
        return 0;
    return user_range_ok(task_pt_root(cur), uaddr, len);
}

int user_range_ok_current_write(uint64_t uaddr, size_t len)
{
    task_t *cur = get_current_task();
    if (!cur)
        return 0;
    return user_range_ok_write(task_pt_root(cur), uaddr, len);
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
    if (!s || cap == 0 || !cur || !task_pt_root(cur))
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
        if (!page_is_user(task_pt_root(cur), cur_addr, 0))
            return -1;

        /* Читаем страницу через extable-копию. */
        size_t in_page = (size_t)(PAGE_SIZE - (cur_addr & (PAGE_SIZE - 1)));
        if (in_page > cap - i)
            in_page = cap - i;
        if (in_page > sizeof(buf))
            in_page = sizeof(buf);

        if (arch_raw_copy_user(buf, (const void *)(uintptr_t)cur_addr, in_page))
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
    return arch_kernel_page_ok(va, len, 0);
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
    return arch_raw_copy_user(dst, src, n) ? UACCESS_EFAULT : UACCESS_OK;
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

    return arch_raw_copy_user(dst, src, n) ? UACCESS_EFAULT : UACCESS_OK;
}

int strncpy_from_user(char *dst, const char *src, size_t cap)
{
    if (!dst || !src || cap == 0)
        return UACCESS_EFAULT;

    int len = user_strlen(src, cap); /* постранично + поиск '\0' */

    if (len < 0)
        return UACCESS_EFAULT;

    /* Не memcpy: при SMAP нужны stac/clac и extable. */
    if (len > 0 && arch_raw_copy_user(dst, src, (size_t)len))
        return UACCESS_EFAULT;
    dst[len] = '\0';
    return len;
}
