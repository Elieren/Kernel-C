#include "../libsys/sys.h"

#define FIELDS 7
#define PROC_MAX 64

/* Вывод копится в буфере */
static char out[2048];
static size_t used;

static void flush(void)
{
    sys_write(1, out, used);
    used = 0;
}

static void put(const char *s)
{
    for (; *s; s++)
    {
        if (used == sizeof(out))
            flush();
        out[used++] = *s;
    }
}

static void put_num(size_t v, int width)
{
    char digits[24];
    int nd = 0;

    do
    {
        digits[nd++] = (char)('0' + v % 10);
        v /= 10;
    } while (v);

    if (width < nd)
        width = nd;
    if (width > 40)
        width = 40;
    for (int k = width - nd; k > 0; k--)
        put(" ");
    for (int k = nd - 1; k >= 0; k--)
    {
        char c[2] = {digits[k], '\0'};
        put(c);
    }
}

static void put_right(const char *s, int width)
{
    int len = 0;
    while (s[len])
        len++;
    for (int k = len; k < width; k++)
        put(" ");
    put(s);
}

static void put_name(const char *s, int width)
{
    char buf[18];
    int k = 0;

    for (; k < width && k < (int)sizeof(buf) - 1 && s[k]; k++)
        buf[k] = s[k];
    for (; k < width && k < (int)sizeof(buf) - 1; k++)
        buf[k] = ' ';
    buf[k] = '\0';
    put(buf);
}

static void put_mib_1(uint64_t bytes)
{
    uint64_t tenths = (bytes * 10u + (1u << 19)) >> 20;
    put_num((size_t)(tenths / 10u), 0);
    put(".");
    put_num((size_t)(tenths % 10u), 0);
}

static void put_mib_2(uint64_t bytes)
{
    uint64_t hundredths = (bytes * 100u + (1u << 19)) >> 20;
    uint64_t frac = hundredths % 100u;
    put_num((size_t)(hundredths / 100u), 0);
    put(".");
    if (frac < 10u)
        put("0");
    put_num((size_t)frac, 0);
}

static void put_size_short(uint64_t bytes, int width)
{
    char buf[24];
    int n = 0;

    if (bytes >= (1ULL << 20))
    {
        uint64_t whole = bytes >> 20;
        uint64_t rem = bytes & ((1ULL << 20) - 1);
        uint64_t frac = (rem * 100u + (1u << 19)) >> 20;
        char tmp[24];
        int m = 0;

        do
        {
            tmp[m++] = (char)('0' + whole % 10u);
            whole /= 10u;
        } while (whole);
        while (m)
            buf[n++] = tmp[--m];
        buf[n++] = '.';
        buf[n++] = (char)('0' + frac / 10u);
        buf[n++] = (char)('0' + frac % 10u);
        buf[n++] = 'M';
    }
    else if (bytes >= 1024u)
    {
        uint64_t k = (bytes + 512u) >> 10;
        char tmp[24];
        int m = 0;

        do
        {
            tmp[m++] = (char)('0' + k % 10u);
            k /= 10u;
        } while (k);
        while (m)
            buf[n++] = tmp[--m];
        buf[n++] = 'K';
    }
    else
    {
        char tmp[24];
        int m = 0;
        uint64_t v = bytes;

        do
        {
            tmp[m++] = (char)('0' + v % 10u);
            v /= 10u;
        } while (v);
        while (m)
            buf[n++] = tmp[--m];
        buf[n++] = 'B';
    }

    buf[n] = '\0';
    put_right(buf, width);
}

static void print_mem(void)
{
    pmm_stats_t st;

    if (sys_pmm_stats(&st) != 0)
    {
        put("mem: error\n");
        return;
    }

    put("mem:   ");
    put_num((size_t)(st.total_pages << 12 >> 20), 0);
    put(" MiB total, ");
    put_num((size_t)(st.free_pages << 12 >> 20), 0);
    put(" MiB free, ");
    put_num((size_t)(st.used_pages << 12 >> 20), 0);
    put(" MiB used\n");
}

static void print_heap(void)
{
    size_t stats[FIELDS];
    sys_kmalloc_stats(stats);

    put("heap:  ");
    put_mib_1(stats[0]);
    put(" MiB total, ");
    put_mib_1(stats[1]);
    put(" MiB used, ");
    put_mib_1(stats[2]);
    put(" MiB free, largest ");
    put_mib_2(stats[3]);
    put(" MiB\n");
}

static void print_procs(void)
{
    static proc_info_t p[PROC_MAX];
    long n = sys_proc_list(p, PROC_MAX);

    if (n < 0)
    {
        put("procs: error\n");
        return;
    }

    put("procs:\n");
    put_right("PID", 5);
    put(" ");
    put_name("NAME", 12);
    put(" ");
    put_right("VSZ", 7);
    put(" ");
    put_right("RSS", 6);
    put(" ");
    put_right("VMA", 4);
    put("\n");

    for (long i = 0; i < n; i++)
    {
        if (p[i].vsz == 0 && p[i].rss == 0 && p[i].vma_count == 0)
            continue;

        put_num((size_t)p[i].pid, 5);
        put(" ");
        put_name(p[i].name, 12);
        put(" ");
        put_size_short(p[i].vsz, 7);
        put(" ");
        put_size_short(p[i].rss, 6);
        put(" ");
        put_num(p[i].vma_count, 4);
        put("\n");
    }
}

void _start(void)
{
    print_mem();
    print_heap();
    put("\n");
    print_procs();
    flush();
    sys_exit(0);
}