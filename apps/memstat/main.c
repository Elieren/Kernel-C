#include "../libsys/sys.h"

#define FIELDS 7

static const char labels[FIELDS][18] = {
    "total_managed:   ",
    "used_payload:    ",
    "free_payload:    ",
    "largest_free:    ",
    "num_blocks:      ",
    "num_used:        ",
    "num_free:        ",
};

/* Десятичная запись v, прижатая к правому краю buf[width]; возвращает начало */
static char *format(size_t v, char *buf, int width)
{
    char *p = buf + width;
    do
        *--p = '0' + v % 10;
    while (v /= 10);
    return p;
}

void _start(void)
{
    size_t stats[FIELDS]; /* порядок полей kmalloc_stats_t */
    char buf[24];
    sys_kmalloc_stats(stats);

    /* total_managed — самое большое число, по нему выравниваем остальные */
    int width = buf + sizeof(buf) - format(stats[0], buf, sizeof(buf));

    for (int i = 0; i < FIELDS; i++)
    {
        for (int k = 0; k < width; k++)
            buf[k] = ' ';
        format(stats[i], buf, width);
        sys_print(labels[i]);
        sys_write(1, buf, width);
        sys_putchar('\n');
    }
    sys_exit(0);
}