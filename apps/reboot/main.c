#include "../libsys/sys.h"

void _start(void)
{
    sys_reboot();
    sys_exit(0);
}
