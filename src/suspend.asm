; Сон (ACPI S3). Перед сном зберігаємо регістри (як setjmp). Після пробудження BIOS передає
; керування на "вектор пробудження" — у реальному режимі, адреса нижче 1 МБ. Туди ми заздалегідь
; копіюємо трамплін: реальний режим -> захищений -> довгий (64-біт) -> назад у ядро.
bits 64
section .text

global suspend_save
global suspend_resume64
global tramp_start, tramp_end
global tramp_gdt, tramp_gdtr, tramp_jmp32, tramp_base, tramp_jmp64, tramp_cr3, tramp_efer, tramp_target

extern g_suspend_ctx            ; struct: rbx rbp r12 r13 r14 r15 rsp rip cr0 cr3 cr4 gdtr(10)

; int suspend_save(void) — 0 одразу, 1 — коли повернулись зі сну
suspend_save:
    lea rax, [rel g_suspend_ctx]
    mov [rax],      rbx
    mov [rax + 8],  rbp
    mov [rax + 16], r12
    mov [rax + 24], r13
    mov [rax + 32], r14
    mov [rax + 40], r15
    lea rdx, [rsp + 8]
    mov [rax + 48], rdx
    mov rdx, [rsp]
    mov [rax + 56], rdx
    mov rdx, cr0
    mov [rax + 64], rdx
    mov rdx, cr3
    mov [rax + 72], rdx
    mov rdx, cr4
    mov [rax + 80], rdx
    sgdt [rax + 88]
    xor eax, eax
    ret

; Сюди стрибає трамплін (вже 64-біт, сторінки трампліна). Стеку ще немає.
suspend_resume64:
    lea rbx, [rel g_suspend_ctx]
    mov rax, [rbx + 80]
    mov cr4, rax
    mov rax, [rbx + 72]
    mov cr3, rax                 ; таблиці ядра
    mov rax, [rbx + 64]
    mov cr0, rax
    lgdt [rbx + 88]
    mov rsp, [rbx + 48]
    push qword 0x08              ; CS ядра
    lea rax, [rel .cs_ok]
    push rax
    retfq
.cs_ok:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov fs, ax
    mov gs, ax
    mov rbp, [rbx + 8]
    mov r12, [rbx + 16]
    mov r13, [rbx + 24]
    mov r14, [rbx + 32]
    mov r15, [rbx + 40]
    mov rdx, [rbx + 56]
    mov rbx, [rbx]
    mov eax, 1
    jmp rdx

; ---------------- трамплін (копіюється на сторінку нижче 1 МБ; поля заповнює ядро) ----------------
section .rodata
align 16
tramp_start:
bits 16
    cli
    cld
    mov ax, cs
    mov ds, ax
    o32 lgdt [tramp_gdtr - tramp_start]
    mov eax, cr0
    or eax, 1
    mov cr0, eax
    db 0x66, 0xEA                ; jmp dword 0x08:prot32 (зсув вписує ядро)
tramp_jmp32:
    dd 0
    dw 0x08

bits 32
tramp_prot32:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov ss, ax
    db 0xBB                      ; mov ebx, база трампліна
tramp_base:
    dd 0
    mov eax, cr4
    or eax, 1 << 5               ; PAE
    mov cr4, eax
    mov eax, [ebx + (tramp_cr3 - tramp_start)]
    mov cr3, eax
    mov ecx, 0xC0000080          ; EFER: LME (+ NXE, як було)
    mov eax, [ebx + (tramp_efer - tramp_start)]
    mov edx, [ebx + (tramp_efer - tramp_start) + 4]
    wrmsr
    mov eax, cr0
    or eax, 0x80000001           ; сторінки + захищений режим
    mov cr0, eax
    db 0xEA                      ; jmp 0x18:long64
tramp_jmp64:
    dd 0
    dw 0x18

bits 64
tramp_long64:
    mov ebx, ebx
    mov rax, [rbx + (tramp_target - tramp_start)]
    jmp rax

align 8
tramp_gdt:
    dq 0
    dq 0x00CF9A000000FFFF        ; 0x08: код 32-біт
    dq 0x00CF92000000FFFF        ; 0x10: дані
    dq 0x00AF9A000000FFFF        ; 0x18: код 64-біт
tramp_gdtr:
    dw 31
    dd 0                         ; лінійна адреса tramp_gdt (вписує ядро)
    dw 0
align 8
tramp_cr3:    dq 0
tramp_efer:   dq 0
tramp_target: dq 0
tramp_end:
