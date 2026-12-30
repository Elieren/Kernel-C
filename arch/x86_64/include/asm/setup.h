#ifndef X86_64_SETUP_H
#define X86_64_SETUP_H

#include <stdint.h>
#include <stdbool.h>
#include <boot/bootinfo.h>

/* Фазы инициализации ядра x86_64; вызываются из kernel/kernel.c в
   фиксированном порядке. */

void arch_setup_check_boot_rsp(void);
void arch_setup_early(void);
void arch_setup_check_kernel_entry(const void *entry);
void arch_setup_check_bootinfo(const boot_info_t *info);
void arch_setup_mce_cpu(void);
void arch_setup_report_nx(void);
void arch_setup_ist_guarded(void);
void arch_setup_video_register(bool linear_fb);
void arch_setup_sound_register(void);
void arch_setup_input_register(void);
void arch_setup_smp(const boot_info_t *info);
unsigned arch_serial_irq_line(uint16_t port);

#endif /* X86_64_SETUP_H */
