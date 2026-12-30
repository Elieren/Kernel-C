#ifndef MM_VMALLOC_H
#define MM_VMALLOC_H

/* mm/vmalloc/vmalloc.h — виртуально-непрерывные буферы ядра. */

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* Флаги vmap_pages(): по умолчанию лист RW+NX, phys[i] == 0 — guard. */
#define VMAP_F_RO     0x1u   /* только чтение                           */
#define VMAP_F_X      0x2u   /* исполняемая                             */
#define VMAP_F_GUARD  0x4u   /* первая страница — guard                 */

/* Виртуально непрерывная область из кадров pmm; освобождается vfree(). */
void *vmalloc(size_t size);
void  vfree(void *ptr);

/* Стек с неотображённой guard-страницей снизу; база — адрес guard. */
void *vmalloc_guarded(size_t usable);
#define VMAP_GUARD_PAGE_SIZE PAGE_SIZE
#define VMAP_GUARD_MAX_PAGES 64u /* до 256 КиБ usable на область */

/* Число живых guard-страниц. */
uint32_t vmalloc_guard_count(void);

/* Отображение готовых страниц; phys[i] == 0 — без листа, кадры не наши. */
void *vmap_pages(const uint64_t *phys, size_t npages, uint64_t flags);

/* Вспомогательное для malloc/free. */
bool   vmalloc_ready(void);              /* инициализировано (pmm + paging)  */
bool   vmalloc_owns(const void *ptr);    /* ptr — начало живой области       */
size_t vmalloc_usable_size(const void *ptr); /* виртуальный размер области   */

/* Инициализировать окно и заранее создать таблицы верхнего уровня слотов. */
void vmalloc_init(void);

#endif /* MM_VMALLOC_H */
