#ifndef KERNEL_LOADER_ELF_LOADER_H
#define KERNEL_LOADER_ELF_LOADER_H

#include <stddef.h>
#include <stdint.h>

#include "mm/paging/paging.h"
#include "mm/mm_struct.h"

/* Загрузчик статических ELF64: PT_LOAD раскладываются по p_vaddr в VMA,
   стек — сверху user-пространства. */

// Коды результата; ELF_LOAD_OK == 0, ошибки — отрицательные.
typedef enum
{
    ELF_LOAD_OK         =  0,
    ELF_ERR_TOO_SMALL   = -1,  // файл меньше ELF-заголовка
    ELF_ERR_BAD_MAGIC   = -2,  // нет сигнатуры 0x7F 'E' 'L' 'F'
    ELF_ERR_BAD_CLASS   = -3,  // разрядность не совпадает с архитектурой
    ELF_ERR_BAD_ENDIAN  = -4,  // порядок байт не совпадает с архитектурой
    ELF_ERR_BAD_VERSION = -5,  // неверная версия ELF
    ELF_ERR_BAD_MACHINE = -6,  // e_machine не совпадает с архитектурой
    ELF_ERR_BAD_TYPE    = -7,  // не ET_EXEC
    ELF_ERR_BAD_PHDR_TAB= -8,  // таблица program-заголовков выходит за файл
    ELF_ERR_NO_LOAD_SEGS= -9,  // нет PT_LOAD-сегментов
    ELF_ERR_BAD_SEGMENT = -10, // PT_LOAD-сегмент вне файла/ниже mmap_min_addr
    ELF_ERR_OVERFLOW    = -11, // переполнение / образ больше ELF_MAX_IMAGE_SIZE
    ELF_ERR_NO_MEMORY   = -12, // pmm/malloc вернул NULL
    ELF_ERR_BAD_ENTRY   = -13, // e_entry не в исполняемом сегменте
    ELF_ERR_WX_SEGMENT  = -14, // W и X на одном сегменте или странице
    ELF_ERR_BAD_VMA     = -15, // VMA не вставилась/страница уже замаплена
} elf_load_status_t;


#define ELF_MAX_ARGC 64


#define ELF_STACK_INIT_PAGES 8u

typedef struct
{
    uint64_t entry;      // e_entry (user VA, >= 0x400000)
    uint64_t brk_start;  // PAGE_ALIGN_UP(max p_vaddr + p_memsz)
    uint64_t load_min;   // min p_vaddr
    uint64_t load_max;   // max (p_vaddr + p_memsz)
} elf_mm_image_t;


typedef struct
{
    uint64_t initial_sp; // начальный RSP (ABI: (sp & ~0xF) - 8)
    uint64_t argv_va;   // user VA массива argv[] (argv[argc] == NULL)
    uint64_t stack_lo;  // низ ЗАМАПЛЕННОЙ части стека
    uint64_t stack_hi;  // вершина стека (USER_TOP)
} elf_stack_t;

int elf_load_into_mm(mm_t *mm, const void *file_data, size_t file_size,
                     elf_mm_image_t *out);

int elf_load_stack(mm_t *mm, char *const *argv, int argc, elf_stack_t *out);

// Возвращает строковое описание кода результата.
const char *elf_load_status_str(int status);

#endif // KERNEL_LOADER_ELF_LOADER_H
