/* Bump-аллокатор физической памяти: BSP, до появления pmm. */
#include "mm/memblock/memblock.h"
#include "mm/layout.h"

/* Границы образа ядра. */
extern char _kernel_start[];
extern char _kernel_end[];

/* Единица аллокации — страница. */
#define MB_PAGE_SIZE 4096ULL

/* Слотов вдвое больше, чем регионов карты: резерв может добавить слот. */
#define MEMBLOCK_MAX_RANGES (2u * (uint32_t)BOOT_MAX_REGIONS)

typedef struct
{
    uint64_t start; /* выровнен по 4 КиБ; start < end — живой */
    uint64_t end;
} mb_range_t;

static mb_range_t g_ranges[MEMBLOCK_MAX_RANGES];
static uint32_t g_range_count;   /* занятых слотов (включая пустые) */
static uint32_t g_init_ranges;   /* сколько USABLE-регионов было на входе */
static uint64_t g_total;         /* всего usable на входе */
static uint64_t g_reserved;      /* вырезано резервом */
static uint64_t g_allocated;     /* потреблено аллокатором (с выравниванием) */
static bool g_inited;
static bool g_finalized;
static uint32_t g_dropped;       /* слотов не хватило */


static inline uint64_t mb_align_down(uint64_t x, uint64_t a)
{
    return x & ~(a - 1);
}

/* Сложение с насыщением: переполнение -> UINT64_MAX */
static inline uint64_t mb_add_sat(uint64_t x, uint64_t y)
{
    return (x > UINT64_MAX - y) ? UINT64_MAX : x + y;
}

/* x вверх до кратного a; false — переполнение 64 бит */
static inline bool mb_align_up_safe(uint64_t x, uint64_t a, uint64_t *out)
{
    if (x > UINT64_MAX - (a - 1))
        return false;
    *out = (x + a - 1) & ~(a - 1);
    return true;
}

/* base+size вверх до страницы, без переполнения */
static inline uint64_t mb_page_up_end(uint64_t base, uint64_t size)
{
    uint64_t e = mb_add_sat(base, size);
    if (e > UINT64_MAX - (MB_PAGE_SIZE - 1))
        return UINT64_MAX;
    return (e + MB_PAGE_SIZE - 1) & ~(MB_PAGE_SIZE - 1);
}

/* align — степень двойки, минимум 4 КиБ; 0 и не-степень двойки -> 4 КиБ. */
static uint64_t mb_normalize_align(size_t align)
{
    uint64_t a = (uint64_t)align;

    if (a < MB_PAGE_SIZE || (a & (a - 1)) != 0)
        return MB_PAGE_SIZE;
    return a;
}


/* Вырезать [r0, r1) из свободных; вернуть число байт. */
static uint64_t mb_cut(uint64_t r0, uint64_t r1)
{
    if (r1 <= r0)
        return 0;

    uint64_t removed = 0;
    uint32_t n = g_range_count;

    for (uint32_t i = 0; i < n; i++)
    {
        mb_range_t *r = &g_ranges[i];
        if (r->start >= r->end)
            continue;

        /* диапазон целиком вне резерва */
        if (r->end <= r0 || r->start >= r1)
            continue;

        uint64_t a = r->start;
        uint64_t b = r->end;
        uint64_t ma = (a > r0) ? a : r0;
        uint64_t mb = (b < r1) ? b : r1;

        if (mb > ma)
            removed += mb - ma;

        if (a < r0)
        {
            /* резерв в середине/конце: диапазон обрезается сверху */
            r->end = r0;
            if (b > r1)
            {
                /* хвост после резерва — в новый слот */
                if (g_range_count < MEMBLOCK_MAX_RANGES)
                {
                    g_ranges[g_range_count].start = r1;
                    g_ranges[g_range_count].end = b;
                    g_range_count++;
                }
                else
                {
                    g_dropped++;
                }
            }
        }
        else if (b > r1)
        {
            /* резерв в начале диапазона: поднимаем start */
            r->start = r1;
        }
        else
        {
            r->start = r->end;
        }
    }

    return removed;
}


/* Вставками: слотов <= 256, qsort в lib/string нет. */
static void mb_sort_ranges(void)
{
    for (uint32_t i = 1; i < g_range_count; i++)
    {
        mb_range_t v = g_ranges[i];
        uint32_t j = i;
        while (j > 0 && g_ranges[j - 1].start > v.start)
        {
            g_ranges[j] = g_ranges[j - 1];
            j--;
        }
        g_ranges[j] = v;
    }
}

/* Убрать пустые и слить смежные диапазоны. */
static void mb_compact_ranges(void)
{
    uint32_t w = 0;

    for (uint32_t i = 0; i < g_range_count; i++)
    {
        if (g_ranges[i].start >= g_ranges[i].end)
            continue;

        if (w > 0 && g_ranges[w - 1].end == g_ranges[i].start)
        {
            g_ranges[w - 1].end = g_ranges[i].end;
            continue;
        }

        g_ranges[w++] = g_ranges[i];
    }

    g_range_count = w;
}


