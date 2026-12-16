/* double -> строка как "%.*f" в libc, считается целыми числами (без FPU) */
#ifndef FORMAT_DOUBLE_H
#define FORMAT_DOUBLE_H

#include <stddef.h>
#include <stdint.h>

#define FORMAT_DOUBLE_MAX_PRECISION 40
/* знак + 309 цифр целой части + точка + дробная часть + '\0' */
#define FORMAT_DOUBLE_MAX_LEN 360
#define FORMAT_DOUBLE_LIMBS 36 /* длинное число: 36 * 32 бита */

/* Возвращает длину записанной строки; лишнее при нехватке места отбрасывается */
static inline int format_double_bits(char *out, size_t size, uint64_t bits, int precision)
{
    uint32_t big[FORMAT_DOUBLE_LIMBS];
    char digits[FORMAT_DOUBLE_MAX_LEN]; /* [0] — под перенос при округлении */
    char rev[FORMAT_DOUBLE_MAX_LEN];
    size_t pos = 0;

    if (!out || size == 0)
        return 0;
    if (precision < 0)
        precision = 6;
    if (precision > FORMAT_DOUBLE_MAX_PRECISION)
        precision = FORMAT_DOUBLE_MAX_PRECISION;

    int exp = (int)((bits >> 52) & 0x7FF);
    uint64_t mant = bits & ((1ULL << 52) - 1);

    if ((bits >> 63) && pos + 1 < size)
        out[pos++] = '-';

    if (exp == 0x7FF)
    {
        for (const char *w = mant ? "nan" : "inf"; *w && pos + 1 < size; w++)
            out[pos++] = *w;
        out[pos] = '\0';
        return (int)pos;
    }

    if (exp)
        mant |= 1ULL << 52;
    else
        exp = 1; /* денормализованное */
    int e = exp - 1075; /* значение = mant * 2^e */

    /* целая часть: делим длинное число на 10 */
    uint64_t ipart = e >= 0 ? mant : (-e < 64 ? mant >> -e : 0);
    int shift = e > 0 ? e : 0;
    int limb = shift / 32, bit = shift % 32;

    for (int i = 0; i < FORMAT_DOUBLE_LIMBS; i++)
        big[i] = 0;
    big[limb] = (uint32_t)(ipart << bit);
    big[limb + 1] = (uint32_t)(ipart >> (32 - bit));
    big[limb + 2] = bit ? (uint32_t)(ipart >> (64 - bit)) : 0;

    int ni = 0;
    uint32_t rest;
    do
    {
        uint64_t rem = 0;
        rest = 0;
        for (int i = FORMAT_DOUBLE_LIMBS - 1; i >= 0; i--)
        {
            uint64_t cur = (rem << 32) | big[i];
            big[i] = (uint32_t)(cur / 10);
            rem = cur % 10;
            rest |= big[i];
        }
        rev[ni++] = (char)('0' + rem);
    } while (rest);

    int n = 0;
    digits[n++] = '0';
    while (ni)
        digits[n++] = rev[--ni];
    int int_end = n;

    /* дробная часть frac / 2^k: умножаем на 10, цифра — всё выше бита k */
    int k = e < 0 ? -e : 0;
    uint64_t frac = k == 0 ? 0 : (k < 64 ? mant & ((1ULL << k) - 1) : mant);

    for (int i = 0; i < FORMAT_DOUBLE_LIMBS; i++)
        big[i] = 0;
    big[0] = (uint32_t)frac;
    big[1] = (uint32_t)(frac >> 32);
    limb = k / 32;
    bit = k % 32;

    for (int j = 0; j < precision; j++)
    {
        uint64_t carry = 0;
        for (int i = 0; i < FORMAT_DOUBLE_LIMBS; i++)
        {
            uint64_t cur = (uint64_t)big[i] * 10 + carry;
            big[i] = (uint32_t)cur;
            carry = cur >> 32;
        }
        uint64_t top = ((uint64_t)big[limb + 1] << 32) | big[limb];
        digits[n++] = (char)('0' + (k ? (top >> bit) & 15 : 0));
        big[limb] &= (1U << bit) - 1;
        big[limb + 1] = 0;
    }

    /* до ближайшего, половина к чётному */
    if (k)
    {
        int h = k - 1;
        if ((big[h / 32] >> (h % 32)) & 1)
        {
            uint32_t low = big[h / 32] & ((1U << (h % 32)) - 1);
            for (int i = 0; i < h / 32; i++)
                low |= big[i];
            if (low || ((digits[n - 1] - '0') & 1))
            {
                int i = n - 1;
                while (digits[i] == '9')
                    digits[i--] = '0';
                digits[i]++;
            }
        }
    }

    for (int i = digits[0] == '0' ? 1 : 0; i < n && pos + 1 < size; i++)
    {
        if (i == int_end)
        {
            out[pos++] = '.';
            if (pos + 1 >= size)
                break;
        }
        out[pos++] = digits[i];
    }
    out[pos] = '\0';
    return (int)pos;
}

#endif
