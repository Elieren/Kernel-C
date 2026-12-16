#ifndef X86_64_FPU_H
#define X86_64_FPU_H

#include <stdint.h>

/* Размер области FXSAVE (x87 + SSE), буфер должен быть выровнен по 16. */
#define FPU_STATE_SIZE 512

/* Снять эталонное «чистое» состояние FPU. */
void fpu_init(void);

/* Заполнить буфер эталонным состоянием (для новой задачи). */
void fpu_state_reset(void *buf);

void fpu_save(void *buf);
void fpu_restore(const void *buf);

/* FPU в ядре: код с float/double/SSE живёт в *_fpu.c и вызывается между
 * kernel_fpu_begin() и kernel_fpu_end(), они сохраняют регистры задачи. */
typedef struct
{
    uint8_t state[FPU_STATE_SIZE] __attribute__((aligned(16)));
} kernel_fpu_t;

void kernel_fpu_begin(kernel_fpu_t *saved);
void kernel_fpu_end(const kernel_fpu_t *saved);

#endif
