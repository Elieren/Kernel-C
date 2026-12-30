#ifndef X86_64_MEMCPY_H
#define X86_64_MEMCPY_H

#include <stddef.h>

#define ARCH_HAS_COPY_FORWARD 1

/* Быстрое копирование вперёд на x86_64 (DF сбрасывается перед rep movsb). */
static inline void arch_copy_forward(void *dst, const void *src, size_t n)
{
    __asm__ volatile(
        "cld; rep movsb"
        : "+D"(dst), "+S"(src), "+c"(n)
        :
        : "memory");
}

#endif /* X86_64_MEMCPY_H */
