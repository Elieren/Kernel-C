// карта физической памяти: сортировка, слияние, вырезание резервов
#include "mm/memmap/memmap.h"
#include <string.h>
#include "mm/layout.h"
#include "arch/x86_64/boot/mb2/mb2.h"

extern char _kernel_start[];
extern char _kernel_end[];

/* рабочий буфер: резерв режет регион на три */
#define MEMMAP_WORK_MAX (3 * BOOT_MAX_REGIONS)

static boot_mem_region_t g_work[MEMMAP_WORK_MAX];

/* байты USABLE, вырезанные резервом, и номинальные размеры диапазонов */
static uint64_t g_resv_low_bytes = 0;
static uint64_t g_resv_kernel_bytes = 0;
static uint64_t g_resv_mb2_bytes = 0;
static uint64_t g_resv_modules_bytes = 0;
static uint64_t g_resv_fb_bytes = 0;
static uint64_t g_resv_low_nom = 0;
static uint64_t g_resv_kernel_nom = 0;
static uint64_t g_resv_mb2_nom = 0;
static uint64_t g_resv_modules_nom = 0;
static uint64_t g_resv_fb_nom = 0;
static uint64_t g_usable_before_reserves = 0;
static uint32_t g_dropped_regions = 0;
static bool g_fallback_used = false;


static inline uint64_t align_down(uint64_t x, uint64_t a)
{
    return x & ~(a - 1);
}

static inline uint64_t align_up(uint64_t x, uint64_t a)
{
    return (x + (a - 1)) & ~(a - 1);
}

/* тип записи MB2 -> BOOT_MEM_* */
static uint32_t map_mb2_type(uint32_t raw)
{
    switch (raw)
    {
    case MB2_MMAP_TYPE_AVAILABLE:
        return BOOT_MEM_USABLE;
    case MB2_MMAP_TYPE_ACPI_RECLAIM:
        return BOOT_MEM_ACPI;
    case MB2_MMAP_TYPE_ACPI_NVS:
        return BOOT_MEM_ACPI_NVS;
    case MB2_MMAP_TYPE_BAD:
        return BOOT_MEM_BAD;
    default:
        return BOOT_MEM_RESERVED;
    }
}


/* тип куска под резервом: usable -> new_type, остальные не меняются */
static uint32_t reserve_type(uint32_t cur, uint32_t new_type)
{
    return (cur == BOOT_MEM_USABLE) ? new_type : cur;
}

/* убрать пустые, слить смежные одинакового типа; при переполнении сжать не-USABLE */
static uint32_t compact_regions(boot_mem_region_t *arr, uint32_t n)
{
    uint32_t w = 0;

    for (uint32_t i = 0; i < n; i++)
    {
        if (arr[i].size == 0)
            continue;

        if (w > 0)
        {
            boot_mem_region_t *p = &arr[w - 1];
            uint64_t pend = p->base + p->size;
            if (pend >= p->base && pend == arr[i].base && p->type == arr[i].type)
            {
                p->size += arr[i].size;
                continue;
            }
        }

        arr[w++] = arr[i];
    }

    /* переполнение boot_info: сливаем смежные не-USABLE */
    while (w > BOOT_MAX_REGIONS)
    {
        bool merged = false;
        for (uint32_t i = 0; i + 1 < w; i++)
        {
            if (arr[i].base + arr[i].size != arr[i + 1].base)
                continue;
            if (arr[i].type == BOOT_MEM_USABLE || arr[i + 1].type == BOOT_MEM_USABLE)
                continue;

            arr[i].size += arr[i + 1].size;
            arr[i].type = BOOT_MEM_RESERVED;
            arr[i].raw = 0;
            for (uint32_t k = i + 1; k + 1 < w; k++)
                arr[k] = arr[k + 1];
            w--;
            merged = true;
            break;
        }

        if (merged)
            continue;

        /* всё USABLE — сливаем смежные USABLE */
        for (uint32_t i = 0; i + 1 < w; i++)
        {
            if (arr[i].type == BOOT_MEM_USABLE && arr[i + 1].type == BOOT_MEM_USABLE &&
                arr[i].base + arr[i].size == arr[i + 1].base)
            {
                arr[i].size += arr[i + 1].size;
                for (uint32_t k = i + 1; k + 1 < w; k++)
                    arr[k] = arr[k + 1];
                w--;
                merged = true;
                break;
            }
        }

        if (merged)
            continue;

        /* нечего слить — отбрасываем последний регион */
        w--;
        g_dropped_regions++;
    }

    return w;
}

static void sort_regions(boot_mem_region_t *arr, uint32_t n)
{
    for (uint32_t i = 1; i < n; i++)
    {
        boot_mem_region_t v = arr[i];
        uint32_t j = i;
        while (j > 0 && arr[j - 1].base > v.base)
        {
            arr[j] = arr[j - 1];
            j--;
        }
        arr[j] = v;
    }
}

