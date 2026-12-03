#include "../libsys/sys.h"

void _start(int argc, char **argv)
{
    if (argc < 2)
        die("Usage: mkdir <directory_name>", "", "");
    if (sys_mkdir(argv[1]) != VFS_OK)
        die("mkdir: cannot create '", argv[1], "'");
    sys_exit(0);
}