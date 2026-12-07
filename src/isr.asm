; Заглушки обробників переривань. Процесор при перериванні сам кладе на стек
; SS, RSP, RFLAGS, CS, RIP (і для деяких винятків — код помилки). Ми докладаємо
; номер вектора та всі регістри, а потім викликаємо C++-функцію interrupt_dispatch.
bits 64
section .text

extern interrupt_dispatch

%macro ISR_NOERR 1
isr%1:
    push qword 0          ; фіктивний код помилки, щоб стек завжди мав однаковий вигляд
    push qword %1
    jmp isr_common
%endmacro

%macro ISR_ERR 1
isr%1:
    push qword %1         ; код помилки процесор уже поклав сам
    jmp isr_common
%endmacro

; Винятки з кодом помилки: 8, 10-14, 17, 21, 29, 30.
%assign i 0
%rep 48
  %if i == 8 || (i >= 10 && i <= 14) || i == 17 || i == 21 || i == 29 || i == 30
    ISR_ERR i
  %else
    ISR_NOERR i
  %endif
  %assign i i+1
%endrep

; int 0x80 — системний виклик (вектор 128).
global isr_syscall
isr_syscall:
    push qword 0
    push qword 0x80
    jmp isr_common

isr_common:
    push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15

    mov rdi, rsp          ; перший аргумент — вказівник на InterruptFrame
    cld
    call interrupt_dispatch

    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rbp
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rbx
    pop rax
    add rsp, 16           ; прибрати номер вектора і код помилки
    iretq

section .rodata
global isr_stub_table
isr_stub_table:
%assign i 0
%rep 48
    dq isr %+ i
  %assign i i+1
%endrep
