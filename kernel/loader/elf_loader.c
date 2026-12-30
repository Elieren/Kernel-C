#include "elf_loader.h"
#include <asm/elf.h>

#include "mm/malloc/malloc.h"
#include "mm/pmm/pmm.h"
#include "mm/vma.h"
#include "lib/string/string.h"

#define ELF_MAX_PHNUM 64u
#define ELF_MAX_IMAGE_SIZE (64u * 1024u * 1024u) // 64 МиБ

static int validate_header(const Elf_Ehdr *eh, size_t file_size)
{
    if (file_size < sizeof(Elf_Ehdr))
        return ELF_ERR_TOO_SMALL;

    if (eh->e_ident[EI_MAG0] != ELFMAG0 || eh->e_ident[EI_MAG1] != ELFMAG1 ||
        eh->e_ident[EI_MAG2] != ELFMAG2 || eh->e_ident[EI_MAG3] != ELFMAG3)
        return ELF_ERR_BAD_MAGIC;

    if (eh->e_ident[EI_CLASS] != ELF_ARCH_CLASS)
        return ELF_ERR_BAD_CLASS;

    if (eh->e_ident[EI_DATA] != ELF_ARCH_DATA)
        return ELF_ERR_BAD_ENDIAN;

    if (eh->e_ident[EI_VERSION] != EV_CURRENT)
        return ELF_ERR_BAD_VERSION;

    if (eh->e_machine != ELF_ARCH_MACHINE)
        return ELF_ERR_BAD_MACHINE;

    // ET_DYN не поддерживается: требует динамической линковки.
    if (eh->e_type != ET_EXEC)
        return ELF_ERR_BAD_TYPE;

    if (eh->e_phentsize != 0 && eh->e_phentsize < sizeof(Elf_Phdr))
        return ELF_ERR_BAD_PHDR_TAB;

    if (eh->e_phnum == 0 || eh->e_phnum > ELF_MAX_PHNUM)
        return ELF_ERR_NO_LOAD_SEGS;

    // Проверка: таблица program-заголовков не выходит за файл и не переполняется.
    Elf_Addr phtab_bytes = (Elf_Addr)eh->e_phnum * (Elf_Addr)sizeof(Elf_Phdr);
    if (phtab_bytes / sizeof(Elf_Phdr) != (Elf_Addr)eh->e_phnum)
        return ELF_ERR_BAD_PHDR_TAB;

    if (eh->e_phoff > (Elf_Addr)file_size ||
        phtab_bytes > (Elf_Addr)file_size - eh->e_phoff)
        return ELF_ERR_BAD_PHDR_TAB;

    /* Точка входа не должна попадать на страницу 0. */
    if (eh->e_entry < MM_MMAP_MIN_ADDR)
        return ELF_ERR_BAD_ENTRY;

    return ELF_LOAD_OK;
}

/* Права сегмента (W|X) по p_flags; чтение подразумевается всегда. */
static uint32_t seg_prot(const Elf_Phdr *ph)
{
    uint32_t p = ((ph->p_flags & PF_W) ? VMA_W : 0u) |
                 ((ph->p_flags & PF_X) ? VMA_X : 0u);
    /* Сегмент без R/W/X — как PROT_NONE, а не read-only. */
    if (!(ph->p_flags & (PF_R | PF_W | PF_X)))
        p |= VMA_PROT_NONE;
    return p;
}

