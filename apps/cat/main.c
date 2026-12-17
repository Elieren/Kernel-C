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
    for (;;)
    {
        n = sys_read(fd, buf, sizeof(buf));
        if (n == VFS_ERR_BUSY) /* данных пока нет */
        {
            asm volatile("pause");
            continue;
        }
        if (n <= 0)
            break;
        if (sys_write_all(1, buf, n))
            die("cat: write error", "", "");
    }
    sys_close(fd);

    if (n < 0)
        die("cat: read error", "", "");

    sys_putchar('\n');
    sys_exit(0);
}