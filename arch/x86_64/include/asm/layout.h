#ifndef X86_64_LAYOUT_H
#define X86_64_LAYOUT_H

/* Раскладка виртуальных адресов x86_64: user, direct map, vmalloc, MMIO,
   higher-half образ ядра. */

/* Нижняя половина PML4 (слоты 0..255): только user.
   Последняя страница половины не выдаётся: int 0x80 в её конце сохранил бы
   неканонический RIP, и iretq упал бы с #GP уже в ядре. */
#define USER_TOP          0x00007FFFFFFFF000ULL

#define DIRECT_MAP_BASE   0xFFFF800000000000ULL
#define DIRECT_MAP_SIZE   0x0000400000000000ULL  /* 64 ТиБ */
#define DIRECT_MAP_END    (DIRECT_MAP_BASE + DIRECT_MAP_SIZE)

/* vmalloc, стеки ядра, per-CPU. PML4[384..447] = 32 ТиБ. */
#define VMALLOC_BASE      0xFFFFC00000000000ULL
#define VMALLOC_SIZE      0x0000200000000000ULL  /* 32 ТиБ */
#define VMALLOC_END       (VMALLOC_BASE + VMALLOC_SIZE)

/* Окно MMIO (LAPIC, IOAPIC, framebuffer, PCI BAR). PML4[448..479] = 16 ТиБ. */
#define MMIO_BASE         0xFFFFE00000000000ULL
#define MMIO_SIZE         0x0000100000000000ULL  /* 16 ТиБ */
#define MMIO_END          (MMIO_BASE + MMIO_SIZE)

#define KERNEL_VMA        0xFFFFFFFF80000000ULL  /* база «окна» ядра          */
#define KERNEL_LINK_BASE  0xFFFFFFFF80100000ULL  /* VMA первой высокой секции */
#define KERNEL_VIRT_BASE  KERNEL_VMA

#endif /* X86_64_LAYOUT_H */
