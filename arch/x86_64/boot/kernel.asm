; kernel.asm - 32-bit start -> long mode -> higher-half -> kmain (64-bit)
; Assemble with: nasm -f elf64 kernel.asm -o build/kernel.asm.o

%define MAX_CPUS 1024   ; = SMP_MAX_CPUS / MAX_TSS

%define CPUID_LEAF_FEATURES     0x00000001
%define CPUID_LEAF_EXT_BASIC    0x80000000
%define CPUID_LEAF_EXT_FEATURES 0x80000001
%define CPUID_EXT_NX_BIT        20      ; CPUID.80000001h:EDX[20]
%define MSR_IA32_EFER           0xC0000080
%define EFER_LME_BIT            8
%define EFER_NXE_BIT            11

[BITS 32]

section .multiboot
    align 8

    ; --------------------
    ; Multiboot v1 (минимальный)
    ; --------------------
    align 4
mb1_start:
    dd 0x1BADB002              ; magic
    dd 0x00000000              ; flags = 0 (минимальный)
    dd -(0x1BADB002 + 0x00000000) ; checksum

    ; --------------------
    ; Multiboot2 (минимальный)
    ; --------------------
    align 8
mb2_start:
    dd 0xE85250D6              ; magic (multiboot2)
    dd 0x00000000              ; architecture (0 = i386)
    dd mb2_end - mb2_start     ; header length (в байтах)
    ; checksum = -(magic + arch + length)  (выражение ниже даёт 32-bit)
    dd 0x100000000 - (0xE85250D6 + 0x00000000 + (mb2_end - mb2_start))

    ; --- Framebuffer tag: режим выбирает GRUB (0 = любой), тег нужен для линейного фреймбуфера ---
    align 8
    dw 5        ; tag type = 5 (framebuffer request in header)
    dw 1        ; flags (bit0 = optional)
    dd 20       ; size of this tag
    dd 0        ; width
    dd 0        ; height
    dd 0        ; bpp

    ; --- End tag ---
    align 8
    dw 0
    dw 0
    dd 8

mb2_end:

; Загрузочные таблицы страниц (VMA == LMA): PML4[0] -> identity 0..4 ГиБ, PML4[511] -> окно ядра.
section .boot.data

align 4096
boot_pml4:
    dq boot_pdpt_ident + 0x003      ; PML4[0]   -> identity PDPT
    times 510 dq 0
    dq boot_pdpt_high + 0x003       ; PML4[511] -> высокий alias ядра

align 4096
boot_pdpt_ident:                    ; identity 0..4 ГиБ: PDPT[0..3] -> PD0..3
    dq boot_pd0 + 0x003
    dq boot_pd1 + 0x003
    dq boot_pd2 + 0x003
    dq boot_pd3 + 0x003
    times 508 dq 0

align 4096
boot_pdpt_high:                     ; высокий alias: только PDPT[510]
    times 510 dq 0
    dq boot_pd0 + 0x003             ; тот же PD, что и identity 0..1 ГиБ
    dq 0                            ; PDPT[511]

; PD0: 0x0000_0000 .. 0x3FF_FFFF (1 GiB)
align 4096
boot_pd0:
%assign j 0
%rep 512
    dq j * 0x200000 + 0x083
%assign j j + 1
%endrep

align 4096
boot_pd1:
%assign j 512
%rep 512
    dq j * 0x200000 + 0x083
%assign j j + 1
%endrep

align 4096
boot_pd2:
%assign j 1024
%rep 512
    dq j * 0x200000 + 0x083
%assign j j + 1
%endrep

align 4096
boot_pd3:
%assign j 1536
%rep 512
    dq j * 0x200000 + 0x083
%assign j j + 1
%endrep

; PDPT низкой identity для ap_boot_pml4: PDPT[0] -> boot_pd0 (0..1 ГиБ)
align 4096
global ap_boot_pdpt_low
ap_boot_pdpt_low:
    dq boot_pd0 + 0x003             ; PDPT[0] -> PD (identity 0..1 ГиБ)
    times 511 dq 0

; 1, если CPU поддерживает NX (читает kmain); .boot.data — пишется 32-битным кодом
align 4
global boot_nx_support
boot_nx_support:
    dd 0

; Конец загруженных данных .boot.* (нужен mb2_parse()).
align 8
global boot_image_end
boot_image_end:

; Загрузочная GDT: 0x08 — 64-битный код, 0x10 — данные (полная — gdt в .data)
section .boot.rodata

align 8
boot_gdt:
    dq 0x0000000000000000       ; 0x00: Null
    dq 0x00AF9A000000FFFF       ; 0x08: Kernel Code (L=1, DPL=0)
    dq 0x00AF92000000FFFF       ; 0x10: Kernel Data (L=1, DPL=0)
boot_gdt_end:

; 6-байтный дескриптор: в 32-битном режиме lgdt читает только 32 бита base
boot_gdt_desc:
    dw boot_gdt_end - boot_gdt - 1
    dd boot_gdt

; 32-битный старт: код исполняется по identity-адресам, только .boot.*
section .boot.text
[BITS 32]

global start
extern kmain
extern ap_main
extern g_kernel_cr3

start:
    cli
    cld

    ; --- Multiboot magic (EAX) сохраняем в callee-saved EBP до CPUID/CR3 ---
    mov ebp, eax

    ; --- Загружаем низкую GDT (base — 32-битный физический адрес) ---
    lgdt [boot_gdt_desc]

    ; --- Включаем PAE (CR4.PAE = 1) ---
    mov eax, cr4
    bts eax, 5
    mov cr4, eax

    ; --- CR3 = физический адрес boot_pml4 ---
    mov eax, boot_pml4
    mov cr3, eax

    ; --- NX: проверка CPUID (стек не используется, ebx -> edi) ---
    mov edi, ebx
    xor esi, esi
    xor eax, eax
    cpuid
    cmp eax, CPUID_LEAF_FEATURES
    jb .nx_done
    mov eax, CPUID_LEAF_EXT_BASIC
    cpuid
    cmp eax, CPUID_LEAF_EXT_FEATURES
    jb .nx_done
    mov eax, CPUID_LEAF_EXT_FEATURES
    cpuid
    bt edx, CPUID_EXT_NX_BIT
    jnc .nx_done
    mov esi, 1