static uint64_t region_end(const boot_mem_region_t *r)
{
    uint64_t end = r->base + r->size;
    return end < r->base ? ~0ULL : end;
}

/* Чем больше, тем строже: при пересечении побеждает строгий тип. */
static uint32_t type_rank(uint32_t type)
{
    switch (type)
    {
    case BOOT_MEM_USABLE:   return 0;
    case BOOT_MEM_ACPI:     return 1;
    case BOOT_MEM_ACPI_NVS: return 2;
    case BOOT_MEM_BAD:      return 4;
    default:                return 3;
    }
}

/* убрать пересечения: каждому отрезку между границами — самый строгий из
   накрывающих его типов. Иначе reserved внутри usable терялся бы. */
static uint32_t resolve_overlaps(boot_mem_region_t *arr, uint32_t n)
{
    static uint64_t edge[2 * MEMMAP_WORK_MAX];
    static boot_mem_region_t res[MEMMAP_WORK_MAX];
    uint32_t ne = 0, w = 0;

    for (uint32_t i = 0; i < n; i++)
    {
        if (arr[i].size == 0)
            continue;
        edge[ne++] = arr[i].base;
        edge[ne++] = region_end(&arr[i]);
    }

    for (uint32_t i = 1; i < ne; i++)
    {
        uint64_t v = edge[i];
        uint32_t j = i;
        for (; j > 0 && edge[j - 1] > v; j--)
            edge[j] = edge[j - 1];
        edge[j] = v;
    }

    for (uint32_t k = 0; k + 1 < ne; k++)
    {
        uint64_t a = edge[k], b = edge[k + 1];
        const boot_mem_region_t *best = NULL;

        if (a == b)
            continue;
        for (uint32_t i = 0; i < n; i++)
        {
            if (arr[i].size == 0 || arr[i].base > a || region_end(&arr[i]) < b)
                continue;
            if (!best || type_rank(arr[i].type) > type_rank(best->type))
                best = &arr[i];
        }
        if (!best)
            continue; /* дыра */

        if (w > 0 && region_end(&res[w - 1]) == a && res[w - 1].type == best->type &&
            res[w - 1].raw == best->raw)
        {
            res[w - 1].size += b - a;
            continue;
        }
        if (w >= MEMMAP_WORK_MAX)
            break;
        res[w] = *best;
        res[w].base = a;
        res[w].size = b - a;
        w++;
    }

    for (uint32_t i = 0; i < w; i++)
        arr[i] = res[i];
    return w;
}


void memmap_reserve_range(boot_info_t *bi, uint64_t base, uint64_t size,
                          uint32_t new_type)
{
    if (!bi || size == 0)
        return;

    uint64_t r0 = align_down(base, MEMMAP_PAGE_SIZE);
    uint64_t rend = base + size;
    if (rend < base)
        rend = ~0ULL;
    uint64_t r1 = align_up(rend, MEMMAP_PAGE_SIZE);
    if (r1 <= r0)
        return;

    uint32_t n = bi->region_count;
    if (n > BOOT_MAX_REGIONS)
        n = BOOT_MAX_REGIONS;
    if (n == 0)
        return;

    uint32_t out = 0;

    for (uint32_t i = 0; i < n; i++)
    {
        const boot_mem_region_t *r = &bi->regions[i];
        if (r->size == 0)
            continue;

        uint64_t a = r->base;
        uint64_t b = r->base + r->size;
        if (b < a)
            b = ~0ULL;

        /* регион вне резерва */
        if (b <= r0 || a >= r1)
        {
            if (out < MEMMAP_WORK_MAX)
                g_work[out++] = *r;
            else
                g_dropped_regions++;
            continue;
        }

        /* кусок до резерва */
        if (a < r0 && out < MEMMAP_WORK_MAX)
        {
            g_work[out].base = a;
            g_work[out].size = r0 - a;
            g_work[out].type = r->type;
            g_work[out].raw = r->raw;
            out++;
        }

        uint64_t ma = (a > r0) ? a : r0;
        uint64_t mb = (b < r1) ? b : r1;
        if (mb > ma && out < MEMMAP_WORK_MAX)
        {
            g_work[out].base = ma;
            g_work[out].size = mb - ma;
            g_work[out].type = reserve_type(r->type, new_type);
            g_work[out].raw = r->raw;
            out++;
        }

        /* кусок после резерва */
        if (b > r1 && out < MEMMAP_WORK_MAX)
        {
            g_work[out].base = r1;
            g_work[out].size = b - r1;
            g_work[out].type = r->type;
            g_work[out].raw = r->raw;
            out++;
        }
    }

    out = compact_regions(g_work, out);

    memset(bi->regions, 0, sizeof(bi->regions));
    for (uint32_t i = 0; i < out && i < BOOT_MAX_REGIONS; i++)
        bi->regions[i] = g_work[i];
    bi->region_count = (out > BOOT_MAX_REGIONS) ? BOOT_MAX_REGIONS : out;
}

