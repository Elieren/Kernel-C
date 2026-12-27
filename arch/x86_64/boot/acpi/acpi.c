/* acpi.c — минимальный парсер ACPI: RSDP -> RSDT/XSDT -> MADT.
 * Из MADT берутся APIC ID ядер и адрес MMIO Local APIC.
 * Таблицы читаются через phys_to_virt() после проверки границ/регионов/checksum. */
#include <asm/acpi.h>
#include "mm/layout.h"
#include "mm/dmap/dmap.h"
#include "drivers/serial/serial.h"
#include "lib/string/string.h"
#include "lib/graphics/formatting/formatting.h"

#define RSDP_SIG "RSD PTR "
#define RSDP_V1_LEN 20
#define RSDP_V2_LEN 36
#define RSDP_COPY_MAX 40
#define RSDP_MAX_LEN 4096u

#define ACPI_HEADER_LEN 36u
#define ACPI_MAX_TABLE_LEN (1u << 20)
#define ACPI_MMIO_MAX_ADDR (1ULL << 44) /* 16 TiB */

#define MADT_TYPE_LAPIC 0
#define MADT_TYPE_IOAPIC 1
#define MADT_TYPE_ISO 2
#define MADT_TYPE_LAPIC_OVERRIDE 5
#define MADT_TYPE_LAPIC_X2APIC 9
#define MADT_TYPE_LAPIC_NMI 4
#define MADT_TYPE_X2APIC_NMI 0xA

static acpi_info_t g_acpi;
static uint64_t g_rsdp = 0;
static const boot_info_t *g_bi = NULL;

extern char _kernel_start[];
extern char _kernel_end[];

/* чтение по возможно невыровненным адресам (после проверки dmap/диапазона) */
static inline uint8_t rd8(uint64_t a) { return *(volatile uint8_t *)phys_to_virt(a); }
static inline uint16_t rd16(uint64_t a)
{
    uint16_t v;
    memcpy(&v, phys_to_virt(a), sizeof(v));
    return v;
}
static inline uint32_t rd32(uint64_t a)
{
    uint32_t v;
    memcpy(&v, phys_to_virt(a), sizeof(v));
    return v;
}
static inline uint64_t rd64(uint64_t a)
{
    uint64_t v;
    memcpy(&v, phys_to_virt(a), sizeof(v));
    return v;
}

static inline bool ranges_overlap(uint64_t a, uint64_t alen,
                                  uint64_t b, uint64_t blen)
{
    if (alen == 0 || blen == 0 ||
        a > UINT64_MAX - alen || b > UINT64_MAX - blen)
        return true;
    return a < b + blen && b < a + alen;
}

static bool acpi_overlaps_kernel(uint64_t addr, uint64_t len)
{
    uint64_t ks = virt_to_phys(_kernel_start);
    uint64_t ke = virt_to_phys(_kernel_end);

    if (ke <= ks)
        return false;
    return ranges_overlap(addr, len, ks, ke - ks);
}

static bool acpi_overlaps_fb(const boot_info_t *bi, uint64_t addr, uint64_t len)
{
    if (!bi || !bi->fb.addr)
        return false;

    uint64_t fbsz = 0;
    if (bi->fb.pitch && bi->fb.height)
    {
        fbsz = (uint64_t)bi->fb.pitch * (uint64_t)bi->fb.height;
        if (fbsz / bi->fb.pitch != bi->fb.height)
            fbsz = 0;
    }
    if (fbsz == 0)
        fbsz = fb_calc_size(&bi->fb);
    if (fbsz == 0)
        return false;

    return ranges_overlap(addr, len, bi->fb.addr, fbsz);
}

/* Диапазон ACPI-таблицы: допустимый регион (не USABLE/BAD), внутри max_phys,
   не ядро/fb, покрыт direct map. Требует вхождения целиком в один регион. */
