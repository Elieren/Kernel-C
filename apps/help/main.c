#include "../libsys/sys.h"

void _start(void)
{
    sys_print("memstat  - prints information about the heap\n"
              "clear    - clears the terminal\n"
              "shutdown - shutdown the system\n"
              "reboot   - reboots the system\n"
              "time     - displays the current system time and uptime\n"
              "ls       - lists files in the current or given directory\n"
              "pwd      - prints the current working directory\n"
              "cd       - changes the current working directory\n"
              "mkdir    - creates a new directory\n"
              "rm       - removes a file or directory\n"
              "cat      - displays the contents of a file\n"
              "echo     - prints text or writes it to a file (> or >>)\n"
              "devs     - lists character devices in /dev\n"
              "play     - plays WAV files and tones through /dev/sound/*\n");
    sys_exit(0);
}