#ifndef X86_64_UACCESS_H
#define X86_64_UACCESS_H

#include <stdint.h>
#include <stddef.h>

/* Результат обхода таблиц для user-страницы. */
#define ARCH_PAGE_ABSENT 0   /* записи нет (demand paging — проверит VMA) */
#define ARCH_PAGE_OK     1   /* страница present и права есть             */
#define ARCH_PAGE_DENIED (-1) /* present, но прав нет / крупная страница  */

int arch_user_page_lookup(const uint64_t *pt_root, uint64_t va, int need_write);

/* Все страницы [va, va+len) — supervisor в текущем CR3. */
int arch_kernel_page_ok(uint64_t va, size_t len, int need_write);

/* Копирование user <-> kernel с extable и SMAP; возвращает остаток n. */
size_t arch_raw_copy_user(void *dst, const void *src, size_t n);

#endif /* X86_64_UACCESS_H */