static bool acpi_table_range_ok(const boot_info_t *bi, uint64_t addr, uint64_t len)
{
    if (!bi || len == 0 || addr > UINT64_MAX - len)
        return false;

    uint64_t end = addr + len;
    if (addr < 0x1000ULL || end > bi->max_phys_addr)
        return false;
    if (acpi_overlaps_kernel(addr, len))
        return false;
    if (acpi_overlaps_fb(bi, addr, len))
        return false;
    if (!dmap_phys_mapped(addr, len))
        return false;

    for (uint32_t i = 0; i < bi->region_count && i < BOOT_MAX_REGIONS; i++)
    {
        const boot_mem_region_t *r = &bi->regions[i];
        if (r->size == 0 || r->base > UINT64_MAX - r->size)
            continue;

        uint64_t rend = r->base + r->size;
        if (addr < r->base || end > rend)
            continue;

        switch (r->type)
        {
        case BOOT_MEM_RESERVED:
        case BOOT_MEM_ACPI:
        case BOOT_MEM_ACPI_NVS:
            return true;
        case BOOT_MEM_USABLE:
        case BOOT_MEM_BAD:
        default:
            return false; /* явно недоверенные типы */
        }
    }
    return false;
}

/* RSDP: копия в .bss ядра (ровно boot_info.rsdp_copy, <=40 байт) или обычная
   таблица в допустимом регионе (BIOS ROM / EBDA, если позже сканируем). */
static bool acpi_rsdp_range_ok(const boot_info_t *bi, uint64_t addr, uint64_t len)
{
    if (!bi || len == 0 || addr > UINT64_MAX - len)
        return false;

#if defined(__x86_64__) || defined(__i386__)
    if (bi->rsdp_copy && addr == bi->rsdp_copy)
    {
        if (len > RSDP_COPY_MAX)
            return false;
        uint64_t ks = virt_to_phys(_kernel_start);
        uint64_t ke = virt_to_phys(_kernel_end);
        if (ke <= ks || addr < ks || addr + len > ke)
            return false;
        return dmap_phys_mapped(addr, len);
    }
#endif
    return acpi_table_range_ok(bi, addr, len);
}

static int checksum_ok(uint64_t addr, uint32_t len)
{
    uint8_t sum = 0;
    for (uint32_t i = 0; i < len; i++)
        sum += rd8(addr + i);
    return sum == 0;
}

static bool acpi_mmio_in_ram(const boot_info_t *bi, uint64_t addr, uint64_t len)
{
    if (!bi)
        return true;

    for (uint32_t i = 0; i < bi->region_count && i < BOOT_MAX_REGIONS; i++)
    {
        const boot_mem_region_t *r = &bi->regions[i];
        if (r->size == 0 || r->base > UINT64_MAX - r->size)
            continue;
        if (!ranges_overlap(addr, len, r->base, r->size))
            continue;

        /* RAM-подобные и bad-регионы не могут быть MMIO APIC. Reserved —
           может (например, PCI hole с IOAPIC в некоторых картах QEMU). */
        if (r->type == BOOT_MEM_USABLE || r->type == BOOT_MEM_ACPI ||
            r->type == BOOT_MEM_ACPI_NVS || r->type == BOOT_MEM_BAD)
            return true;
    }
    return false;
}

/* Адрес MMIO (LAPIC/IOAPIC): выровнен на страницу, в разумном диапазоне,
   не в RAM/не в mapped direct map, не пересекает ядро/framebuffer. */
static uint64_t acpi_mmio_ok(uint64_t addr)
{
    if (!g_bi || addr == 0 || (addr & (PAGE_SIZE - 1)) != 0)
        return 0;
    if (addr >= ACPI_MMIO_MAX_ADDR ||
        (uint64_t)PAGE_SIZE > ACPI_MMIO_MAX_ADDR - addr)
        return 0;
    if (dmap_phys_mapped(addr, PAGE_SIZE))
        return 0;
    if (acpi_mmio_in_ram(g_bi, addr, PAGE_SIZE))
        return 0;
    if (acpi_overlaps_kernel(addr, PAGE_SIZE))
        return 0;
    if (acpi_overlaps_fb(g_bi, addr, PAGE_SIZE))
        return 0;
    return addr;
}

