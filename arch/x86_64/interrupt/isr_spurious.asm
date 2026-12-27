; isr_spurious.asm — заглушки для spurious (0xFF).
[BITS 64]
%include "arch/x86_64/interrupt/swapgs.inc"

global isr_spurious
isr_spurious:
    ; Настоящий обработчик не нужен, но кадр возврата в ring 3 проверяем.
    SWAPGS_IF_USER 8
    SANITIZE_FLAGS
    IRETQ_USER_RSP_CHECK
    SWAPGS_IF_USER 8
    iretq

section .note.GNU-stack
; empty