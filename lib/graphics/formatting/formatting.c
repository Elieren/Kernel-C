#include "drivers/video/video.h"
#include "formatting.h"
#include "format_double.h"
#include "lib/string/string.h"
#include <stdint.h>
#include <limits.h>

#define TEMP_BUFFER_SIZE 64
#define DIGITS_LOWER "0123456789abcdef"
#define DIGITS_UPPER "0123456789ABCDEF"

static void utoa_unsigned(unsigned long long value, char *out, int base, const char *digits)
{
    char tmp[TEMP_BUFFER_SIZE];
    int pos = 0;

    if (value == 0)
    {
        out[0] = '0';
        out[1] = '\0';
        return;
    }

    while (value && pos < TEMP_BUFFER_SIZE - 1)
    {
        tmp[pos++] = digits[value % base];
        value /= base;
    }

    // Разворот строки
    for (int i = 0; i < pos; i++)
    {
        out[i] = tmp[pos - 1 - i];
    }
    out[pos] = '\0';
}

static void itoa_signed(long long value, char *out)
{
    if (value < 0)
    {
        *out++ = '-';
        if (value == LLONG_MIN)
        {
            utoa_unsigned((unsigned long long)(-(value + 1)) + 1ULL, out, 10, DIGITS_LOWER);
        }
        else
        {
            utoa_unsigned((unsigned long long)(-value), out, 10, DIGITS_LOWER);
        }
    }
    else
    {
        utoa_unsigned((unsigned long long)value, out, 10, DIGITS_LOWER);
    }
}

static void append_padded(char **pp, char *end, const char *s, int width, char pad,
                          int left, int precision)
{
    int len = (int)strlen(s);

    if (precision >= 0 && precision < len)
        len = precision;

    int padcnt = (width > len) ? (width - len) : 0;

    if (!left)
    {
        while (padcnt-- > 0 && *pp < end - 1)
            *(*pp)++ = pad;
    }

    for (int i = 0; i < len && *pp < end - 1; i++)
        *(*pp)++ = s[i];

    if (left)
    {
        while (padcnt-- > 0 && *pp < end - 1)
            *(*pp)++ = ' ';
    }
}

/* va_arg(.., double) в ядре не скомпилируется: берём биты из va_list по SysV ABI */
static uint64_t next_double_bits(va_list args)
{
    const void *src;

    if (args->fp_offset < 6 * 8 + 8 * 16) /* ещё в сохранённых xmm0..xmm7 */
    {
        src = (const char *)args->reg_save_area + args->fp_offset;
        args->fp_offset += 16;
    }
    else
    {
        src = args->overflow_arg_area;
        args->overflow_arg_area = (char *)args->overflow_arg_area + 8;
    }

    return *(const uint64_t *)src;
}

