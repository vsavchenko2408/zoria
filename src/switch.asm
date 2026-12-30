; Перемикання контексту між потоками.
bits 64
section .text

global switch_context
global thread_trampoline
extern thread_exit_current
extern thread_started

; void switch_context(uint64_t* save_rsp, uint64_t new_rsp)
; Зберігаємо регістри, які за домовленістю (System V ABI) мусить берегти
; викликана функція, запам'ятовуємо свій стек і переходимо на стек іншого потоку.
; Решту регістрів компілятор уже зберіг сам до виклику.
switch_context:
    pushfq
    push rbx
    push rbp
    push r12
    push r13
    push r14
    push r15
    mov [rdi], rsp        ; запам'ятати, де зупинився старий потік
    mov rsp, rsi          ; перейти на стек нового
    pop r15
    pop r14
    pop r13
    pop r12
    pop rbp
    pop rbx
    popfq
    ret                   ; "повернутися" туди, де новий потік колись зупинився

; Перший запуск нового потоку: сюди "повертається" switch_context.
; r12 = функція потоку, r13 = її аргумент (так підготував Scheduler).
thread_trampoline:
    call thread_started       ; великий замок: новий потік його не тримає
    sti
    mov rdi, r13
    call r12
    call thread_exit_current  ; функція потоку завершилась
.hang:
    hlt
    jmp .hang
