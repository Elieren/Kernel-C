/* mm/fault.h — обработка #PF: demand paging, рост стека, CoW. */
#ifndef MM_FAULT_H
#define MM_FAULT_H

#include <stdint.h>
#include <stddef.h>
#include "mm/layout.h"
#include "mm/mm_struct.h"

#define PF_ERR_P     (1ULL << 0)  /* 0 — страницы нет, 1 — нарушение прав  */
#define PF_ERR_W     (1ULL << 1)  /* 1 — запись                            */
#define PF_ERR_U     (1ULL << 2)  /* 1 — доступ из ring-3                  */
#define PF_ERR_RSVD  (1ULL << 3)  /* зарезервированный бит в PTE/таблице   */
#define PF_ERR_I     (1ULL << 4)  /* 1 — выборка инструкции                */
#define PF_ERR_PK    (1ULL << 5)  /* protection key                        */
#define PF_ERR_SS    (1ULL << 6)  /* shadow stack                          */
#define PF_ERR_SGX   (1ULL << 15) /* SGX                                   */

enum
{
    FAULT_RESOLVED = 0,    /* страница выдана — iretq повторит инструкцию */
    FAULT_SEGV = -11,      /* отказ: нет VMA / нет прав / не user-адрес   */
    FAULT_BUS = -7         /* отказ: нет памяти (pmm вернул 0)            */
};

int mm_handle_fault(mm_t *mm, uint64_t cr2, uint64_t err);

/* Гарантировать страницы [va, va+len) до copy_*_user (demand paging). */
int mm_prefault(mm_t *mm, uint64_t va, size_t len);

int mm_fault_in(mm_t *mm, uint64_t va, size_t len, int write);

/* Обработка CoW-отказа (PTE present, PTE_W=0, бит CoW). */
int mm_cow_fault(mm_t *mm, uint64_t cr2, uint64_t err);

#endif /* MM_FAULT_H */