static int simple_vsnprintf(char *buf, size_t size, const char *fmt, va_list args)
{
    if (size == 0 || !fmt)
        return 0;

    char *p = buf;
    char *end = buf + size;

    while (*fmt && p < end - 1)
    {
        if (*fmt != '%')
        {
            *p++ = *fmt++;
            continue;
        }

        fmt++;
        char padchar = ' ';
        int left = 0;

        while (*fmt == '-' || *fmt == '0')
        {
            if (*fmt == '-')
                left = 1;
            else
                padchar = '0';
            fmt++;
        }

        int width = 0;
        while (*fmt >= '0' && *fmt <= '9')
        {
            width = width * 10 + (*fmt - '0');
            fmt++;
        }

        int precision = -1;
        if (*fmt == '.')
        {
            fmt++;
            precision = 0;
            while (*fmt >= '0' && *fmt <= '9')
            {
                /* для %f точность дальше режет format_double_bits() */
                if (precision < 100000)
                    precision = precision * 10 + (*fmt - '0');
                fmt++;
            }
        }

        if (left)
            padchar = ' ';

        // Обработка модификаторов длины
        int is_long = 0, is_longlong = 0;

        if (*fmt == 'l')
        {
            is_long = 1;
            fmt++;
            if (*fmt == 'l')
            {
                is_longlong = 1;
                fmt++;
            }
        }
        else if (*fmt == 'h')
        {
            fmt++; // Пропускаем 'h', используем int по умолчанию
            if (*fmt == 'h')
                fmt++;
        }

        char temp[TEMP_BUFFER_SIZE];

        switch (*fmt)
        {
        case 's':
        {
            const char *s = va_arg(args, const char *);
            append_padded(&p, end, s ? s : "(null)", width, padchar, left, precision);
            break;
        }
        case 'd':
        case 'i':
        {
            long long v = is_longlong ? va_arg(args, long long) : is_long ? va_arg(args, long)
                                                                          : va_arg(args, int);
            itoa_signed(v, temp);
            append_padded(&p, end, temp, width, padchar, left, -1);
            break;
        }
        case 'f':
        {
            char num[FORMAT_DOUBLE_MAX_LEN];
            uint64_t bits = next_double_bits(args);
            int len = format_double_bits(num, sizeof(num), bits, precision);
            const char *s = num;

            if (((bits >> 52) & 0x7FF) == 0x7FF)
                padchar = ' '; /* inf и nan нулями не дополняются */
            else if (padchar == '0' && *s == '-' && width > len)
            {
                if (p < end - 1)
                    *p++ = '-'; /* нули идут после знака */
                s++;
                width--;
            }
            append_padded(&p, end, s, width, padchar, left, -1);
            break;
        }
        case 'u':
        {
            unsigned long long v = is_longlong ? va_arg(args, unsigned long long) : is_long ? va_arg(args, unsigned long)
                                                                                            : va_arg(args, unsigned int);
            utoa_unsigned(v, temp, 10, DIGITS_LOWER);
            append_padded(&p, end, temp, width, padchar, left, -1);
            break;
        }
        case 'x':
        case 'X':
        {
            unsigned long long v = is_longlong ? va_arg(args, unsigned long long) : is_long ? va_arg(args, unsigned long)
                                                                                            : va_arg(args, unsigned int);
            utoa_unsigned(v, temp, 16, *fmt == 'X' ? DIGITS_UPPER : DIGITS_LOWER);
            append_padded(&p, end, temp, width, padchar, left, -1);
            break;
        }
        case 'p':
        {
            if (p < end - 2)
            {
                *p++ = '0';
                *p++ = 'x';
            }
            void *ptr = va_arg(args, void *);
            utoa_unsigned((unsigned long long)(uintptr_t)ptr, temp, 16, DIGITS_LOWER);
            append_padded(&p, end, temp, width, padchar, left, -1);
            break;
        }
        case 'c':
        {
            if (p < end - 1)
                *p++ = (char)va_arg(args, int);
            break;
        }
        case '%':
            if (p < end - 1)
                *p++ = '%';
            break;
        default:
            if (p < end - 1)
                *p++ = '%';
            if (*fmt && p < end - 1)
                *p++ = *fmt;
            break;
        }

        if (*fmt)
            fmt++;
    }

    *p = '\0';
    return (int)(p - buf);
}

int vkformat(char *buffer, size_t size, const char *format, va_list args)
{
    if (!buffer || size == 0 || !format)
        return -1;

    return simple_vsnprintf(buffer, size, format, args);
}

int vkprint(const uint8_t type, const char *format, va_list args)
{
    if (!format)
    {
        video_print_string("PRINT ERROR: Format string is NULL\n", 0x00FF0000);
        return -1;
    }

    uint32_t colors[] = {
        [KPRINT_NORMAL] = 0x00FFFFFF,
        [KPRINT_LOG] = 0x00FFFF00,
        [KPRINT_ERROR] = 0x00FF0000,
        [KPRINT_SUCCESS] = 0x0000FF00,
    };

    if (type >= sizeof(colors) / sizeof(colors[0]))
    {
        video_print_string("PRINT ERROR: Invalid 'kprint' argument (type)\n", 0x00FF0000);
        return -1;
    }

    char buffer[KPRINT_BUFFER_SIZE];
    int r = simple_vsnprintf(buffer, sizeof(buffer), format, args);

    if (r < 0)
    {
        video_print_string("PRINT ERROR: String formatting failed\n", 0x00FF0000);
        return -1;
    }

    video_print_string(buffer, colors[type]);
    return 0;
}