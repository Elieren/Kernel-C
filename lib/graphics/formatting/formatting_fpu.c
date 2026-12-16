/* va_start сохраняет xmm, поэтому функции с "..." собираются с SSE. Их зовёт
 * всё ядро без kernel_fpu_begin(): кроме va_start и вызова здесь ничего нельзя. */
#include "formatting.h"

int kformat(char *buffer, size_t size, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    int result = vkformat(buffer, size, format, args);
    va_end(args);
    return result;
}

int kprint(const uint8_t type, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    int result = vkprint(type, format, args);
    va_end(args);
    return result;
}
