/* mm/mmap.h — memory-syscall'ы: brk, mmap(anon), munmap, mprotect,
   mm_get_info и старые malloc/free/realloc поверх VMA.
   Страницы не мапятся: VMA + demand paging; W|X запрещено.
   Каждая функция сама берёт mm_lock() на время мутации. */
#ifndef MM_MMAP_H
#define MM_MMAP_H

#include <stdint.h>
#include <stddef.h>
#include "mm/mm_struct.h"
#include "kernel/syscall/syscall.h"  /* PROT_*, SYS_ERR-номера, mm_info_t */

/* Максимумы: один mmap и зазор между brk и mmap-регионом. */
#define MMAP_MAX_LEN   (1ULL << 30)   /* 1 ГиБ на один mmap                */
#define MM_BRK_GUARD   (1ULL << 20)   /* 1 МиБ между brk и mmap-регионом  */

/* Возврат: адрес (brk/mmap) или -1; munmap/mprotect — 0 или -1. */

/* brk: addr == 0 — спросить текущий. Рост/сжатие VMA кучи, страницы по #PF. */
long sys_brk(mm_t *mm, uint64_t addr);

/* mmap(anon): [addr_hint, +len); addr_hint == 0 — сверху вниз от
   mmap_base. Отказ: аргументы, W|X, лимиты, занятый диапазон. */
long sys_mmap(mm_t *mm, uint64_t addr_hint, uint64_t len, uint64_t prot);

/* munmap: диапазон должен целиком лежать в VMA; страницы возвращаются в pmm. */
long sys_munmap(mm_t *mm, uint64_t addr, uint64_t len);

/* mprotect: меняет prot VMA и present-страниц; W|X — отказ. */
long sys_mprotect(mm_t *mm, uint64_t addr, uint64_t len, uint64_t prot);

/* Снимок адресного пространства в mm_info_t; 0 — ok, -1 — нет mm. */
int  mm_get_info(mm_t *mm, mm_info_t *out);

/* Снимок VMA для SYSCALL_VMA_LIST: до max записей, возврат — n или -1. */
int  mm_vma_snapshot(mm_t *mm, vma_info_t *buf, size_t max);

/* Старые SYSCALL_MALLOC/FREE/REALLOC поверх VMA; 0 = ошибка. */

/* malloc: как mmap(0, n, RW), но с VMA_MALLOC; возврат — VA или 0. */
long sys_malloc_vma(mm_t *mm, uint64_t bytes);
/* free: снять VMA_MALLOC, начинающуюся с p; чужой указатель игнорируется. */
long sys_free_vma(mm_t *mm, uint64_t ptr);
/* realloc: n == 0 -> free; p == 0 -> malloc; иначе новый блок с копией. */
long sys_realloc_vma(mm_t *mm, uint64_t ptr, uint64_t bytes);


#endif /* MM_MMAP_H */
