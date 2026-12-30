#ifndef UACCESS_H
#define UACCESS_H

#include <stdint.h>
#include <stddef.h>

#include "mm/layout.h"

/* 1, если [uaddr, uaddr+len) целиком в user-страницах задачи. */
int user_range_ok(uint64_t *pt_root, uint64_t uaddr, size_t len);

/* То же для текущей задачи. */
int user_range_ok_current(uint64_t uaddr, size_t len);

/* Как user_range_ok*, но страницы ещё и записываемые: для буферов, куда пишет ядро */
int user_range_ok_write(uint64_t *pt_root, uint64_t uaddr, size_t len);
int user_range_ok_current_write(uint64_t uaddr, size_t len);

/* Длина строки в user-памяти текущей задачи (без '\0'); -1, если нет
   '\0' в пределах cap или байты выходят за user-страницы. */
int user_strlen(const char *s, size_t cap);

/* Копирование между ядром и user-памятью. */
#define UACCESS_OK     0
#define UACCESS_EFAULT (-14) /* нечитаемый/незаписываемый user-адрес */

/* Скопировать n байт из user в ядро. 0 — успех, UACCESS_EFAULT — ошибка; при ошибке допустима частичная копия. Буфер ядра копируется напрямую. */
int copy_from_user(void *dst_kernel, const void *src_user, size_t n);

/* Скопировать n байт из ядра в user (правила те же, что у copy_from_user). */
int copy_to_user(void *dst_user, const void *src_kernel, size_t n);

/* Скопировать строку из user в буфер ядра, не более cap-1 байт + '\0'.
   Возвращает длину (без '\0'), либо UACCESS_EFAULT, если нет '\0' в пределах
   cap или байты вышли за доступные user-страницы. */
int strncpy_from_user(char *dst_kernel, const char *src_user, size_t cap);

/* 1, если [p, p+len) — память ядра, 0 — user-адрес или мусор. */
int ua_is_kernel_buf(const void *p, size_t len);


#endif