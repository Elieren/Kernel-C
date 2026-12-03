#include "../libsys/sys.h"

static char path[VFS_PATH_MAX];

/* Удалить path вместе с содержимым. Каталог закрывается до спуска вглубь,
 * поэтому глубина дерева не ограничена числом дескрипторов. */
static int remove_tree(void)
{
    for (;;)
    {
        vfs_dirent_t de;
        int fd = sys_open(path, O_RDONLY | O_DIRECTORY);
        if (fd < 0)
            break; /* обычный файл */
        int found = sys_readdir(fd, &de);
        sys_close(fd);
        if (found != 1)
            break; /* пустой каталог */

        size_t len = sys_strlen(path);
        if (len + sys_strlen(de.name) + 2 > sizeof(path))
            return -1;
        path[len] = '/';
        sys_strlcpy(path + len + 1, de.name, sizeof(path) - len - 1);

        int rc = remove_tree();
        path[len] = '\0';
        if (rc < 0)
            return rc;
    }
    return sys_unlink(path);
}

void _start(int argc, char **argv)
{
    int recursive = argc > 1 && !sys_strcmp(argv[1], "-r");
    if (argc < 2 + recursive)
        die("Usage: rm [-r] <file_or_directory>", "", "");

    const char *target = argv[1 + recursive];
    vfs_stat_t st;
    if (sys_stat(target, &st) != VFS_OK)
        die("rm: cannot remove '", target, "': no such file or directory");
    if (st.type == VFS_TYPE_DIR && !recursive)
        die("rm: cannot remove '", target, "': is a directory (use -r)");
    if (sys_strlen(target) >= sizeof(path))
        die("rm: path is too long", "", "");

    sys_strlcpy(path, target, sizeof(path));
    if ((recursive ? remove_tree() : sys_unlink(path)) < 0)
        die("rm: cannot remove '", target, "'");
    sys_exit(0);
}