static int rsdp_valid(uint64_t rsdp)
{
    if (!g_bi || rsdp == 0 || (rsdp & 15u) != 0)
        return 0;
    if (!acpi_rsdp_range_ok(g_bi, rsdp, RSDP_V1_LEN))
        return 0;
    if (memcmp(phys_to_virt(rsdp), RSDP_SIG, 8) != 0)
        return 0;
    if (!checksum_ok(rsdp, RSDP_V1_LEN))
        return 0;

    uint8_t rev = rd8(rsdp + 15);
    if (rev >= 2)
    {
        if (!acpi_rsdp_range_ok(g_bi, rsdp, RSDP_V2_LEN))
            return 0;
        uint32_t len = rd32(rsdp + 20);
        if (len < RSDP_V2_LEN || len > RSDP_MAX_LEN)
            return 0;
        if (!acpi_rsdp_range_ok(g_bi, rsdp, len))
            return 0;
        if (!checksum_ok(rsdp, len))
            return 0;
    }
    return 1;
}

static bool acpi_table_valid(uint64_t addr, uint32_t min_len, uint32_t *len_out)
{
    if (!g_bi || addr == 0)
        return false;
    if (!acpi_table_range_ok(g_bi, addr, ACPI_HEADER_LEN))
        return false;

    uint32_t len = rd32(addr + 4);
    if (len < min_len || len < ACPI_HEADER_LEN || len > ACPI_MAX_TABLE_LEN)
        return false;
    if (!acpi_table_range_ok(g_bi, addr, len))
        return false;
    if (!checksum_ok(addr, len))
        return false;

    if (len_out)
        *len_out = len;
    return true;
}

static uint64_t scan_root_table(uint64_t root, int use_xsdt, const char *sig)
{
    uint32_t esize = use_xsdt ? 8u : 4u;
    uint32_t len = 0;

    if (!g_bi || root == 0)
        return 0;
    if (!acpi_table_range_ok(g_bi, root, ACPI_HEADER_LEN))
        return 0;
    if (memcmp(phys_to_virt(root), use_xsdt ? "XSDT" : "RSDT", 4) != 0)
        return 0;
    if (!acpi_table_valid(root, ACPI_HEADER_LEN, &len))
        return 0;

    if ((len - ACPI_HEADER_LEN) % esize != 0)
        return 0;

    uint32_t entries = (len - ACPI_HEADER_LEN) / esize;
    for (uint32_t i = 0; i < entries; i++)
    {
        uint64_t entry_addr = root + ACPI_HEADER_LEN + (uint64_t)i * esize;
        uint64_t tbl = use_xsdt ? rd64(entry_addr) : (uint64_t)rd32(entry_addr);

        if (tbl == 0)
            continue;
        if (!acpi_table_range_ok(g_bi, tbl, ACPI_HEADER_LEN))
            continue;
        if (memcmp(phys_to_virt(tbl), sig, 4) != 0)
            continue;
        if (!acpi_table_valid(tbl, ACPI_HEADER_LEN, NULL))
            continue;
        return tbl;
    }
    return 0;
}

uint64_t acpi_find_table(const char *signature)
{
    if (!signature || !g_bi || !rsdp_valid(g_rsdp))
        return 0;

    uint8_t rev = rd8(g_rsdp + 15);
    if (rev >= 2)
    {
        uint64_t xsdt = rd64(g_rsdp + 24);
        uint64_t t = scan_root_table(xsdt, 1, signature);
        if (t)
            return t;
    }
    uint64_t rsdt = (uint64_t)rd32(g_rsdp + 16);
    return scan_root_table(rsdt, 0, signature);
}

static void add_cpu(uint32_t id, uint32_t uid, uint8_t flags)
{
    if (g_acpi.cpu_count >= ACPI_MAX_CPUS)
        return;

    /* в некоторых прошивках бывают дубликаты */
    for (uint32_t i = 0; i < g_acpi.cpu_count; i++)
        if (g_acpi.cpus[i].apic_id == id)
            return;

    acpi_cpu_t *c = &g_acpi.cpus[g_acpi.cpu_count++];
    c->apic_id = id;
    c->processor_id = uid;
    c->enabled = (flags & 0x1) != 0;
    c->online = false;
    c->is_bsp = false;
    if (c->enabled)
        g_acpi.enabled_count++;
}

