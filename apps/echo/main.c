/* echo <text> [> file | >> file]; оператор можно писать слитно: "hi>f" */
#include "../libsys/sys.h"

void _start(int argc, char **argv)
{
    const char *path = NULL;
    int append = 0;
    int words = argc; /* argv[1 .. words) — текст */

    for (int i = 1; i < argc; i++)
    {
        char *op = argv[i];
        while (*op && *op != '>')
            op++;
        if (!*op)
            continue;

        append = op[1] == '>';
        path = op + 1 + append;
        if (!*path)
            path = i + 1 < argc ? argv[i + 1] : NULL;
        if (!path)
            die("echo: no output file after '>'", "", "");

        words = op == argv[i] ? i : i + 1;
        *op = '\0';
        break;
    }

    int fd = 1;
    if (path)
    {
        fd = sys_open(path, O_WRONLY | O_CREAT | (append ? O_APPEND : O_TRUNC));
        if (fd < 0)
            die("echo: cannot open '", path, "' for writing");
    }

    int failed = 0;
    for (int i = 1; i < words; i++)
    {
        if (i > 1)
            failed |= sys_write_all(fd, " ", 1) < 0;
        failed |= sys_write_all(fd, argv[i], sys_strlen(argv[i])) < 0;
    }
    failed |= sys_write_all(fd, "\n", 1) < 0;

    if (fd != 1)
        sys_close(fd);
    if (failed)
        die("echo: write error", "", "");
    sys_exit(0);
}