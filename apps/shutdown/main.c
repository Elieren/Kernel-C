#include "../libsys/sys.h"

void _start(void)
{
    sys_power_off();
    sys_exit(0);
}