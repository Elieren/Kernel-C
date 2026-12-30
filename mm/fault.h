/* mm/fault.h — обработка #PF: demand paging, рост стека, CoW. */
#ifndef MM_FAULT_H
#define MM_FAULT_H

#include <stdint.h>
#include <stddef.h>
#include "mm/layout.h"
#include "mm/mm_struct.h"

/* Флаги отказа #PF (архитектурно-нейтральные). */
#define FAULT_F_PRESENT (1ULL << 0) /* страница present                     */
#define FAULT_F_WRITE   (1ULL << 1) /* попытка записи                       */
#define FAULT_F_USER    (1ULL << 2) /* доступ из ring-3                     */
#define FAULT_F_EXEC    (1ULL << 3) /* выборка инструкции                   */

enum
{
    FAULT_RESOLVED = 0,    /* страница выдана — iretq повторит инструкцию */
    FAULT_SEGV = -11,      /* отказ: нет VMA / нет прав / не user-адрес   */
    FAULT_BUS = -7         /* отказ: нет памяти (pmm вернул 0)            */
};

int mm_handle_fault(mm_t *mm, uint64_t addr, uint64_t flags);

/* Гарантировать страницы [va, va+len) до copy_*_user (demand paging). */
int mm_prefault(mm_t *mm, uint64_t va, size_t len);

int mm_fault_in(mm_t *mm, uint64_t va, size_t len, int write);

/* Обработка CoW-отказа (лист present, W=0, бит CoW). */
int mm_cow_fault(mm_t *mm, uint64_t addr, uint64_t flags);

#endif /* MM_FAULT_H */
