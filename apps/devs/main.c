/* Устройства — обычные записи каталога /dev и его подкаталогов */
#include "../libsys/sys.h"

/* Печатает устройства из dir; depth — сколько уровней подкаталогов ещё обойти */
static void list(const char *dir, int depth)
{
    int fd = sys_open(dir, O_RDONLY | O_DIRECTORY);
    if (fd < 0)
        die("devs: cannot open ", dir, "");

    vfs_dirent_t de;
    while (sys_readdir(fd, &de) == 1)
    {
        char path[VFS_PATH_MAX];
        sys_strlcpy(path, dir, sizeof(path));
        size_t n = sys_strlen(path);
        sys_strlcpy(path + n, "/", sizeof(path) - n);
        n = sys_strlen(path);
        sys_strlcpy(path + n, de.name, sizeof(path) - n);

        if (de.is_dir)
        {
            if (depth)
                list(path, depth - 1);
            continue;
        }
        sys_print("  ");
        sys_print(path);
        sys_putchar('\n');
    }

    sys_close(fd);
}

void _start(void)
{
    sys_print("Character devices in /dev:\n");
    list("/dev", 1);
    sys_exit(0);
}
