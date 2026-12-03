#include "../libsys/sys.h"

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

void _start(int argc, char **argv)
{
    const char *path = argc > 1 ? argv[1] : ".";

    int fd = sys_open(path, O_RDONLY | O_DIRECTORY);
    if (fd < 0)
        die("ls: cannot open '", path, "'");

    if (argc > 1)
    {
        put(path);
        put(":\n");
    }

    vfs_dirent_t de;
    int count = 0;
    while (sys_readdir(fd, &de) == 1)
    {
        put(de.is_dir ? "[DIR] " : "[FILE] ");
        put(de.name);
        put("\n");
        count++;
    }
    sys_close(fd);

    if (!count)
        put("(empty)\n");
    flush();
    sys_exit(0);
}