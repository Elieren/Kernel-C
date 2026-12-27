; isr80.asm
[bits 64]
%include "arch/x86_64/interrupt/swapgs.inc"

extern syscall_handler
global isr80

isr80:
    SWAPGS_IF_USER 8
    SANITIZE_FLAGS
    ; Сохраняем остальные регистры (они не в структуре, но сохранены для контекста)
    push    r15
    push    r14
    push    r13
    push    r12
    push    r11
    push    rbp
    push    rbx
    push    rcx
    
    ; Сохраняем нужные регистры (совпадают со структурой)
    push    r9
    push    r8
    push    r10
    push    rdx
    push    rsi
    push    rdi
    push    rax
    
    mov     rdi, rsp    ; struct syscall_regs* (rax,rdi,rsi,rdx,r10,r8,r9)
    ; rsi — кадр iretq за 15 сохранёнными qword (менять вместе с push)
    lea     rsi, [rsp + 15*8]
    call    syscall_handler
    
    mov     [rsp], rax
    
    ; Восстанавливаем в обратном порядке
    pop     rax
    pop     rdi
    pop     rsi
    pop     rdx
    pop     r10
    pop     r8
    pop     r9
    pop     rcx
    pop     rbx
    pop     rbp
    pop     r11
    pop     r12
    pop     r13
    pop     r14
    pop     r15
    
    IRETQ_USER_RSP_CHECK
    SWAPGS_IF_USER 8
    iretq

section .note.GNU-stack