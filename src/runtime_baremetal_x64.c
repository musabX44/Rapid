/* rapidc --baremetal-x64 runtime birimi (x86_64): runtime_freestanding.c'nin
   platform katmani (x64) + libc/libm alt kumesi. */
#define RAPIDC_BAREMETAL 1
#define RAPIDC_BAREMETAL_X64 1
#include "runtime_freestanding.c"
#include "libc_baremetal.c"

/* _start: stub'in dallandigi giris. BSS'i sifirlar, yigini kurar, main'i calistirir. */
__asm__(
    ".pushsection .text.start,\"ax\",@progbits\n"
    ".global _start\n"
    ".type _start,@function\n"
    "_start:\n"
    "    cli\n"
    "    movq $__stack_top, %rsp\n"
    /* SSE: CR0.EM=0, CR0.MP=1; CR4.OSFXSR, CR4.OSXMMEXCPT (double islemleri icin) */
    "    movq %cr0, %rax\n"
    "    andq $~4, %rax\n"
    "    orq $2, %rax\n"
    "    movq %rax, %cr0\n"
    "    movq %cr4, %rax\n"
    "    orq $0x600, %rax\n"
    "    movq %rax, %cr4\n"
    "    xorq %rbp, %rbp\n"
    "    movq $__bss_start, %rdi\n"
    "    movq $__bss_end, %rcx\n"
    "    subq %rdi, %rcx\n"
    "    addq $7, %rcx\n"
    "    shrq $3, %rcx\n"
    "    xorl %eax, %eax\n"
    "    rep stosq\n"
    "    call rf_irq_init\n"
    "    call rapidc_fs_entry\n"
    "1:  hlt\n"
    "    jmp 1b\n"
    ".popsection\n");

/* kesme altyapisi: IDT, PIC, PIT (en sonda: tum yardimcilar tanimli olsun) */
#include "irq_baremetal_x64.c"
