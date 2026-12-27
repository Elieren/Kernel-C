; isr_stubs.asm — точки входа CPU-исключений 0..31, кадр = exception_frame_t
[BITS 64]

%include "arch/x86_64/interrupt/swapgs.inc"

extern exception_dispatch
extern g_percpu_gs_lo
extern g_percpu_gs_hi

; без кода ошибки: кладём 0
%macro ISR_NOERR 1
global isr_stub_%1
isr_stub_%1:
    push qword 0
    push qword %1
    jmp isr_exception_common
%endmacro

; код ошибки уже на стеке
%macro ISR_ERR 1
global isr_stub_%1
isr_stub_%1:
    push qword %1
    jmp isr_exception_common
%endmacro

section .text

ISR_NOERR 0     ; #DE Divide Error
ISR_NOERR 1     ; #DB Debug
ISR_NOERR 2     ; NMI (IST2)
ISR_NOERR 3     ; #BP Breakpoint
ISR_NOERR 4     ; #OF Overflow
ISR_NOERR 5     ; #BR BOUND Range
ISR_NOERR 6     ; #UD Invalid Opcode
ISR_NOERR 7     ; #NM Device Not Available
ISR_ERR   8     ; #DF Double Fault (IST1)
ISR_NOERR 9     ; Coprocessor Segment Overrun
ISR_ERR   10    ; #TS Invalid TSS
ISR_ERR   11    ; #NP Segment Not Present
ISR_ERR   12    ; #SS Stack-Segment Fault
ISR_ERR   13    ; #GP General Protection
ISR_ERR   14    ; #PF Page Fault
ISR_NOERR 15    ; reserved
ISR_NOERR 16    ; #MF x87 FP Error
ISR_ERR   17    ; #AC Alignment Check
ISR_NOERR 18    ; #MC Machine Check (IST3)
ISR_NOERR 19    ; #XM SIMD FP Exception
ISR_NOERR 20    ; #VE Virtualization
ISR_ERR   21    ; #CP Control Protection
ISR_NOERR 22    ; reserved
ISR_NOERR 23    ; reserved
ISR_NOERR 24    ; reserved
ISR_NOERR 25    ; reserved
ISR_NOERR 26    ; reserved
ISR_NOERR 27    ; reserved
ISR_NOERR 28    ; #HV Hypervisor Injection
ISR_ERR   29    ; #VC VMM Communication
ISR_ERR   30    ; #SX Security
ISR_NOERR 31    ; reserved

; общий вход: на стеке vector, error_code и кадр CPU
isr_exception_common:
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

    ; r12 = 1, если сделан swapgs
    PARANOID_SWAPGS_ENTRY r12

    ; выравниваем стек под ABI, rbx хранит исходный RSP
    mov  rdi, rsp
    mov  rbx, rsp
    and  rsp, -16
    call exception_dispatch
    mov  rsp, rbx

    PARANOID_SWAPGS_EXIT r12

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

    add rsp, 16     ; vector и error_code
    iretq

section .note.GNU-stack
; empty
