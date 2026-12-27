; swapgs.inc — переключение GS между пользователем и ядром
; Обычные входы решают по CS кадра, исключения — по IA32_GS_BASE
; (NMI, #MC, #DB могут прийти до swapgs). lfence — CVE-2019-1125

%define MSR_GS_BASE 0xC0000101

; SWAPGS_IF_USER off — swapgs, если CS в [rsp+off] из ring 3 (портит только флаги)
%macro SWAPGS_IF_USER 1
    test byte [rsp + %1], 3
    jz %%done
    swapgs
%%done:
    lfence
%endmacro

; PARANOID_SWAPGS_ENTRY reg — swapgs, если GS_BASE вне g_cpu_local[]; reg = 1, если сделан.
; Портит rax, rcx, rdx; reg — callee-saved
%macro PARANOID_SWAPGS_ENTRY 1
    mov ecx, MSR_GS_BASE
    rdmsr
    shl rdx, 32
    or rax, rdx
    xor %1, %1
    cmp rax, [rel g_percpu_gs_lo]
    jb %%swap
    cmp rax, [rel g_percpu_gs_hi]
    jb %%done
%%swap:
    swapgs
    mov %1, 1
%%done:
    lfence
%endmacro

; PARANOID_SWAPGS_EXIT reg — вернуть GS, если вход делал swapgs
%macro PARANOID_SWAPGS_EXIT 1
    test %1, %1
    jz %%done
    swapgs
%%done:
%endmacro

; SANITIZE_FLAGS — сбросить DF/AC из ring 3 (pushfq/popfq: clac #UD без SMAP)
%macro SANITIZE_FLAGS 0
    cld
    pushfq
    and qword [rsp], ~0x40000
    popfq
%endmacro

; IRETQ_USER_RSP_CHECK — перед SWAPGS_IF_USER: канонический RSP ring-3, иначе kill
extern user_bad_frame_exit

%macro IRETQ_USER_RSP_CHECK 0
    test byte [rsp + 8], 3
    jz %%ok
    push rax
    mov rax, [rsp + 32]        ; RSP из кадра (rip,cs,rflags,rsp,ss)
    shr rax, 47
    test rax, rax
    pop rax
    jz %%ok
    and rsp, -16
    call user_bad_frame_exit
%%ok:
%endmacro