static uint64_t usable_sum(const boot_info_t *bi)
{
    uint64_t sum = 0;

    if (!bi)
        return 0;
    for (uint32_t i = 0; i < bi->region_count && i < BOOT_MAX_REGIONS; i++)
        if (bi->regions[i].type == BOOT_MEM_USABLE)
            sum += bi->regions[i].size;
    return sum;
}

void memmap_reserve_low_memory(boot_info_t *bi)
{
    uint64_t before = usable_sum(bi);
    memmap_reserve_range(bi, 0, MEMMAP_LOW_RESERVED, BOOT_MEM_RESERVED);
    g_resv_low_nom = MEMMAP_LOW_RESERVED;
    g_resv_low_bytes = before - usable_sum(bi);
}

void memmap_reserve_kernel(boot_info_t *bi)
{
    /* адреса образа ядра — физические */
    uint64_t ks = virt_to_phys(_kernel_start);
    uint64_t ke = virt_to_phys(_kernel_end);
    if (ke <= ks)
        return;

    uint64_t before = usable_sum(bi);
    memmap_reserve_range(bi, ks, ke - ks, BOOT_MEM_RESERVED);
    g_resv_kernel_nom = ke - ks;
    g_resv_kernel_bytes = before - usable_sum(bi);
}

void memmap_reserve_mb2(boot_info_t *bi, uint64_t addr, uint64_t size)
{
    if (addr == 0 || size == 0)
        return;

    uint64_t before = usable_sum(bi);
    memmap_reserve_range(bi, addr, size, BOOT_MEM_RESERVED);
    g_resv_mb2_nom = size;
    g_resv_mb2_bytes = before - usable_sum(bi);
}

void memmap_reserve_modules(boot_info_t *bi, const mb2_module_t *m, uint32_t n)
{
    if (!bi || !m)
        return;

    for (uint32_t i = 0; i < n; i++)
    {
        if (m[i].end <= m[i].start)
            continue;
        uint64_t before = usable_sum(bi);
        memmap_reserve_range(bi, m[i].start, m[i].end - m[i].start, BOOT_MEM_RESERVED);
        g_resv_modules_nom += m[i].end - m[i].start;
        g_resv_modules_bytes += before - usable_sum(bi);
    }
}

/* framebuffer — MMIO: зарезервировать, если попал в USABLE */
static void reserve_framebuffer(boot_info_t *bi)
{
    if (!bi || bi->fb.addr == 0)
        return;

    uint64_t size = 0;
    if (bi->fb.pitch && bi->fb.height)
    {
        size = (uint64_t)bi->fb.pitch * (uint64_t)bi->fb.height;
        if (size / bi->fb.pitch != bi->fb.height)
            size = 0;
    }
    if (size == 0)
        size = fb_calc_size(&bi->fb);
    if (size == 0)
        return;

    uint64_t before = usable_sum(bi);
    memmap_reserve_range(bi, bi->fb.addr, size, BOOT_MEM_RESERVED);
    g_resv_fb_nom = size;
    g_resv_fb_bytes = before - usable_sum(bi);
}


/* кандидат: выравнивание по 4 КиБ и обрезка до MEMMAP_MAX_PHYS */
static uint32_t add_candidate(boot_mem_region_t *arr, uint32_t n,
                              uint64_t base, uint64_t end, uint32_t type, uint32_t raw)
{
    if (n >= MEMMAP_WORK_MAX)
        return n;
    if (end < base)
        end = ~0ULL;
    if (base >= MEMMAP_MAX_PHYS)
        return n;
    if (end > MEMMAP_MAX_PHYS)
        end = MEMMAP_MAX_PHYS;

    uint64_t b = align_up(base, MEMMAP_PAGE_SIZE);
    uint64_t e = align_down(end, MEMMAP_PAGE_SIZE);
    if (e <= b)
        return n;

    arr[n].base = b;
    arr[n].size = e - b;
    arr[n].type = type;
    arr[n].raw = raw;
    return n + 1;
}

