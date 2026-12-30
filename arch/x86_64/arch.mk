# =============================================================================
# Архитектурно-зависимый код x86_64
# =============================================================================

# Ассемблерные файлы
ARCH_ASM_SRCS := \
	arch/x86_64/boot/kernel.asm \
	arch/x86_64/boot/smp/trampoline.asm \
	arch/x86_64/tables/lidt_load.asm \
	arch/x86_64/interrupt/isr32.asm \
	arch/x86_64/interrupt/isr33.asm \
	arch/x86_64/interrupt/isr44.asm \
	arch/x86_64/interrupt/isr_ide.asm \
	arch/x86_64/interrupt/isr_serial.asm \
	arch/x86_64/interrupt/isr80.asm \
	arch/x86_64/interrupt/isr_ipi.asm \
	arch/x86_64/interrupt/isr_lapic_timer.asm \
	arch/x86_64/interrupt/isr_yield.asm \
	arch/x86_64/interrupt/isr_spurious.asm \
	arch/x86_64/kernel/smp/idle.asm \
	arch/x86_64/interrupt/isr_stubs.asm

# C файлы
ARCH_C_SRCS := \
	arch/x86_64/boot/bootinfo.c \
	arch/x86_64/boot/mb2/mb2.c \
	arch/x86_64/boot/acpi/acpi.c \
	arch/x86_64/tables/idt.c \
	arch/x86_64/tables/tss.c \
	arch/x86_64/irqchip/pic.c \
	arch/x86_64/irqchip/ioapic.c \
	arch/x86_64/irqchip/lapic.c \
	arch/x86_64/kernel/smp/smp.c \
	arch/x86_64/kernel/setup/setup.c \
	arch/x86_64/kernel/sched/multitask.c \
	arch/x86_64/kernel/fpu/fpu.c \
	arch/x86_64/kernel/exception/exception.c \
	arch/x86_64/kernel/mce/mce.c \
	arch/x86_64/kernel/power/poweroff.c \
	arch/x86_64/kernel/power/reboot.c \
	arch/x86_64/kernel/panic/panic.c \
	arch/x86_64/kernel/time/timer.c \
	arch/x86_64/kernel/time/rtc.c \
	arch/x86_64/mm/dmap/dmap.c \
	arch/x86_64/mm/kmap.c \
	arch/x86_64/mm/mmio.c \
	arch/x86_64/mm/uaccess.c \
	arch/x86_64/mm/extable.c \
	arch/x86_64/mm/paging/paging.c \
	arch/x86_64/mm/tlb/tlb.c

# Добавление в общие списки
SRCS_ASM += $(ARCH_ASM_SRCS)
SRCS_C += $(ARCH_C_SRCS)