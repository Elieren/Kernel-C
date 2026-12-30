#ifndef X86_64_BARRIER_H
#define X86_64_BARRIER_H

/* Барьер записи для DMA: компилятор не должен переставлять записи. */
#define dma_wmb() __asm__ volatile("" ::: "memory")

#endif /* X86_64_BARRIER_H */
