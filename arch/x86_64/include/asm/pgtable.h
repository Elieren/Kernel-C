#ifndef X86_64_PGTABLE_H
#define X86_64_PGTABLE_H

/* Биты и индексы таблиц страниц x86_64. Заголовок подключают только
   файлы из arch/. */

#define HUGE_2M_SHIFT     21
#define HUGE_2M_SIZE      (1ULL << HUGE_2M_SHIFT)
#define HUGE_2M_MASK      (~(HUGE_2M_SIZE - 1))

#define HUGE_1G_SHIFT     30
#define HUGE_1G_SIZE      (1ULL << HUGE_1G_SHIFT)
#define HUGE_1G_MASK      (~(HUGE_1G_SIZE - 1))

#define PML4_USER_SLOTS   256u   /* 0..255   — user                        */
#define PML4_KERNEL_FIRST 256u   /* 256..511 — общая верхняя половина      */
#define PML4_DIRECT_MAP   256u   /* 256..383 — direct map                  */
#define PML4_VMALLOC      384u   /* 384..447 — vmalloc/стеки/per-CPU       */
#define PML4_MMIO         448u   /* 448..479 — окно MMIO                   */
#define PML4_KERNEL_IMAGE 511u   /* 511      — образ ядра (PDPT[510])      */

#define PML4_IDX(va)      (((uint64_t)(va) >> 39) & 0x1FF)
#define PDPT_IDX(va)      (((uint64_t)(va) >> 30) & 0x1FF)
#define PD_IDX(va)        (((uint64_t)(va) >> 21) & 0x1FF)
#define PT_IDX(va)        (((uint64_t)(va) >> 12) & 0x1FF)

#define PTE_P             (1ULL << 0)   /* Present                        */
#define PTE_W             (1ULL << 1)   /* Writable                       */
#define PTE_U             (1ULL << 2)   /* User-accessible (ring-3 может) */
#define PTE_PS            (1ULL << 7)   /* Page Size: 2 МиБ / 1 ГиБ       */
/* CoW: бит 9, свободен для софта. CoW-страница — present, PTE_W=0,
   PTE_COW=1; #PF с PF_W и PTE_COW=1 -> копия. */
#define PTE_COW           (1ULL << 9)
#define PTE_NX            (1ULL << 63)  /* No-Execute (нужен EFER.NXE)    */
#define PTE_ADDR          0x000FFFFFFFFFF000ULL  /* маска физического адреса */

#endif /* X86_64_PGTABLE_H */
