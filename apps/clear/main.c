#include "../libsys/sys.h"

void _start(void)
{
    sys_ioctl(1, TIOCCLEAR, 0);
    sys_exit(0);
}