static void parse_madt(uint64_t madt)
{
    uint32_t len = 0;

    if (!g_bi || madt == 0)
        return;
    if (!acpi_table_range_ok(g_bi, madt, ACPI_HEADER_LEN))
        return;
    if (memcmp(phys_to_virt(madt), "APIC", 4) != 0)
        return;
    if (!acpi_table_valid(madt, ACPI_HEADER_LEN + 8, &len))
        return;

    g_acpi.madt_found = true;
    g_acpi.madt_addr = madt;
    g_acpi.lapic_base = acpi_mmio_ok(rd32(madt + ACPI_HEADER_LEN)); /* 32-бит адрес LAPIC */
    g_acpi.madt_flags = rd8(madt + ACPI_HEADER_LEN + 4);

    uint64_t off = (uint64_t)ACPI_HEADER_LEN + 8;
    uint64_t end = len;

    while (off + 2 <= end)
    {
        uint8_t type = rd8(madt + off);
        uint8_t elen = rd8(madt + off + 1);
        if (elen < 2 || (uint64_t)elen > end - off)
            break;

        if (type == MADT_TYPE_LAPIC && elen >= 8)
        {
            /* uid=2, apic id=3, flags=4 */
            add_cpu(rd8(madt + off + 3), rd8(madt + off + 2), rd8(madt + off + 4));
        }
        else if (type == MADT_TYPE_LAPIC_X2APIC && elen >= 16)
        {
            /* x2APIC: apic id=4, flags=8, uid=12 */
            add_cpu(rd32(madt + off + 4), rd32(madt + off + 12), rd8(madt + off + 8));
        }
        else if (type == MADT_TYPE_LAPIC_OVERRIDE && elen >= 12)
        {
            uint64_t base = acpi_mmio_ok(rd64(madt + off + 4));
            if (base)
                g_acpi.lapic_base = base;
        }
        else if (type == MADT_TYPE_IOAPIC && elen >= 12)
        {
            /* 1: id, 2..5: MMIO, 6..9: gsi_base */
            if (g_acpi.ioapic_count < ACPI_MAX_IOAPICS)
            {
                uint64_t io_addr = acpi_mmio_ok(rd32(madt + off + 4));
                if (io_addr)
                {
                    acpi_ioapic_t *io = &g_acpi.ioapics[g_acpi.ioapic_count++];
                    io->id = rd8(madt + off + 2);
                    io->addr = io_addr;
                    io->gsi_base = rd32(madt + off + 8);
                }
            }
        }
        else if (type == MADT_TYPE_LAPIC_NMI && elen >= 6)
        {
            /* uid=2 (0xFF = все), flags=3, lint=5 */
            if (g_acpi.lapic_nmi_count < ACPI_MAX_LAPIC_NMI)
            {
                acpi_lapic_nmi_t *n = &g_acpi.lapic_nmis[g_acpi.lapic_nmi_count++];
                uint8_t uid = rd8(madt + off + 2);
                n->processor_uid = uid == 0xFF ? ACPI_NMI_ALL_CPUS : uid;
                n->flags = rd16(madt + off + 3);
                n->lint = rd8(madt + off + 5);
            }
        }
        else if (type == MADT_TYPE_X2APIC_NMI && elen >= 12)
        {
            /* flags=2, uid=4 (0xFFFFFFFF = все), lint=8 */
            if (g_acpi.lapic_nmi_count < ACPI_MAX_LAPIC_NMI)
            {
                acpi_lapic_nmi_t *n = &g_acpi.lapic_nmis[g_acpi.lapic_nmi_count++];
                n->flags = rd16(madt + off + 2);
                n->processor_uid = rd32(madt + off + 4);
                n->lint = rd8(madt + off + 8);
            }
        }
        else if (type == MADT_TYPE_ISO && elen >= 10)
        {
            /* 2: bus, 3: source, 4..7: gsi, 8..9: flags */
            if (g_acpi.iso_count < ACPI_MAX_ISO)
            {
                acpi_iso_t *o = &g_acpi.isos[g_acpi.iso_count++];
                o->bus = rd8(madt + off + 2);
                o->src_irq = rd8(madt + off + 3);
                o->gsi = rd32(madt + off + 4);
                o->flags = rd16(madt + off + 8);
            }
        }

        off += elen;
    }
}