int elf_load_into_mm(mm_t *mm, const void *file_data, size_t file_size,
                     elf_mm_image_t *out)
{
    if (!mm || !mm->pt_root || !file_data || !out)
        return ELF_ERR_TOO_SMALL;

    const Elf_Ehdr *eh = (const Elf_Ehdr *)file_data;

    int rc = validate_header(eh, file_size);
    if (rc != ELF_LOAD_OK)
        return rc;

    const Elf_Phdr *phdrs =
        (const Elf_Phdr *)((const unsigned char *)file_data + eh->e_phoff);

    // Проход 1: проверить PT_LOAD-сегменты, вычислить границы образа.
    int have_load = 0;
    uint64_t min_vaddr = 0;
    uint64_t max_end = 0;

    for (Elf_Half i = 0; i < eh->e_phnum; i++)
    {
        const Elf_Phdr *ph = &phdrs[i];

        if (ph->p_type != PT_LOAD)
            continue;

        if (ph->p_filesz > ph->p_memsz)
            return ELF_ERR_BAD_SEGMENT;

        if (ph->p_offset > (Elf_Addr)file_size)
            return ELF_ERR_BAD_SEGMENT;
        if (ph->p_filesz > (Elf_Addr)file_size - ph->p_offset)
            return ELF_ERR_BAD_SEGMENT;

        uint64_t seg_end = ph->p_vaddr + (uint64_t)ph->p_memsz;
        if (seg_end < (uint64_t)ph->p_vaddr)
            return ELF_ERR_OVERFLOW;

        // W^X
        if ((ph->p_flags & PF_W) && (ph->p_flags & PF_X))
            return ELF_ERR_WX_SEGMENT;

        /* W^X также через vma_check_prot. */
        if (vma_check_prot(seg_prot(ph)) != 0)
            return ELF_ERR_WX_SEGMENT;

        if (ph->p_memsz == 0)
            continue;

        /* Ниже mmap_min_addr не мапим. */
        if ((uint64_t)ph->p_vaddr < MM_MMAP_MIN_ADDR)
            return ELF_ERR_BAD_SEGMENT;

        /* Сегмент целиком в user-половине. */
        if ((uint64_t)ph->p_vaddr >= USER_TOP || seg_end > USER_TOP)
            return ELF_ERR_BAD_SEGMENT;

        if (!have_load || (uint64_t)ph->p_vaddr < min_vaddr)
            min_vaddr = (uint64_t)ph->p_vaddr;
        if (seg_end > max_end)
            max_end = seg_end;

        have_load = 1;
    }

    if (!have_load)
        return ELF_ERR_NO_LOAD_SEGS;

    if (max_end <= min_vaddr)
        return ELF_ERR_OVERFLOW;

    uint64_t span = PAGE_ALIGN_UP(max_end) - PAGE_ALIGN_DOWN(min_vaddr);
    if (span == 0 || span > (uint64_t)ELF_MAX_IMAGE_SIZE)
        return ELF_ERR_OVERFLOW;

    for (Elf_Half i = 0; i < eh->e_phnum; i++)
    {
        const Elf_Phdr *ph = &phdrs[i];

        if (ph->p_type != PT_LOAD || ph->p_memsz == 0)
            continue;

        uint32_t prot = seg_prot(ph);
        uint64_t p_start = PAGE_ALIGN_DOWN((uint64_t)ph->p_vaddr);
        uint64_t p_end = PAGE_ALIGN_UP((uint64_t)ph->p_vaddr +
                                       (uint64_t)ph->p_memsz);


        if (vma_insert(mm, p_start, p_end, prot, 0) != VMA_OK)
            return ELF_ERR_BAD_VMA;

        for (uint64_t va = p_start; va < p_end; va += PAGE_SIZE)
        {
            uint64_t pa = pmm_alloc_pages_zeroed(0, PMM_ZONE_MASK_KERNEL_PHYS);
            if (!pa)
                return ELF_ERR_NO_MEMORY;


            uint64_t seg_at = (uint64_t)ph->p_vaddr > va ? (uint64_t)ph->p_vaddr : va;
            size_t page_off = (size_t)(seg_at - va);
            size_t seg_off = (size_t)(seg_at - (uint64_t)ph->p_vaddr);

            if (seg_off < (size_t)ph->p_filesz)
            {
                size_t n = (size_t)ph->p_filesz - seg_off;
                if (n > PAGE_SIZE - page_off)
                    n = PAGE_SIZE - page_off;
                memcpy((uint8_t *)phys_to_virt(pa) + page_off,
                       (const uint8_t *)file_data + ph->p_offset + seg_off, n);
            }

            if (paging_get_user_page(mm->pt_root, va, NULL, NULL))
            {
                pmm_free_pages(pa, 0);
                return ELF_ERR_BAD_SEGMENT;
            }

            if (!paging_set_user_page(mm->pt_root, va, pa, prot))
            {
                pmm_free_pages(pa, 0);
                return ELF_ERR_BAD_SEGMENT;
            }

            mm->rss_pages++;
        }
    }


    vma_t *ev = vma_find(mm, eh->e_entry);
    if (!ev || !(ev->prot & VMA_X))
        return ELF_ERR_BAD_ENTRY;

    out->entry = eh->e_entry;
    out->brk_start = PAGE_ALIGN_UP(max_end);
    out->load_min = min_vaddr;
    out->load_max = max_end;

    return ELF_LOAD_OK;
}



#define stack_kva(mm, va) mm_kva((mm), (va))

