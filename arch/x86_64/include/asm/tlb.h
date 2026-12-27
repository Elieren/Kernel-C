#ifndef X86_64_TLB_H
#define X86_64_TLB_H

#include <stdint.h>
#include <stddef.h>

/* TLB shootdown: tlb_flush_mm() для процесса, tlb_flush_range() для ядра; страницу освобождать после возврата. */

void tlb_cpu_online(void);
void tlb_cpu_offline(void);

/* Вызывать до записи CR3 и с IF=0 */
void tlb_set_active_root(uint64_t root);

struct mm_struct;

/* Сброс [va, va+size) на ядрах с активным mm; size == 0 — весь TLB. */
void tlb_flush_mm(struct mm_struct *mm, uint64_t va, size_t size);

/* Сброс [va, va+size) на всех ядрах, где загружен pml4 (0 — на всех);
 * size == 0 — сбросить TLB целиком. Ждёт ack. */
void tlb_flush_range(uint64_t root, uint64_t va, size_t size);

/* Обязателен в долгих ожиданиях с IF=0: IPI туда не доходит */
void tlb_service_pending(void);

void tlb_ipi_handler(void);

#endif /* X86_64_TLB_H */
