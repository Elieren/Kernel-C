#ifndef X86_64_MCE_H
#define X86_64_MCE_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* Включает CR4.MCE и банки MCA на текущем ядре (после загрузки IDT) */
void mce_init_cpu(void);

/* Разбор #MC: банки в serial, summary — описание для panic().
 * true — можно продолжать (RIPV=1, нет UC/PCC) */
bool mce_handle(char *summary, size_t size);

#endif /* X86_64_MCE_H */
