/* Trampolim de partida dos APs (application processors).
 *
 * smp.c copia o bloco [ap_trampoline_start, ap_trampoline_end) para o
 * endereço físico AP_TRAMPOLINE_BASE e envia STARTUP IPI com o vetor
 * AP_TRAMPOLINE_BASE >> 12. O AP começa em real mode com CS = 0x0800 e IP = 0,
 * passa por protected mode e entra em long mode usando a mesma GDT e as
 * mesmas tabelas de página do kernel (mapa de identidade de boot.s).
 * Como o código roda numa cópia, todo endereço absoluto é calculado como
 * AP_TRAMPOLINE_BASE + (rótulo - ap_trampoline_start).
 *
 * Os campos ap_* no fim do bloco são preenchidos por smp.c antes de cada IPI. */

.set AP_TRAMPOLINE_BASE, 0x8000

.section .rodata
.align 16
.global ap_trampoline_start
ap_trampoline_start:

.code16
    cli
    cld
    xorw %ax, %ax
    movw %ax, %ds
    lgdtl AP_TRAMPOLINE_BASE + (ap_gdt_pointer - ap_trampoline_start)
    movl %cr0, %eax
    orl $1, %eax
    movl %eax, %cr0
    ljmpl $0x08, $(AP_TRAMPOLINE_BASE + (ap_protected32 - ap_trampoline_start))

.code32
ap_protected32:
    movw $0x10, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss

    /* PAE + OSFXSR + OSXMMEXCPT, como em boot.s. */
    movl %cr4, %eax
    orl $0x620, %eax
    movl %eax, %cr4
    movl AP_TRAMPOLINE_BASE + (ap_cr3 - ap_trampoline_start), %eax
    movl %eax, %cr3

    /* EFER do BSP (LME, SCE, NXE...). */
    movl $0xC0000080, %ecx
    movl AP_TRAMPOLINE_BASE + (ap_efer - ap_trampoline_start), %eax
    xorl %edx, %edx
    orl $0x100, %eax
    wrmsr

    movl %cr0, %eax
    andl $~0x04, %eax
    orl $0x80010002, %eax
    movl %eax, %cr0
    ljmp $0x18, $(AP_TRAMPOLINE_BASE + (ap_long64 - ap_trampoline_start))

.code64
ap_long64:
    movw $0x10, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    xorw %ax, %ax
    movw %ax, %fs
    movw %ax, %gs
    movq AP_TRAMPOLINE_BASE + (ap_stack - ap_trampoline_start), %rsp
    movl AP_TRAMPOLINE_BASE + (ap_cpu_index - ap_trampoline_start), %edi
    movq AP_TRAMPOLINE_BASE + (ap_entry - ap_trampoline_start), %rax
    xorl %ebp, %ebp
    callq *%rax
1:
    cli
    hlt
    jmp 1b

.align 8
.global ap_gdt_pointer
ap_gdt_pointer:
    .word 0
    .long 0
.align 8
.global ap_cr3
ap_cr3:
    .long 0
.global ap_efer
ap_efer:
    .long 0
.global ap_cpu_index
ap_cpu_index:
    .long 0
.align 8
.global ap_stack
ap_stack:
    .quad 0
.global ap_entry
ap_entry:
    .quad 0
.global ap_trampoline_end
ap_trampoline_end:
