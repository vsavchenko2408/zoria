; Точка входу кожної програми. Ядро кладе argc у rdi, argv у rsi.
bits 64
section .text.start progbits alloc exec nowrite align=16
global _start
extern main
extern exit
_start:
    call main          ; int main(int argc, char** argv)
    mov edi, eax
    call exit          ; exit(результат main)
.hang:
    jmp .hang
