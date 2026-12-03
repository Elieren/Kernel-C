#include "../libsys/sys.h"

void _start(void)
{
    char cwd[VFS_PATH_MAX];
    if (sys_getcwd(cwd, sizeof(cwd)) < 0)
        sys_exit(1);
    sys_print(cwd);
    sys_putchar('\n');
    sys_exit(0);
}