; Перехід з ядра (кільце 0) у програму (кільце 3).
bits 64
section .text
global enter_user

; void enter_user(uint64_t rip, uint64_t rsp, uint64_t argc, uint64_t argv)
; iretq бере зі стеку SS, RSP, RFLAGS, CS, RIP — підкладаємо значення для кільця 3.
enter_user:
    push qword 0x1B        ; SS: дані користувача | RPL 3
    push rsi               ; RSP програми
    push qword 0x202       ; RFLAGS: IF=1 (переривання ввімкнені)
    push qword 0x23        ; CS: код користувача | RPL 3
    push rdi               ; RIP: точка входу програми
    mov rdi, rdx           ; argc -> перший аргумент _start
    mov rsi, rcx           ; argv -> другий
    xor eax, eax           ; не залишати програмі значення регістрів ядра
    xor ebx, ebx
    xor ecx, ecx
    xor edx, edx
    xor ebp, ebp
    xor r8d, r8d
    xor r9d, r9d
    xor r10d, r10d
    xor r11d, r11d
    xor r12d, r12d
    xor r13d, r13d
    xor r14d, r14d
    xor r15d, r15d
    iretq
