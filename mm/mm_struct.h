#ifndef MM_MM_STRUCT_H
#define MM_MM_STRUCT_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "mm/layout.h"
#include "mm/paging/paging.h"

/* Лимиты по умолчанию. */
#define MM_VMA_LIMIT_DEFAULT     256u
#define MM_PROCESS_LIMIT_DEFAULT (64ULL * 1024ULL * 1024ULL) /* 64 МиБ vsz */
#define MM_STACK_LIMIT_DEFAULT   (1ULL * 1024ULL * 1024ULL)  /* 1 МиБ стек  */
#define MM_MMAP_MIN_ADDR         (64ULL * 1024ULL)           /* 64 КиБ       */
/* Начало mmap сверху вниз. */
#define MMAP_BASE_DEFAULT        (USER_TOP - (1ULL << 30))

struct vma;                       /* mm/vma.h */
typedef struct mm_struct mm_t;

struct mm_struct
{
    uint64_t *pt_root;               /* корень таблиц задачи (VA ядра, pool_alloc) */
    uint64_t  pt_root_pa;            /* virt_to_phys(pt_root) для CR3/TLB */

    struct vma *vma;              /* отсортированный массив VMA (malloc) */
    uint32_t    nr_vma;
    uint32_t    vma_cap;

    uint64_t rss_pages;           /* замапленные (present) user-страницы */
    uint64_t vsz_bytes;           /* сумма (end-start) VMA                       */
    uint64_t brk_start;           /* конец .bss образа */
    uint64_t brk_end;             /* текущий brk */
    uint64_t mmap_base;           /* аллокатор mmap сверху вниз */
    uint64_t stack_limit;         /* низ стека */
    uint64_t mmap_min_addr;       /* 64 КиБ */
    uint32_t vma_limit;           /* максимум VMA */
    uint64_t process_limit;       /* максимум vsz, байт */

    int32_t  refcount;            /* число ссылок */
    uint64_t cpumask;             /* биты CPU, где mm активен */

};


/* Пустой mm: pt_root из pool_alloc, массив VMA из malloc. */
mm_t *mm_create(void);

/* VMA + user-страницы + pt_root; только при refcount == 0. */
void  mm_destroy(mm_t *mm);

/* ++refcount / --refcount (0 -> mm_destroy). */
mm_t *mm_ref(mm_t *mm);
void  mm_unref(mm_t *mm);

/* Клон mm для fork: страницы общие, запись — CoW. Вызывающий держит mm_lock. */
mm_t *mm_dup(mm_t *parent);

/* NULL -> CR3 ядра; иначе pt_root задачи. */
void  mm_switch(mm_t *mm);

/* Отметить mm активным/неактивным на текущем CPU (бит в cpumask). */
void  mm_activate(mm_t *mm);
void  mm_deactivate(mm_t *mm);

/* Есть ли бит чужого CPU; CPU >= 64 считаем активным везде. */
bool  mm_is_active_other(const mm_t *mm);

/* Глобальный спинлок mm-слоя. */
void mm_lock(void);
void mm_unlock(void);

/* Страницы и учёт RSS. */
/* Замапить user-страницу va -> pa с правами prot. 0 — ok, <0 — ошибка. */
int  mm_map_page(mm_t *mm, uint64_t va, uint64_t pa, uint32_t prot);
/* Снять страницу и вернуть её pmm (pmm_put_page). 0 — была, -1 — не была. */
int  mm_unmap_page(mm_t *mm, uint64_t va);
/* Снять все страницы диапазона [start,end). */
void mm_unmap_range(mm_t *mm, uint64_t start, uint64_t end);
/* user VA -> адрес ядра; NULL — страницы нет. */
void *mm_kva(const mm_t *mm, uint64_t va);

/* Копия [src,src+n) -> [dst,dst+n) между user VA одного mm. */
int   mm_copy_va(mm_t *mm, uint64_t dst, uint64_t src, size_t n);


/* Хелперы task_mm()/task_pt_root() — в multitask.h. */

#endif /* MM_MM_STRUCT_H */
