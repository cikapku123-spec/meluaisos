/* Interrupt stubs for Meluis OS 17 */
.section .text
.code64

.global isr_irq0
.global isr_irq1
.global isr_irq12
.global isr_default

.extern irq0_handler_c
.extern irq1_handler_c
.extern irq12_handler_c
.extern default_handler_c

.macro PUSH_ALL
    push %rax
    push %rbx
    push %rcx
    push %rdx
    push %rsi
    push %rdi
    push %rbp
    push %r8
    push %r9
    push %r10
    push %r11
    push %r12
    push %r13
    push %r14
    push %r15
.endm

.macro POP_ALL
    pop %r15
    pop %r14
    pop %r13
    pop %r12
    pop %r11
    pop %r10
    pop %r9
    pop %r8
    pop %rbp
    pop %rdi
    pop %rsi
    pop %rdx
    pop %rcx
    pop %rbx
    pop %rax
.endm

isr_irq0:
    PUSH_ALL
    cld
    call irq0_handler_c
    POP_ALL
    iretq

isr_irq1:
    PUSH_ALL
    cld
    call irq1_handler_c
    POP_ALL
    iretq

isr_irq12:
    PUSH_ALL
    cld
    call irq12_handler_c
    POP_ALL
    iretq

isr_default:
    PUSH_ALL
    cld
    call default_handler_c
    POP_ALL
    iretq
