; isr33.asm — 64-bit версия для клавиатурного прерывания
[BITS 64]
%include "arch/x86_64/interrupt/swapgs.inc"

global isr33
extern ps2_keyboard_handler

isr33:
    SWAPGS_IF_USER 8
    SANITIZE_FLAGS
    ; сохраняем регистры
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

    ; вызываем C-обработчик
    call ps2_keyboard_handler

    ; восстанавливаем регистры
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

section .note.GNU-stack
; empty
