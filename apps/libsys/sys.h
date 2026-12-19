/* Всё, что нужно приложению без libc: syscall'ы и пара строковых функций. */
#ifndef LIBSYS_SYS_H
#define LIBSYS_SYS_H

#include <stddef.h>
#include <stdint.h>
#include "../../kernel/syscall/syscall.h"
#include "../../lib/graphics/formatting/format_double.h"

#define WHITE 0x00FFFFFFu
#define RED 0x00FF0000u

static inline long syscall3(long num, long a1, long a2, long a3)
{
    long ret;
    asm volatile("int $0x80" : "=a"(ret) : "a"(num), "D"(a1), "S"(a2), "d"(a3) : "rcx", "r11", "memory");
    return ret;
}

#define SYS0(n) syscall3(n, 0, 0, 0)
#define SYS1(n, a) syscall3(n, (long)(a), 0, 0)
#define SYS2(n, a, b) syscall3(n, (long)(a), (long)(b), 0)
#define SYS3(n, a, b, c) syscall3(n, (long)(a), (long)(b), (long)(c))

/* уснуть до ближайшего прерывания */
static inline void sys_wait_irq(void) { SYS0(SYSCALL_WAIT_IRQ); }

/* Строки */
static inline size_t sys_strlen(const char *s)
{
    size_t n = 0;
    while (s[n])
        n++;
    return n;
}

static inline int sys_strcmp(const char *a, const char *b)
{
    while (*a && *a == *b)
        a++, b++;
    return (unsigned char)*a - (unsigned char)*b;
}

/* Копирует не больше size - 1 символов и всегда ставит '\0' */
static inline void sys_strlcpy(char *dst, const char *src, size_t size)
{
    size_t i = 0;
    for (; i + 1 < size && src[i]; i++)
        dst[i] = src[i];
    dst[i] = '\0';
}

/* Файлы */
static inline int sys_open(const char *path, int flags) { return SYS2(SYSCALL_OPEN, path, flags); }
static inline int sys_close(int fd) { return SYS1(SYSCALL_CLOSE, fd); }
static inline long sys_read(int fd, void *buf, size_t n) { return SYS3(SYSCALL_READ, fd, buf, n); }
static inline long sys_write(int fd, const void *buf, size_t n) { return SYS3(SYSCALL_WRITE, fd, buf, n); }
static inline long sys_lseek(int fd, long off, int whence) { return SYS3(SYSCALL_LSEEK, fd, off, whence); }
static inline long sys_ioctl(int fd, uint32_t cmd, uintptr_t arg) { return SYS3(SYSCALL_IOCTL, fd, cmd, arg); }
static inline int sys_readdir(int fd, vfs_dirent_t *de) { return SYS2(SYSCALL_READDIR, fd, de); }
static inline int sys_unlink(const char *path) { return SYS1(SYSCALL_UNLINK, path); }
static inline int sys_mkdir(const char *path) { return SYS1(SYSCALL_MKDIR, path); }
static inline int sys_stat(const char *path, vfs_stat_t *st) { return SYS2(SYSCALL_STAT, path, st); }
static inline int sys_chdir(const char *path) { return SYS1(SYSCALL_CHDIR, path); }
static inline int sys_getcwd(char *buf, size_t n) { return SYS2(SYSCALL_GETCWD, buf, n); }

/* 0 — записано всё, иначе код ошибки */
static inline long sys_write_all(int fd, const void *buf, size_t size)
{
    const char *p = buf;
    while (size)
    {
        long n = sys_write(fd, p, size);
        if (n == VFS_ERR_BUSY)
        {
            sys_wait_irq();
            continue;
        }
        if (n <= 0)
            return n ? n : VFS_ERR_IO;
        p += n;
        size -= (size_t)n;
    }
    return 0;
}

/* Вывод в консоль (fd 1); ввод — явно через /dev/keyboard */
static inline void sys_print(const char *s) { sys_write_all(1, s, sys_strlen(s)); }
static inline void sys_putchar(char c) { sys_write(1, &c, 1); }

static inline void sys_print_color(const char *s, uint32_t color)
{
    sys_ioctl(1, TIOCSETCOLOR, color);
    sys_print(s);
    sys_ioctl(1, TIOCSETCOLOR, WHITE);
}

/* Дробные числа: precision — знаков после точки, < 0 — 6 по умолчанию */
static inline int sys_format_double(char *out, size_t size, double value, int precision)
{
    union
    {
        double d;
        uint64_t u;
    } v = {value};

    return format_double_bits(out, size, v.u, precision);
}

static inline void sys_print_double(double value, int precision)
{
    char buf[FORMAT_DOUBLE_MAX_LEN];
    sys_format_double(buf, sizeof(buf), value, precision);
    sys_print(buf);
}

/* Память */
static inline void *sys_malloc(size_t n) { return (void *)SYS1(SYSCALL_MALLOC, n); }
static inline void sys_free(void *p) { SYS1(SYSCALL_FREE, p); }
static inline void sys_kmalloc_stats(void *buf) { SYS1(SYSCALL_KMALLOC_STATS, buf); }

/* Процессы и питание */
static inline unsigned long sys_task_create(const char *cmd) { return SYS1(SYSCALL_TASK_CREATE, cmd); }
static inline int sys_task_is_alive(unsigned long pid) { return SYS1(SYSCALL_TASK_IS_ALIVE, pid); }
static inline void sys_set_foreground(unsigned long pid) { SYS1(SYSCALL_SET_FOREGROUND, pid); }
static inline void sys_throw_exception(int code, const char *msg) { SYS2(THROW_AN_EXCEPTION, code, msg); }
static inline void sys_power_off(void) { SYS0(SYSCALL_POWER_OFF); }
static inline void sys_reboot(void) { SYS0(SYSCALL_REBOOT); }

static inline __attribute__((noreturn)) void sys_exit(int code)
{
    SYS1(SYSCALL_TASK_EXIT, code);
    for (;;)
        asm volatile("pause");
}

/* Сообщение об ошибке красным: before + arg + after, затем exit(1) */
static inline __attribute__((noreturn)) void die(const char *before, const char *arg, const char *after)
{
    sys_print_color(before, RED);
    sys_print_color(arg, RED);
    sys_print_color(after, RED);
    sys_putchar('\n');
    sys_exit(1);
}

#endif