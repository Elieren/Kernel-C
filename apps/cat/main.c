#include "../libsys/sys.h"

void _start(int argc, char **argv)
{
    if (argc < 2)
        die("Usage: cat <file>", "", "");

    int fd = sys_open(argv[1], O_RDONLY);
    if (fd < 0)
        die("cat: cannot open '", argv[1], "'");

    char buf[512];
    long n;
    while ((n = sys_read(fd, buf, sizeof(buf))) > 0)
        sys_write(1, buf, n);
    sys_close(fd);

    if (n < 0)
        die("cat: read error", "", "");

    sys_putchar('\n');
    sys_exit(0);
}