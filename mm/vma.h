/* mm/vma.h — VMA (virtual memory area) процесса: диапазон [start, end)
   с правами и флагами. Массив VMA отсортирован по start и не пересекается. */
#ifndef MM_VMA_H
#define MM_VMA_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "mm/layout.h"
#include "mm/mm_struct.h"

/* Права VMA (биты USER_PERM_*); чтение разрешено, если нет VMA_PROT_NONE.
 * VMA_PROT_NONE (0x4 в prot) и VMA_SHARED (0x4 в flags) — один бит в разных полях. */
#define VMA_W         0x1u
#define VMA_X         0x2u
#define VMA_PROT_NONE 0x4u /* PROT_NONE: страница supervisor (U=0), недоступна ring 3;
                              совпадает с USER_PERM_NONE (mm/paging/paging.h) и
                              VMA_INFO_NONE (kernel/syscall/syscall.h, prot) */
#define VMA_SHARED    0x4u   /* файл/shared — пока не используется (поле flags) */
#define VMA_GROWSDOWN 0x8u   /* стек: растёт вниз до stack_limit              */
#define VMA_ANON      0x10u  /* анонимная (demand paging)                     */
#define VMA_FILE      0x20u  /* файл (поле file ниже, пока NULL)              */
#define VMA_MALLOC    0x40u  /* блок malloc: одна VMA на блок; не сливается */
#define VMA_MALLOC_CONT 0x80u /* не первый кусок разрезанного malloc-блока */

_Static_assert((VMA_PROT_NONE & (VMA_W | VMA_X)) == 0,
               "VMA_PROT_NONE must not overlap W/X prot bits");

/* Коды возврата vma_*(): errno-подобные отрицательные, VMA_OK == 0. */
#define VMA_OK     0
#define VMA_EPERM  (-1)   /* W и X одновременно                            */
#define VMA_ENOMEM (-12)  /* кончился лимит VMA (mm->vma_limit)            */
#define VMA_EEXIST (-17)  /* пересечение с существующей VMA                */
#define VMA_EINVAL (-22)  /* плохие аргументы (start/end/индекс)           */

struct vma
{
    uint64_t start;   /* inclusive, выровнен на PAGE_SIZE                 */
    uint64_t end;     /* exclusive, выровнен на PAGE_SIZE; end > start    */
    uint32_t prot;    /* VMA_W | VMA_X (R всегда)                         */
    uint32_t flags;   /* VMA_ANON | VMA_GROWSDOWN | ...                   */
    void    *file;    /* vnode/vfs_file, пока NULL                        */
};
typedef struct vma vma_t;

/* Поиск VMA, содержащей addr (start <= addr < end); NULL — нет. */
vma_t *vma_find(const mm_t *mm, uint64_t addr);

/* Ближайшая VMA с start >= addr (для growdown/pte-walk); NULL — нет. */
vma_t *vma_find_next(const mm_t *mm, uint64_t addr);

/* Вставка [start,end); соседей НЕ сливает. Пересечение — VMA_EEXIST,
   W+X — VMA_EPERM, лимит — VMA_ENOMEM. */
int vma_insert(mm_t *mm, uint64_t start, uint64_t end, uint32_t prot, uint32_t flags);

/* Разрезать VMA так, чтобы addr стал границей VMA. */
int vma_split(mm_t *mm, uint64_t addr);

/* Слить vma[idx] с соседями; возврат — число слияний. */
int vma_try_merge(mm_t *mm, uint32_t idx);

/* Удалить VMA по индексу (страницы снимает вызывающий). */
int vma_remove(mm_t *mm, uint32_t idx);

/* Проверка W^X: 0 — ok, -1 — W и X одновременно. */
int vma_check_prot(uint32_t prot);

/* Пересчитать mm->vsz_bytes (сумма end-start по всем VMA). */
void vma_account(mm_t *mm);

#endif /* MM_VMA_H */
