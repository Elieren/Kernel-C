#include <asm/fpu.h>
#include <string.h>
#include <stdbool.h>

static uint8_t fpu_initial_state[FPU_STATE_SIZE] __attribute__((aligned(16)));
static uint8_t fpu_state_ready = 0; /* 0 — нет, 1 — идёт, 2 — готово */

void fpu_init(void)
{
    static const uint32_t mxcsr_default = 0x1F80; /* все исключения замаскированы */

    uint8_t expected = 0;
    /* Один раз на систему, остальные ядра ждут готовности буфера */
    if (!__atomic_compare_exchange_n(&fpu_state_ready, &expected, 1, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
    {
        while (__atomic_load_n(&fpu_state_ready, __ATOMIC_ACQUIRE) != 2)
            __asm__ volatile("pause");
        return;
    }

    __asm__ volatile("fninit");
    __asm__ volatile("ldmxcsr %0" ::"m"(mxcsr_default));
    __asm__ volatile("fxsave %0" : "=m"(fpu_initial_state));

    __atomic_store_n(&fpu_state_ready, 2, __ATOMIC_RELEASE);
}

void fpu_state_reset(void *buf)
{
    fpu_init();
    memcpy(buf, fpu_initial_state, FPU_STATE_SIZE);
}

void fpu_save(void *buf)
{
    __asm__ volatile("fxsave %0" : "=m"(*(uint8_t(*)[FPU_STATE_SIZE])buf) : : "memory");
}

void fpu_restore(const void *buf)
{
    __asm__ volatile("fxrstor %0" : : "m"(*(const uint8_t(*)[FPU_STATE_SIZE])buf) : "memory");
}

void kernel_fpu_begin(kernel_fpu_t *saved)
{
    fpu_save(saved->state);
    fpu_init(); /* повторный вызов ничего не делает */
    fpu_restore(fpu_initial_state);
}

void kernel_fpu_end(const kernel_fpu_t *saved)
{
    fpu_restore(saved->state);
}