int elf_load_stack(mm_t *mm, char *const *argv, int argc, elf_stack_t *out)
{
    if (!mm || !mm->pt_root || !out || argc < 0 || argc > ELF_MAX_ARGC)
        return ELF_ERR_BAD_SEGMENT;
    if (argc > 0 && !argv)
        return ELF_ERR_BAD_SEGMENT;

    uint64_t vma_lo = USER_TOP - mm->stack_limit;
    if (vma_insert(mm, vma_lo, USER_TOP, VMA_W,
                   VMA_GROWSDOWN | VMA_ANON) != VMA_OK)
        return ELF_ERR_BAD_VMA;


    uint64_t mapped_lo = USER_TOP - (uint64_t)ELF_STACK_INIT_PAGES * PAGE_SIZE;

    for (uint64_t va = mapped_lo; va < USER_TOP; va += PAGE_SIZE)
    {
        uint64_t pa = pmm_alloc_pages_zeroed(0, PMM_ZONE_MASK_KERNEL_PHYS);
        if (!pa)
            return ELF_ERR_NO_MEMORY;

        if (!paging_set_user_page(mm->pt_root, va, pa, VMA_W))
        {
            pmm_free_pages(pa, 0);
            return ELF_ERR_BAD_SEGMENT;
        }

        mm->rss_pages++;
    }

    uint64_t sp = USER_TOP;
    uint64_t arg_va[ELF_MAX_ARGC];

    for (int i = argc - 1; i >= 0; i--)
    {
        size_t len = strlen(argv[i]) + 1;

        if (len > (size_t)(sp - mapped_lo))
            return ELF_ERR_OVERFLOW;
        sp -= len;

        /* Строка может пересекать границу страниц: копируем постранично
           (mm_kva даёт адрес только одной физической страницы). */
        size_t done = 0;
        while (done < len)
        {
            uint64_t va = sp + done;
            size_t chunk = PAGE_SIZE - (size_t)(va & (PAGE_SIZE - 1));
            if (chunk > len - done)
                chunk = len - done;
            void *dst = stack_kva(mm, va);
            if (!dst)
                return ELF_ERR_OVERFLOW;
            memcpy(dst, argv[i] + done, chunk);
            done += chunk;
        }
        arg_va[i] = sp;
    }

    sp &= ~7ULL;                             /* выровнять таблицу до 8 */

    uint64_t table_bytes = (uint64_t)(argc + 1) * sizeof(uint64_t);
    if (table_bytes > sp - mapped_lo)
        return ELF_ERR_OVERFLOW;
    sp -= table_bytes;

    uint64_t argv_va = sp;

    for (int i = 0; i < argc; i++)
    {
        void *dst = stack_kva(mm, argv_va + (uint64_t)i * sizeof(uint64_t));
        if (!dst)
            return ELF_ERR_OVERFLOW;
        *(uint64_t *)dst = arg_va[i];
    }
    {
        void *dst = stack_kva(mm, argv_va + (uint64_t)argc * sizeof(uint64_t));
        if (!dst)
            return ELF_ERR_OVERFLOW;
        *(uint64_t *)dst = 0;                /* argv[argc] = NULL */
    }


    uint64_t rsp = arch_elf_initial_sp(sp);
    if (rsp < mapped_lo || rsp >= argv_va)
        return ELF_ERR_OVERFLOW;

    out->initial_sp = rsp;
    out->argv_va = argv_va;
    out->stack_lo = mapped_lo;
    out->stack_hi = USER_TOP;
    return ELF_LOAD_OK;
}

const char *elf_load_status_str(int status)
{
    switch (status)
    {
    case ELF_LOAD_OK:
        return "ok";
    case ELF_ERR_TOO_SMALL:
        return "file too small to contain an ELF header";
    case ELF_ERR_BAD_MAGIC:
        return "bad ELF magic";
    case ELF_ERR_BAD_CLASS:
        return "ELF class does not match architecture";
    case ELF_ERR_BAD_ENDIAN:
        return "ELF data encoding does not match architecture";
    case ELF_ERR_BAD_VERSION:
        return "unsupported ELF version";
    case ELF_ERR_BAD_MACHINE:
        return "e_machine does not match architecture";
    case ELF_ERR_BAD_TYPE:
        return "not ET_EXEC (static executable)";
    case ELF_ERR_BAD_PHDR_TAB:
        return "program header table out of file bounds";
    case ELF_ERR_NO_LOAD_SEGS:
        return "no PT_LOAD segments";
    case ELF_ERR_BAD_SEGMENT:
        return "PT_LOAD segment out of file bounds or below mmap_min_addr";
    case ELF_ERR_OVERFLOW:
        return "integer overflow while sizing image";
    case ELF_ERR_NO_MEMORY:
        return "out of memory";
    case ELF_ERR_BAD_ENTRY:
        return "e_entry outside executable segments (or below mmap_min_addr)";
    case ELF_ERR_WX_SEGMENT:
        return "segment or page both writable and executable (W^X)";
    case ELF_ERR_BAD_VMA:
        return "VMA insert failed (overlap or vma_limit)";
    default:
        return "unknown elf_load_status_t";
    }
}
