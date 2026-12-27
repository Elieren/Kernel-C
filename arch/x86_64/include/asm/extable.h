#ifndef X86_64_EXTABLE_H
#define X86_64_EXTABLE_H

#include <stdint.h>

/* Таблица исключений: при #PF на инструкции ядра RIP заменяется на fixup. */

struct exception_table_entry
{
    int32_t insn;
    int32_t fixup;
};

extern const struct exception_table_entry __ex_table_start[];
extern const struct exception_table_entry __ex_table_end[];

static inline unsigned long ex_insn(const struct exception_table_entry *e)
{
    return (unsigned long)&e->insn + (long)e->insn;
}

static inline unsigned long ex_fixup(const struct exception_table_entry *e)
{
    return (unsigned long)&e->fixup + (long)e->fixup;
}

/* Найти *rip в __ex_table и подменить на fixup; 1 если найдено. */
int fixup_exception(uint64_t *rip);

/* Запись extable: from — инструкция, to — fixup при #PF. */
#define _ASM_EXTABLE(from, to)                 \
    ".pushsection __ex_table,\"a\"\n"          \
    ".balign 4\n"                              \
    ".long (" #from ") - .\n"                  \
    ".long (" #to ") - .\n"                    \
    ".popsection\n"

#endif /* X86_64_EXTABLE_H */
