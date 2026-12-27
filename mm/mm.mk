# =============================================================================
# Управление памятью
# =============================================================================

MM_C_SRCS := \
	mm/dmap/dmap.c \
	mm/dma/dma.c \
	mm/fault.c \
	mm/layout.c \
	mm/malloc/malloc.c \
	mm/mm_struct.c \
	mm/memblock/memblock.c \
	mm/memmap/memmap.c \
	mm/mmap.c \
	mm/mmio/mmio.c \
	mm/paging/paging.c \
	mm/pmm/pmm.c \
	mm/uaccess/uaccess.c \
	mm/vma.c \
	mm/vmalloc/vmalloc.c

SRCS_C += $(MM_C_SRCS)