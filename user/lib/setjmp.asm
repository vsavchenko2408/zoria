; setjmp / longjmp для x86-64: зберегти регістри, які функція мусить берегти, і адресу повернення.
bits 64
section .text
global setjmp
global _setjmp
global longjmp
global _longjmp
setjmp:
_setjmp:
    mov [rdi],      rbx
    mov [rdi + 8],  rbp
    mov [rdi + 16], r12
    mov [rdi + 24], r13
    mov [rdi + 32], r14
    mov [rdi + 40], r15
    lea rdx, [rsp + 8]          ; стек, яким він буде після повернення
    mov [rdi + 48], rdx
    mov rdx, [rsp]              ; адреса повернення
    mov [rdi + 56], rdx
    xor eax, eax
    ret
longjmp:
_longjmp:
    mov eax, esi
    test eax, eax
    jnz .ok
    inc eax                     ; longjmp(env, 0) повертає 1
.ok:
    mov rbx, [rdi]
    mov rbp, [rdi + 8]
    mov r12, [rdi + 16]
    mov r13, [rdi + 24]
    mov r14, [rdi + 32]
    mov r15, [rdi + 40]
    mov rsp, [rdi + 48]
    jmp [rdi + 56]
