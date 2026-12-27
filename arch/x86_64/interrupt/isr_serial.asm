; isr_serial.asm — прерывания COM-портов: IRQ3 (COM2/COM4) и IRQ4 (COM1/COM3)
[BITS 64]
%include "arch/x86_64/interrupt/swapgs.inc"

extern uart16550_irq_handler

%macro SERIAL_ISR 1
global isr_serial%1
isr_serial%1:
    SWAPGS_IF_USER 8
    SANITIZE_FLAGS
    push rax
    push rbx
    push rcx
    push rdx
    push rbp
    push rsi
    push rdi
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15

    mov edi, %1
    call uart16550_irq_handler

    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rdi
    pop rsi
    pop rbp
    pop rdx
    pop rcx
    pop rbx
    pop rax

    IRETQ_USER_RSP_CHECK
    SWAPGS_IF_USER 8
    iretq
%endmacro

SERIAL_ISR 3
SERIAL_ISR 4

section .note.GNU-stack
; empty
