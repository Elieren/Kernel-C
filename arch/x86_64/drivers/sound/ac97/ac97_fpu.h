#ifndef AC97_FPU_H
#define AC97_FPU_H

#include <stdint.h>

/* Вызывать между kernel_fpu_begin() и kernel_fpu_end() */
void ac97_sin_table_fill(int16_t table[256], int amplitude);

#endif
