/* Устройства — обычные записи каталога /dev */
#include "../libsys/sys.h"

void _start(void)
{
    int fd = sys_open("/dev", O_RDONLY | O_DIRECTORY);
    if (fd < 0)
        die("devs: cannot open /dev", "", "");

    sys_print("Character devices in /dev:\n");

    vfs_dirent_t de;
    while (sys_readdir(fd, &de) == 1)
    {
        sys_print("  /dev/");
        sys_print(de.name);
        sys_putchar('\n');
    }

    sys_close(fd);
    sys_exit(0);
}