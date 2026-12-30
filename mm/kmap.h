#ifndef MM_KMAP_H
#define MM_KMAP_H

/* mm/kmap.h — интерфейс окон vmalloc/MMIO: архитектура решает, как
   устроены таблицы страниц и атрибуты листьев. */

#include <stdint.h>
#include <stdbool.h>

/* Непрозрачные атрибуты листа: P|W|NX по правилам W^X. */
uint64_t arch_kmap_prot(bool writable, bool executable);

/* Замапить одну страницу va -> pa; недостающие таблицы создаются. 1 — успех. */
int arch_kmap_page(uint64_t va, uint64_t pa, uint64_t prot);

/* Снять лист va; вернуть его PA или 0, если листа не было. */
uint64_t arch_kunmap_page(uint64_t va);

/* Освободить пустые PT/PD в [start, end). 1 — были освобождены таблицы. */
int arch_kmap_trim(uint64_t start, uint64_t end);

/* Заранее создать таблицы верхнего уровня окна [base, base+size). */
void arch_kmap_prealloc(uint64_t base, uint64_t size);

#endif /* MM_KMAP_H */
