# =============================================================================
# Конфигурация проекта
# =============================================================================

# Инструменты сборки
CC      := gcc
LD      := ld
AS      := nasm
QEMU    := qemu-system-x86_64

# Флаги компилятора (добавлен -I. для использования полных путей)
# higher-half: -mcmodel=kernel; GRUB не грузит ELF с релокациями
BASE_CFLAGS := $(ARCH_CFLAGS) -I. -Iinclude $(ARCH_INCLUDES) \
	           -ffreestanding -nostdlib -fno-builtin -fno-stack-protector \
	           -Wall -Wextra -O2 -mgeneral-regs-only -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0 \
	           -fno-pic -fno-pie -fno-plt

# те же флаги модели памяти, что и BASE_CFLAGS
DEBUG_CFLAGS := $(ARCH_CFLAGS) -I. -Iinclude $(ARCH_INCLUDES) \
	            -g -O0 -DDEBUG -ffreestanding -nostdlib -fno-builtin \
	            -fno-stack-protector -Wall -Wextra \
	            -fno-pic -fno-pie -fno-plt

# Флаги линковки
# страницы по 4 КиБ, без RWX-стека
LDFLAGS := $(ARCH_LDFLAGS) -nostdlib \
           -z max-page-size=0x1000 -z common-page-size=0x1000 -z noexecstack

# Флаги ассемблера
ASMFLAGS       := $(ARCH_ASMFLAGS)
ASMFLAGS_DEBUG := $(ARCH_ASMFLAGS_DEBUG)

# Директории
BUILD_DIR := build
ISO_DIR   := iso
BOOT_DIR  := $(ISO_DIR)/boot

# Выходные файлы
BUILD_KERNEL := $(BUILD_DIR)/kernel.elf

# Опции QEMU
QEMU_OPTS ?=