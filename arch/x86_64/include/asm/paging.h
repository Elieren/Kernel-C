#ifndef X86_64_PAGING_H
#define X86_64_PAGING_H

#include <stdint.h>
#include <stdbool.h>

/* CR3 ядра (PA + флаги); доступен ассемблерному ap_entry64. */
extern uint64_t g_kernel_cr3;

/* ─── NX (No-Execute) ───────────────────────────────────────────── */
bool paging_nx_supported(void);
bool paging_nx_enabled(void);
bool paging_nx_usable(void);

#endif /* X86_64_PAGING_H */
