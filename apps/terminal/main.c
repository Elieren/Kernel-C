#include "../libsys/sys.h"

#define LINE_MAX 1024
#define HISTORY_MAX 50
#define HISTORY_LINE 128
#define HISTORY_PATH "/history"

static char line[LINE_MAX];
static size_t len;

static char history[HISTORY_MAX][HISTORY_LINE];
static int count;
static int cursor = -1;      /* -1 — редактируется новая строка */
static char draft[LINE_MAX]; /* она же, пока листаем историю */
static char file_buf[HISTORY_MAX * HISTORY_LINE];

static void history_push(const char *cmd)
{
    if (count == HISTORY_MAX)
    {
        for (int i = 1; i < HISTORY_MAX; i++)
            sys_strlcpy(history[i - 1], history[i], HISTORY_LINE);
        count--;
    }
    sys_strlcpy(history[count++], cmd, HISTORY_LINE);
}

static void history_load(void)
{
    int fd = sys_open(HISTORY_PATH, O_RDONLY);
    if (fd < 0)
        return;
    long n = sys_read(fd, file_buf, sizeof(file_buf) - 1);
    sys_close(fd);
    if (n < 0)
        return;
    file_buf[n] = '\0';

    for (char *p = file_buf; *p;)
    {
        char *end = p;
        while (*end && *end != '\n')
            end++;
        char *next = *end ? end + 1 : end;
        *end = '\0';
        if (*p)
            history_push(p);
        p = next;
    }
}

static void history_add(const char *cmd)
{
    if (count && !sys_strcmp(history[count - 1], cmd))
        return;
    history_push(cmd);

    int fd = sys_open(HISTORY_PATH, O_WRONLY | O_CREAT | O_TRUNC);
    if (fd < 0)
        return;

    size_t n = 0;
    for (int i = 0; i < count; i++)
    {
        for (const char *s = history[i]; *s; s++)
            file_buf[n++] = *s;
        file_buf[n++] = '\n';
    }
    sys_write(fd, file_buf, n);
    sys_close(fd);
}

/* Заменить набранную строку на экране и в буфере */
static void set_line(const char *text)
{
    while (len)
    {
        sys_ioctl(1, TIOCBACKSPACE, 0);
        len--;
    }
    sys_strlcpy(line, text, sizeof(line));
    len = sys_strlen(line);
    sys_print(line);
}

static void history_up(void)
{
    if (!count || cursor == 0)
        return;
    if (cursor < 0)
    {
        line[len] = '\0';
        sys_strlcpy(draft, line, sizeof(draft));
        cursor = count;
    }
    set_line(history[--cursor]);
}

static void history_down(void)
{
    if (cursor < 0)
        return;
    if (++cursor < count)
    {
        set_line(history[cursor]);
        return;
    }
    cursor = -1;
    set_line(draft);
}

static void prompt(void)
{
    char cwd[VFS_PATH_MAX];
    if (sys_getcwd(cwd, sizeof(cwd)) >= 0)
        sys_print(cwd);
    sys_print("$ ");
}

static void report(const char *what, const char *arg)
{
    char msg[256];
    sys_strlcpy(msg, what, sizeof(msg) - 1);
    size_t n = sys_strlen(msg);
    sys_strlcpy(msg + n, arg, sizeof(msg) - 1 - n);
    n = sys_strlen(msg);
    msg[n] = '\n';
    msg[n + 1] = '\0';
    sys_throw_exception(3, msg);
}

static void run(void)
{
    if (line[0] == 'c' && line[1] == 'd' && (line[2] == '\0' || line[2] == ' '))
    {
        history_add(line);
        const char *dir = line + 2;
        while (*dir == ' ')
            dir++;
        if (!*dir)
            dir = "/";
        if (sys_chdir(dir) != VFS_OK)
            report("cd: failed: ", dir);
        return;
    }

    unsigned long pid = sys_task_create(line);
    if (pid == 0 || pid == (unsigned long)-1)
    {
        report("Command not found: ", line);
        return;
    }
    history_add(line);

    /* Ctrl+C для foreground-задачи обрабатывает ядро, мы только ждём */
    sys_set_foreground(pid);
    while (sys_task_is_alive(pid))
        asm volatile("pause");
    sys_set_foreground(0);
}

static int kbd; /* дескриптор /dev/keyboard */

static unsigned char next_char(void)
{
    unsigned char c;
    while (sys_read(kbd, &c, 1) != 1)
        asm volatile("pause");
    return c;
}

void _start(void)
{
    kbd = sys_open("/dev/keyboard", O_RDONLY);
    if (kbd < 0)
        die("terminal: cannot open ", "/dev/keyboard", "");
    sys_set_foreground(0);
    history_load();
    sys_print("SimpleTerm v0.6\n");
    prompt();

    for (;;)
    {
        unsigned char c = next_char();

        if (c == '\x1B') /* стрелки: ESC [ A / ESC [ B */
        {
            if (next_char() != '[')
                continue;
            c = next_char();
            if (c == 'A')
                history_up();
            else if (c == 'B')
                history_down();
        }
        else if (c == '\n')
        {
            line[len] = '\0';
            sys_putchar('\n');
            cursor = -1;
            if (len)
                run();
            len = 0;
            prompt();
        }
        else if (c == '\b')
        {
            if (len)
            {
                len--;
                sys_ioctl(1, TIOCBACKSPACE, 0);
            }
        }
        else if (len + 1 < sizeof(line))
        {
            line[len++] = c;
            sys_putchar(c);
        }
    }
}