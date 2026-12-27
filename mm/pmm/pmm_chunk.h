#ifndef MM_PMM_CHUNK_H
#define MM_PMM_CHUNK_H

#include <stdint.h>

/* Чанки struct page по 1 GiB физики (4 MiB metadata); PFN 32-битный, 0xFFFFFFFF = PMM_PFN_NONE. */
#define PMM_META_CHUNK_SHIFT      30u /* log2(байт физики на chunk) */
#define PMM_META_CHUNK_PFN_SHIFT  (PMM_META_CHUNK_SHIFT - 12u) /* 18 */
#define PMM_META_CHUNK_PAGES      (1ULL << PMM_META_CHUNK_PFN_SHIFT)
#define PMM_MAX_PAGES             ((1ULL << 32) - 1ULL)
#define PMM_META_MAX_CHUNKS       ((PMM_MAX_PAGES + PMM_META_CHUNK_PAGES - 1ULL) / \
                                   PMM_META_CHUNK_PAGES)

static inline uint64_t pmm_meta_chunk_index(uint64_t pfn)
{
    return pfn >> PMM_META_CHUNK_PFN_SHIFT;
}

static inline uint64_t pmm_meta_chunk_offset(uint64_t pfn)
{
    return pfn & (PMM_META_CHUNK_PAGES - 1ULL);
}

static inline uint64_t pmm_meta_chunk_first_pfn(uint64_t chunk_index)
{
    return chunk_index << PMM_META_CHUNK_PFN_SHIFT;
}

#endif /* MM_PMM_CHUNK_H */
