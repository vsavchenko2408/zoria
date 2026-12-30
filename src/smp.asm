; Вхід другого ядра після трампліна: 64 біти, сторінки трампліна, стеку ще немає.
bits 64
section .text
global ap_entry64
extern g_ap_stack, g_ap_cr0, g_ap_cr3, g_ap_cr4
extern ap_main

ap_entry64:
    mov rax, [rel g_ap_cr4]
    mov cr4, rax
    mov rax, [rel g_ap_cr3]
    mov cr3, rax                 ; таблиці ядра
    mov rax, [rel g_ap_cr0]
    mov cr0, rax                 ; той самий CR0, що в головного (кеш увімкнено)
    mov rsp, [rel g_ap_stack]
    xor rbp, rbp
    call ap_main
.hang:
    cli
    hlt
    jmp .hang
