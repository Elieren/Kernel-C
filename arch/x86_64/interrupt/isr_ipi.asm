; isr_ipi.asm — обработчики IPI.
; Тик планировщика на AP идёт от собственного таймера LAPIC
[BITS 64]

; IPI: остановить ядро (паника). Не возвращается, EOI не шлём.
extern smp_ipi_halt_handler
global isr_ipi_halt
isr_ipi_halt:
    cli
    and rsp, -16
    call smp_ipi_halt_handler
.dead:
    cli
    hlt
    jmp .dead

; IPI: TLB shootdown. Сохраняются только caller-saved регистры.
extern tlb_ipi_handler
global isr_ipi_tlb
isr_ipi_tlb:
    push rax
    push rcx
    push rdx
    push rsi
    push rdi
    push r8
    push r9
    push r10
    push r11

    call tlb_ipi_handler

    pop r11
    pop r10
    pop r9
    pop r8
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rax
    
    iretq

section .note.GNU-stack
; empty
