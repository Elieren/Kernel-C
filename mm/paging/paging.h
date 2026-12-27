#ifndef MM_PAGING_H
#define MM_PAGING_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* ─── Пул таблиц страниц ────────────────────────────────────────── */
uint64_t *pool_alloc(void);
void pool_free(uint64_t *pt);

/* Физический адрес страницы таблицы. */
uint64_t pool_phys(const uint64_t *pt);

/* ─── Public API ────────────────────────────────────────────────── */
void paging_init(uint64_t total_phys_mem);

/* Физический адрес PML4 ядра; 0 — до paging_init(). */
uint64_t paging_kernel_cr3(void);

/* CR3 ядра (PA + флаги); доступен ассемблерному ap_entry64. */
extern uint64_t g_kernel_cr3;

/* ─── NX (No-Execute) ───────────────────────────────────────────── */
bool paging_nx_supported(void);
bool paging_nx_enabled(void);
bool paging_nx_usable(void);

void paging_switch(uint64_t *pml4);
void paging_destroy_user_task(uint64_t *pml4);

/* Страница-уровневые операции для mm_struct (va — user VA, pa — физический). */
uint64_t *paging_new_root(void);
uint64_t  paging_kernel_entry(uint32_t i4);
int      paging_set_user_page(uint64_t *pml4, uint64_t va, uint64_t pa, uint32_t perm);
/* Пометить present-лист как CoW; TLB — вызывающий. */
int      paging_set_user_page_cow(uint64_t *pml4, uint64_t va);
int      paging_protect_user_page(uint64_t *pml4, uint64_t va, uint32_t perm);
int      paging_unmap_user_page(uint64_t *pml4, uint64_t va);
uint32_t paging_unmap_user_range(uint64_t *pml4, uint64_t start, uint64_t end);
/* Освободить опустевшие PT/PD/PDPT в диапазоне (после снятия листьев). */
void     paging_trim_user_range(uint64_t *pml4, uint64_t start, uint64_t end);
int      paging_get_user_page(const uint64_t *pml4, uint64_t va, uint64_t *out_pa, uint32_t *out_perm);

/* Права user-страницы (W^X); совпадают с VMA_W/VMA_X/VMA_PROT_NONE. */
#define USER_PERM_W 0x1u
#define USER_PERM_X 0x2u
/* PROT_NONE: лист без U (и без W), ring 3 не имеет доступа ни на чтение, ни на запись.
   Бит 0x4 — часть ABI vma_info_t.prot (VMA_INFO_NONE) и VMA_PROT_NONE. */
#define USER_PERM_NONE 0x4u
/* CoW-бит листа: только paging_* и mm_cow_fault/mm_dup; в vma_info_t не выходит. */
#define USER_PERM_COW 0x8u

_Static_assert((USER_PERM_NONE & (USER_PERM_W | USER_PERM_X | USER_PERM_COW)) == 0,
               "USER_PERM_NONE must not overlap W/X/COW page-permission bits");

#endif

/* W^X образа ядра: 4-КиБ листы по секциям link.ld. */
void paging_wx_init(void);
