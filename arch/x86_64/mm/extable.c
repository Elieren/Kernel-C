/* extable.c — поиск fixup в __ex_table (x86_64). */

#include <asm/extable.h>
#include <stdint.h>

int fixup_exception(uint64_t *rip)
{
    if (!rip)
        return 0;

    for (const struct exception_table_entry *e = __ex_table_start;
         e < __ex_table_end; e++)
    {
        if (ex_insn(e) != *rip)
            continue;

        *rip = ex_fixup(e);
        return 1;
    }
    return 0;
}