void memblock_init(const boot_info_t *bi)
{
    g_range_count = 0;
    g_init_ranges = 0;
    g_total = 0;
    g_reserved = 0;
    g_allocated = 0;
    g_dropped = 0;
    g_finalized = false;
    g_inited = false;

    if (!bi)
        return;

    for (uint32_t i = 0; i < bi->region_count && i < (uint32_t)BOOT_MAX_REGIONS; i++)
    {
        const boot_mem_region_t *r = &bi->regions[i];
        if (r->type != BOOT_MEM_USABLE || r->size == 0)
            continue; /* ACPI-регионы не берём */

        uint64_t a = mb_align_down(r->base, MB_PAGE_SIZE);
        uint64_t e = mb_page_up_end(r->base, r->size);
        uint64_t be = mb_align_down(e, MB_PAGE_SIZE);

        if (be <= a)
            continue;

        if (g_range_count >= MEMBLOCK_MAX_RANGES)
        {
            g_dropped++;
            continue;
        }

        g_ranges[g_range_count].start = a;
        g_ranges[g_range_count].end = be;
        g_range_count++;
        g_total += be - a;
    }

    mb_sort_ranges();
    mb_compact_ranges();
    g_init_ranges = g_range_count;
    g_inited = true;

/* Вырезать образ ядра, если он попал в USABLE. */
    {
/* символы образа -> физические адреса */
        uint64_t ks = virt_to_phys(_kernel_start);
        uint64_t ke = virt_to_phys(_kernel_end);
        if (ke > ks)
            g_reserved += mb_cut(mb_align_down(ks, MB_PAGE_SIZE),
                                 mb_page_up_end(ke, 0));
    }

}


void memblock_reserve(uint64_t base, uint64_t size)
{
    if (!g_inited || size == 0)
        return;

    uint64_t r0 = mb_align_down(base, MB_PAGE_SIZE);
    uint64_t r1 = mb_page_up_end(base, size);
    if (r1 <= r0)
        return;

    g_reserved += mb_cut(r0, r1);
    mb_compact_ranges();
}

void memblock_reserve_range(uint64_t base, uint64_t size)
{
    memblock_reserve(base, size);
}

/* Вернуть последний выданный кусок (LIFO); иначе игнорировать. */
void memblock_free(uint64_t base, uint64_t size)
{
    if (!g_inited || size == 0)
        return;

    uint64_t a = mb_align_down(base, MB_PAGE_SIZE);
    uint64_t b = mb_page_up_end(base, size);
    if (b <= a)
        return;

    for (uint32_t i = 0; i < g_range_count; i++)
    {
        mb_range_t *r = &g_ranges[i];
        if (r->start != b)
            continue;

        uint64_t back = b - a;
        r->start = a;
        g_allocated = (g_allocated > back) ? (g_allocated - back) : 0;
        mb_compact_ranges();
        return;
    }
    /* не примыкает — игнорируем */
}


uint64_t memblock_alloc_phys(size_t size, size_t align, uint64_t max_addr)
{
    if (!g_inited || g_finalized || size == 0)
        return 0;

    uint64_t a_align = mb_normalize_align(align);
    uint64_t need = 0;

    if (!mb_align_up_safe((uint64_t)size, MB_PAGE_SIZE, &need))
        return 0; /* size -> переполнение */

    for (uint32_t i = 0; i < g_range_count; i++)
    {
        mb_range_t *r = &g_ranges[i];
        if (r->start >= r->end)
            continue;

        uint64_t a = 0;
        if (!mb_align_up_safe(r->start, a_align, &a))
            continue; /* переполнение при выравнивании */
        if (a >= r->end)
            continue;
        if (need > r->end - a)
            continue; /* не влезает по размеру */
        if (max_addr && (a > max_addr || need > max_addr - a))
            continue; /* выше верхней границы */

        /* Выравнивание тоже расходует память. */
        g_allocated += (a - r->start) + need;
        r->start = a + need;
        return a;
    }

    return 0;
}

void *memblock_alloc(size_t size, size_t align)
{
    return phys_to_virt(memblock_alloc_phys(size, align, 0));
}


uint64_t memblock_avail(void)
{
    uint64_t sum = 0;

    for (uint32_t i = 0; i < g_range_count; i++)
        if (g_ranges[i].start < g_ranges[i].end)
            sum += g_ranges[i].end - g_ranges[i].start;

    return sum;
}

bool memblock_available(uint32_t index, uint64_t *start, uint64_t *end)
{
    uint32_t seen = 0;

    for (uint32_t i = 0; i < g_range_count; i++)
    {
        if (g_ranges[i].start >= g_ranges[i].end)
            continue;

        if (seen == index)
        {
            if (start)
                *start = g_ranges[i].start;
            if (end)
                *end = g_ranges[i].end;
            return true;
        }
        seen++;
    }

    return false;
}

uint32_t memblock_available_count(void)
{
    uint32_t n = 0;

    for (uint32_t i = 0; i < g_range_count; i++)
        if (g_ranges[i].start < g_ranges[i].end)
            n++;

    return n;
}



void memblock_finalize(void)
{
    if (g_finalized)
        return;

    g_finalized = true;

}

bool memblock_finalized(void)
{
    return g_finalized;
}


void memblock_get_stats(memblock_stats_t *st)
{
    if (!st)
        return;

    st->total = g_total;
    st->reserved = g_reserved;
    st->allocated = g_allocated;
    st->avail = memblock_avail();
    st->ranges = memblock_available_count();
    st->init_ranges = g_init_ranges;
}