int memmap_build(boot_info_t *out,
                 const mb2_mmap_rec_t *raw, uint32_t raw_count,
                 const mb2_module_t *mods, uint32_t mod_count,
                 uint64_t mb2_addr, uint64_t mb2_size)
{
    if (!out)
        return 0;

    memset(out->regions, 0, sizeof(out->regions));
    out->region_count = 0;
    out->usable_count = 0;
    out->usable_bytes = 0;
    out->total_memory = 0;
    out->max_phys_addr = 0;

    g_resv_low_bytes = 0;
    g_resv_kernel_bytes = 0;
    g_resv_mb2_bytes = 0;
    g_resv_modules_bytes = 0;
    g_resv_fb_bytes = 0;
    g_resv_low_nom = 0;
    g_resv_kernel_nom = 0;
    g_resv_mb2_nom = 0;
    g_resv_modules_nom = 0;
    g_resv_fb_nom = 0;
    g_usable_before_reserves = 0;
    g_dropped_regions = 0;
    g_fallback_used = false;

    uint32_t n = 0;

    if (raw && raw_count > 0)
    {
        /* сырые записи MB2 -> кандидаты */
        for (uint32_t i = 0; i < raw_count; i++)
        {
            if (raw[i].len == 0)
                continue;
            uint64_t base = raw[i].addr;
            uint64_t end = base + raw[i].len;
            if (end < base)
                end = ~0ULL;
            n = add_candidate(g_work, n, base, end,
                              map_mb2_type(raw[i].type), raw[i].type);
        }
    }
    else
    {
        /* тега 6 нет — карта по basic meminfo */
        uint32_t lo = 0, hi = 0;

        g_fallback_used = true;
        if (get_meminfo(&lo, &hi))
        {
            if (lo)
                n = add_candidate(g_work, n, 0, (uint64_t)lo * 1024, BOOT_MEM_USABLE, 0);
            if (hi)
                n = add_candidate(g_work, n, MEMMAP_LOW_RESERVED,
                                  MEMMAP_LOW_RESERVED + (uint64_t)hi * 1024,
                                  BOOT_MEM_USABLE, 0);
        }
    }

    if (n == 0)
        return 0;

    /* сортировка, устранение пересечений, слияние */
    sort_regions(g_work, n);
    n = resolve_overlaps(g_work, n);
    n = compact_regions(g_work, n);

    for (uint32_t i = 0; i < n && i < BOOT_MAX_REGIONS; i++)
        out->regions[i] = g_work[i];
    out->region_count = (n > BOOT_MAX_REGIONS) ? BOOT_MAX_REGIONS : n;

    /* резервы: низ 1 МиБ, ядро, MB2, модули, fb */
    g_usable_before_reserves = usable_sum(out);
    memmap_reserve_low_memory(out);
    memmap_reserve_kernel(out);
    memmap_reserve_mb2(out, mb2_addr, mb2_size);
    memmap_reserve_modules(out, mods, mod_count);
    reserve_framebuffer(out);

    uint64_t ram_top = 0;
    uint32_t total = 0, usable = 0;

    for (uint32_t i = 0; i < out->region_count; i++)
    {
        boot_mem_region_t *r = &out->regions[i];
        if (r->size == 0)
            continue;

        total++;
        uint64_t end = r->base + r->size;
        if (end < r->base)
            end = ~0ULL;

        /* max_phys_addr считается по ОЗУ, а не по MMIO/BIOS-ROM */
        if (r->type == BOOT_MEM_USABLE || r->type == BOOT_MEM_ACPI ||
            r->type == BOOT_MEM_ACPI_NVS)
        {
            if (end > ram_top)
                ram_top = end;
        }

        if (r->type == BOOT_MEM_USABLE)
        {
            usable++;
            out->usable_bytes += r->size;
        }
    }

    /* reserved-регионы вплотную к ОЗУ тоже поднимают границу */
    for (uint32_t i = 0; i < out->region_count; i++)
    {
        boot_mem_region_t *r = &out->regions[i];
        if (r->size == 0 || r->type == BOOT_MEM_USABLE || r->type == BOOT_MEM_ACPI ||
            r->type == BOOT_MEM_ACPI_NVS)
            continue;

        uint64_t end = r->base + r->size;
        if (end < r->base)
            end = ~0ULL;
        if (r->base <= ram_top && end > ram_top && end <= MEMMAP_MAX_PHYS)
        {
            /* только примыкающие к ОЗУ */
            ram_top = end;
        }
    }

    /* нет usable: берём верхнюю границу любого региона */
    if (ram_top == 0)
    {
        for (uint32_t i = 0; i < out->region_count; i++)
        {
            boot_mem_region_t *r = &out->regions[i];
            if (r->size == 0)
                continue;
            uint64_t end = r->base + r->size;
            if (end < r->base)
                end = ~0ULL;
            if (end > ram_top)
                ram_top = end;
        }
    }

    out->region_count = total;
    out->usable_count = usable;
    out->total_memory = out->usable_bytes; /* совместимость */
    out->max_phys_addr = align_up(ram_top, MEMMAP_PAGE_SIZE);
    out->memmap_from_mb2 = !g_fallback_used;

    return (int)usable;
}
