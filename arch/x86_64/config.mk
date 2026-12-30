# =============================================================================
# Конфигурация архитектуры x86_64
# =============================================================================

# Флаги модели памяти/кода x86_64
ARCH_CFLAGS := -m64 -mno-red-zone -mcmodel=kernel

# Заголовки архитектуры
ARCH_INCLUDES := -Iarch/$(ARCH)/include

# Линковка: 64-битный ELF и архитектурный скрипт
ARCH_LDFLAGS := -m elf_x86_64 -T arch/$(ARCH)/boot/link.ld

# Ассемблер NASM
ARCH_ASMFLAGS       := -f elf64
ARCH_ASMFLAGS_DEBUG := $(ARCH_ASMFLAGS) -g -F dwarf