bool acpi_init(const boot_info_t *bi, uint64_t rsdp_phys)
{
    memset(&g_acpi, 0, sizeof(g_acpi));
    g_bi = bi;
    g_rsdp = rsdp_phys;

    if (!bi)
        return false;

    /* ACPI-тега от Multiboot2 нет — ищем RSDP в EBDA и в BIOS ROM.
       Чтение 0x40E и каждого кандидата защищено dmap/region-проверками. */
    if (!rsdp_valid(g_rsdp))
    {
        if (dmap_phys_mapped(0x40E, sizeof(uint16_t)))
        {
            uint16_t ebda_seg = rd16(0x40E);
            uint64_t ebda = (uint64_t)ebda_seg << 4;
            if (ebda >= 0x400 && ebda < 0xA0000)
            {
                for (uint64_t p = ebda; p < ebda + 1024; p += 16)
                    if (rsdp_valid(p))
                    {
                        g_rsdp = p;
                        break;
                    }
            }
        }
    }

    if (!rsdp_valid(g_rsdp))
    {
        for (uint64_t p = 0xE0000; p < 0x100000; p += 16)
            if (rsdp_valid(p))
            {
                g_rsdp = p;
                break;
            }
    }

    if (!rsdp_valid(g_rsdp))
        return false;

    uint64_t madt = acpi_find_table("APIC");
    if (!madt)
        return false;

    parse_madt(madt);
    return g_acpi.madt_found;
}

const acpi_info_t *acpi_get_info(void)
{
    return &g_acpi;
}

void acpi_dump_to_serial(void)
{
    char buf[112];
    const acpi_info_t *a = &g_acpi;

    serial_write_string(1, "[acpi] MADT: ");
    serial_write_string(1, a->madt_found ? "found" : "missing");
    serial_write_string(1, "\n");

    kformat(buf, sizeof(buf), "[acpi] lapic_base=0x%llX cpus=%u enabled=%u ioapic=%u iso=%u\n",
            (unsigned long long)a->lapic_base,
            (unsigned)a->cpu_count, (unsigned)a->enabled_count,
            (unsigned)a->ioapic_count, (unsigned)a->iso_count);
    serial_write_string(1, buf);

    for (uint32_t i = 0; i < a->ioapic_count; i++)
    {
        kformat(buf, sizeof(buf), "[acpi]   ioapic%u id=%u addr=0x%llX gsi_base=%u\n",
                (unsigned)i, (unsigned)a->ioapics[i].id,
                (unsigned long long)a->ioapics[i].addr,
                (unsigned)a->ioapics[i].gsi_base);
        serial_write_string(1, buf);
    }

    for (uint32_t i = 0; i < a->iso_count; i++)
    {
        kformat(buf, sizeof(buf), "[acpi]   iso%u bus=%u irq=%u -> gsi=%u flags=0x%X\n",
                (unsigned)i, (unsigned)a->isos[i].bus, (unsigned)a->isos[i].src_irq,
                (unsigned)a->isos[i].gsi, (unsigned)a->isos[i].flags);
        serial_write_string(1, buf);
    }

    for (uint32_t i = 0; i < a->lapic_nmi_count; i++)
    {
        const acpi_lapic_nmi_t *n = &a->lapic_nmis[i];
        if (n->processor_uid == ACPI_NMI_ALL_CPUS)
            kformat(buf, sizeof(buf), "[acpi]   lapic-nmi uid=all lint%u flags=0x%X\n",
                    (unsigned)n->lint, (unsigned)n->flags);
        else
            kformat(buf, sizeof(buf), "[acpi]   lapic-nmi uid=%u lint%u flags=0x%X\n",
                    (unsigned)n->processor_uid, (unsigned)n->lint, (unsigned)n->flags);
        serial_write_string(1, buf);
    }

    /* serial медленный: печатаем первые 16 и последнее */
    for (uint32_t i = 0; i < a->cpu_count; i++)
    {
        if (a->cpu_count > 20 && i >= 16 && i != a->cpu_count - 1)
        {
            if (i == 16)
                serial_write_string(1, "[acpi]   ...\n");
            continue;
        }
        kformat(buf, sizeof(buf), "[acpi]   cpu%u apic_id=%u %s\n",
                (unsigned)i, (unsigned)a->cpus[i].apic_id,
                a->cpus[i].enabled ? "enabled" : "disabled");
        serial_write_string(1, buf);
    }
}
