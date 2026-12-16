#include "ac97_fpu.h"

#define PI 3.14159265358979323846

void ac97_sin_table_fill(int16_t table[256], int amplitude)
{
    for (int t = 0; t < 256; t++)
    {
        double s;
        __asm__ volatile("fsin" : "=t"(s) : "0"(2.0 * PI * t / 256));

        double v = s * amplitude;
        table[t] = (int16_t)(v < 0 ? v - 0.5 : v + 0.5);
    }
}
