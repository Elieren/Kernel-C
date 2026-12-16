#ifndef KPRINT_H
#define KPRINT_H

#include <stddef.h>
#include <stdarg.h>
#include <stdint.h>

#define KPRINT_BUFFER_SIZE 512

enum kprint_type
{
    KPRINT_LOG,
    KPRINT_ERROR,
    KPRINT_SUCCESS,
    KPRINT_NORMAL,
};

/* %s %d %i %u %x %X %p %c %f, флаги 0 и '-', ширина, точность (%.3s усекает,
 * %.3f знаки после точки, для целых игнорируется). double передают только
 * из *_fpu.c. */
int kprint(const uint8_t type, const char *format, ...);
int kformat(char *buffer, size_t size, const char *format, ...);
int vkformat(char *buffer, size_t size, const char *format, va_list args);
int vkprint(const uint8_t type, const char *format, va_list args);

#endif
