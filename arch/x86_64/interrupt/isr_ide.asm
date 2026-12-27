; isr_ide.asm — 64-bit версия для прерывания IDE (IRQ14).
; Кадр как у isr_lapic_timer.asm: если IRQ разбудил ждущую задачу, переключаемся
; на неё сразу, не дожидаясь тика.
[BITS 64]
%include "arch/x86_64/interrupt/swapgs.inc"

global isr_ide
extern ide_irq_handler
extern schedule_from_isr

isr_ide:
    SWAPGS_IF_USER 8
    SANITIZE_FLAGS
    push rax
    push rcx
    push rdx
    push rbx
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

    push qword 0            ; err_code
    push qword 0x2E         ; int_no = IDE_PRIMARY

    call ide_irq_handler    ; EOI внутри; eax != 0 — есть кого запустить
    test eax, eax
    jz .restore

    sub rsp, 16
    lea rdi, [rsp + 16]     ; frame pointer
    mov rsi, rsp            ; &out_slot
    call schedule_from_isr
    mov rsp, [rsp]          ; переключаемся на новый кадр

.restore:
    add rsp, 16             ; убрать int_no/err_code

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
    pop rbx
    pop rdx
    pop rcx
    pop rax

    IRETQ_USER_RSP_CHECK
    SWAPGS_IF_USER 8
    iretq

section .note.GNU-stack
; empty