.nx_done:
    mov ebx, edi
    mov [boot_nx_support], esi

    ; --- Включаем LME (бит 8) и NXE (бит 11, только если NX есть: иначе #GP) ---
    mov ecx, MSR_IA32_EFER
    rdmsr
    test esi, esi
    jz .no_nxe
    bts eax, EFER_NXE_BIT
.no_nxe:
    bts eax, EFER_LME_BIT
    wrmsr

    ; --- Включаем paging (CR0.PG = 1) ---
    mov eax, cr0
    bts eax, 31
    mov cr0, eax

    ; --- Far jump в 64-битный код: цель ниже 4 ГиБ (32-битный EIP) ---
    jmp 0x08:long_mode_entry32

; Первые инструкции 64-битного режима (ещё identity) -> переход на high-half
[BITS 64]
long_mode_entry32:
    mov rax, long_mode_entry_high
    jmp rax

; 64-bit entry (BSP), high-half; default rel — иначе NASM обрежет высокие адреса
section .text
[BITS 64]
default rel

long_mode_entry_high:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov ss, ax

    cld

    ; --- Стек: высокий (stack64_* в .bss) ---
    lea rsp, [rel stack64_top]
    and rsp, -16

    ; --- полная GDT ядра (иначе ltr не найдёт TSS) ---
    lgdt [rel gdt_desc]

    ; --- FPU/SSE, CR0.NE/WP/AM, кэш включён ---
    mov rax, cr0
    and rax, ~((1 << 2) | (1 << 3) | (1 << 29) | (1 << 30))
    or  rax, (1 << 1) | (1 << 5) | (1 << 16) | (1 << 18)
    mov cr0, rax
    mov rax, cr4
    or  rax, (1 << 9) | (1 << 10)
    mov cr4, rax

    ; --- SMEP/SMAP на BSP (CPUID портит ebx; сохраняем MBI и magic) ---
    mov r12d, ebx
    mov r13d, ebp
    call cpu_enable_smep_smap

    ; --- kmain(MBI phys, Multiboot magic); MBI ещё виден по identity ---
    mov edi, r12d
    mov esi, r13d
    call kmain

.hang64:
    cli
    hlt
    jmp .hang64

; 64-bit entry (AP): трамплин передаёт rsp/rdi, CR3 — ap_boot_pml4; затем kernel PML4.
global ap_entry64
ap_entry64:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov ss, ax

    ; --- SMEP/SMAP на AP ---
    call cpu_enable_smep_smap

    mov rax, [rel g_kernel_cr3]   ; физ. адрес корня kernel PML4
    mov cr3, rax                  ; заодно сбрасывает TLB этого ядра

    xor ebp, ebp

    call ap_main

.ap_hang:
    cli
    hlt
    jmp .ap_hang

; cpu_enable_smep_smap — включить CR4.SMEP/SMAP, если CPU умеет; портит rax/rbx/rcx/rdx/r8.
global cpu_enable_smep_smap
cpu_enable_smep_smap:
    xor eax, eax
    cpuid                       ; eax = max basic leaf
    cmp eax, 7
    jb .done                    ; листа 07H нет - SMEP/SMAP нет
    mov eax, 7
    xor ecx, ecx                ; subleaf 0 (SMEP/SMAP именно в 07H:0)
    cpuid
    mov ecx, eax
    mov r8d, ebx                ; ebx = structural features
    mov rax, cr4
    test r8d, (1 << 7)          ; SMEP
    jz .no_smep
    bts rax, 20
.no_smep:
    test r8d, (1 << 20)         ; SMAP
    jz .no_smap
    bts rax, 21
.no_smap:
    mov cr4, rax
.done:
    ret

; reload_cs_kernel — загрузить CS ядра (0x08) через far return
global reload_cs_kernel
reload_cs_kernel:
    lea rax, [rel .after]
    push qword 0x08          ; kernel code selector
    push rax
    retfq
.after:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov fs, ax
    ; обнуляет IA32_GS_BASE: только до set_gs_base()
    mov gs, ax
    ret

; GDT ядра: 0x08/0x10 kernel, 0x18/0x20 user; далее TSS-дескрипторы (tss.c)
section .data

align 8
global gdt
gdt:
    dq 0x0000000000000000     ; 0x00: Null descriptor
    dq 0x00AF9A000000FFFF     ; 0x08: Kernel Code (L=1, DPL=0)
    dq 0x00AF92000000FFFF     ; 0x10: Kernel Data (L=1, DPL=0)
    dq 0x00AFFA000000FFFF     ; 0x18: User Code (L=1, DPL=3)
    dq 0x00AFF2000000FFFF     ; 0x20: User Data (L=1, DPL=3)
    ; TSS-дескрипторы заполняются в tss.c
%rep MAX_CPUS
    dq 0x0000000000000000     ; TSS lower 8 bytes
    dq 0x0000000000000000     ; TSS upper 8 bytes
%endrep
gdt_end:


global gdt_desc
gdt_desc:
    dw gdt_end - gdt - 1
    dq gdt


section .bss

align 16
stack64_bottom:
    resb 65536           ; резервируем 64 KiB под стек
global stack64_top
stack64_top:

section .note.GNU-stack
; empty
