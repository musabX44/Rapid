/* rapidc --baremetal-x64: kesme altyapisi (x86_64).
   runtime_baremetal_x64.c bu dosyayi en sonda include eder.

   Parcalar:
     - 256 girisli IDT (64-bit interrupt gate, CS = 0x08 stub GDT'si)
     - her vektor icin asm giris noktasi (rf_isr0..rf_isr255), ortak kayit kaydetme
     - 8259 PIC: IRQ0..15 -> vektor 32..47, yalnizca IRQ0 (zamanlayici) acik
     - 8253 PIT kanal 0: 100 Hz (her tik 10 ms)
     - istisnalar (0..31): COM1'e tani yazip makineyi durdurur (triple fault yerine)

   Not: isleyiciler yalnizca tamsayi kodu kullanir; SSE/xmm'e dokunmaz. */

/* Kesme cercevesi: asm'in ittigi sira ile (dusuk adres -> yuksek adres). */
struct rf_frame {
    unsigned long r15, r14, r13, r12, r11, r10, r9, r8;
    unsigned long rbp, rdi, rsi, rdx, rcx, rbx, rax;
    unsigned long vec, err;
    unsigned long rip, cs, rflags;
};

struct rf_gate {
    unsigned short off_lo;
    unsigned short sel;
    unsigned char ist;
    unsigned char type_attr;
    unsigned short off_mid;
    unsigned int off_hi;
    unsigned int zero;
} __attribute__((packed));

#define RF_IDT_N 256
#define RF_PIT_HZ 100
#define RF_PIT_DIV (1193182 / RF_PIT_HZ)

static struct rf_gate rf_idt[RF_IDT_N] __attribute__((aligned(16)));
extern unsigned long rf_isr_table[RF_IDT_N];   /* asm'da tanimli */

volatile unsigned long rf_irq_ticks = 0;
int rf_irq_on = 0;

/* ---- tani yazma (kesme icinden guvenli: yalnizca COM1) ------------------ */

static void rf_irq_putc(char c) {
    while (!(rf_inb(RF_COM1 + 5) & 0x20)) {
    }
    rf_outb(RF_COM1, (unsigned char)c);
}

static void rf_irq_puts(const char *s) {
    while (*s) rf_irq_putc(*s++);
}

static void rf_irq_puthex(unsigned long v) {
    static const char hx[] = "0123456789abcdef";
    rf_irq_puts("0x");
    for (int i = 60; i >= 0; i -= 4) rf_irq_putc(hx[(v >> i) & 0xF]);
}

/* ---- C isleyicisi: asm'den cagrilir ------------------------------------- */

void rf_isr_dispatch(struct rf_frame *f) {
    unsigned long v = f->vec;

    if (v == 32) {                       /* IRQ0: PIT zamanlayici */
        rf_irq_ticks++;
        rf_outb(0x20, 0x20);             /* EOI (master) */
        return;
    }
    if (v >= 32 && v < 48) {             /* diger IRQ'lar: EOI ve gec */
        if (v >= 40) rf_outb(0xA0, 0x20);
        rf_outb(0x20, 0x20);
        return;
    }

    rf_irq_puts("\nEXCEPTION vec=");
    rf_irq_puthex(v);
    rf_irq_puts(" err=");
    rf_irq_puthex(f->err);
    rf_irq_puts(" rip=");
    rf_irq_puthex(f->rip);
    if (v == 14) {
        unsigned long cr2;
        __asm__ volatile("movq %%cr2, %0" : "=r"(cr2));
        rf_irq_puts(" cr2=");
        rf_irq_puthex(cr2);
    }
    rf_irq_puts("\n");
    rf_poweroff(0x20);
}

/* ---- IDT ----------------------------------------------------------------- */

static void rf_idt_set(int v, unsigned long handler) {
    rf_idt[v].off_lo = (unsigned short)(handler & 0xFFFF);
    rf_idt[v].sel = 0x08;
    rf_idt[v].ist = 0;
    rf_idt[v].type_attr = 0x8E;          /* present, DPL 0, interrupt gate */
    rf_idt[v].off_mid = (unsigned short)((handler >> 16) & 0xFFFF);
    rf_idt[v].off_hi = (unsigned int)(handler >> 32);
    rf_idt[v].zero = 0;
}

/* ---- 8259 PIC ------------------------------------------------------------ */

static void rf_pic_init(void) {
    rf_outb(0x20, 0x11); rf_outb(0x80, 0);     /* ICW1: init, ICW4 gerekli */
    rf_outb(0xA0, 0x11); rf_outb(0x80, 0);
    rf_outb(0x21, 0x20); rf_outb(0x80, 0);     /* ICW2: master 32..39 */
    rf_outb(0xA1, 0x28); rf_outb(0x80, 0);     /* ICW2: slave 40..47 */
    rf_outb(0x21, 0x04); rf_outb(0x80, 0);     /* ICW3: slave master IRQ2'de */
    rf_outb(0xA1, 0x02); rf_outb(0x80, 0);
    rf_outb(0x21, 0x01); rf_outb(0x80, 0);     /* ICW4: 8086 modu */
    rf_outb(0xA1, 0x01); rf_outb(0x80, 0);
    rf_outb(0x21, 0xFE);                       /* maske: yalnizca IRQ0 acik */
    rf_outb(0xA1, 0xFF);
}

/* ---- 8253 PIT kanal 0 ---------------------------------------------------- */

static void rf_pit_init(void) {
    rf_outb(0x43, 0x36);                       /* kanal 0, lo/hi, mod 3 (kare dalga) */
    rf_outb(0x40, (unsigned char)(RF_PIT_DIV & 0xFF));
    rf_outb(0x40, (unsigned char)((RF_PIT_DIV >> 8) & 0xFF));
}

/* ---- giris noktasi (_start'tan, BSS sifirlandiktan sonra) ---------------- */

void rf_irq_init(void) {
    struct {
        unsigned short limit;
        unsigned long base;
    } __attribute__((packed)) idtr;

    for (int i = 0; i < RF_IDT_N; i++) rf_idt_set(i, rf_isr_table[i]);
    idtr.limit = (unsigned short)(sizeof(rf_idt) - 1);
    idtr.base = (unsigned long)rf_idt;
    __asm__ volatile("lidt %0" : : "m"(idtr));

    rf_pic_init();
    rf_pit_init();
    rf_irq_on = 1;
    __asm__ volatile("sti");
}

/* ---- Rapid tarafindan cagrilan yardimcilar ------------------------------ */

unsigned long rf_irq_get_ticks(void) {
    return rf_irq_ticks;
}

/* n tik (10 ms'lik birim) bekler; hlt ile islemciyi uyutur. Son tik sayisini doner. */
unsigned long rf_irq_wait_ticks(unsigned long n) {
    unsigned long target = rf_irq_ticks + n;
    while (rf_irq_ticks < target) {
        __asm__ volatile("hlt");
    }
    return rf_irq_ticks;
}

/* ---- asm: giris noktalari, ortak kayit kaydi, vektor tablosu ------------- */

__asm__(
    ".pushsection .text.irq,\"ax\",@progbits\n"
    ".altmacro\n"
    /* Hata kodu iten vektorler: 8 10 11 12 13 14 17 30. Digerlerine sahte 0 itilir. */
    ".macro RF_ISR num\n"
    "  .globl rf_isr\\num\n"
    "rf_isr\\num:\n"
    "  .if (\\num==8)||(\\num==10)||(\\num==11)||(\\num==12)||(\\num==13)||(\\num==14)||(\\num==17)||(\\num==30)\n"
    "  .else\n"
    "    pushq $0\n"
    "  .endif\n"
    "  pushq $\\num\n"
    "  jmp rf_isr_common\n"
    ".endm\n"
    ".set i, 0\n"
    ".rept 256\n"
    "  RF_ISR %i\n"
    "  .set i, i+1\n"
    ".endr\n"
    ".globl rf_isr_common\n"
    "rf_isr_common:\n"
    "  pushq %rax\n  pushq %rbx\n  pushq %rcx\n  pushq %rdx\n"
    "  pushq %rsi\n  pushq %rdi\n  pushq %rbp\n"
    "  pushq %r8\n  pushq %r9\n  pushq %r10\n  pushq %r11\n"
    "  pushq %r12\n  pushq %r13\n  pushq %r14\n  pushq %r15\n"
    "  movq %rsp, %rdi\n"
    "  movq %rsp, %rbx\n"          /* rbx C cagrisinda korunur */
    "  andq $-16, %rsp\n"
    "  cld\n"
    "  call rf_isr_dispatch\n"
    "  movq %rbx, %rsp\n"
    "  popq %r15\n  popq %r14\n  popq %r13\n  popq %r12\n"
    "  popq %r11\n  popq %r10\n  popq %r9\n  popq %r8\n"
    "  popq %rbp\n  popq %rdi\n  popq %rsi\n  popq %rdx\n"
    "  popq %rcx\n  popq %rbx\n  popq %rax\n"
    "  addq $16, %rsp\n"           /* vektor + hata kodu */
    "  iretq\n"
    ".popsection\n"
    ".pushsection .data,\"aw\",@progbits\n"
    ".globl rf_isr_table\n"
    ".balign 8\n"
    "rf_isr_table:\n"
    ".macro RF_TAB num\n"
    "  .quad rf_isr\\num\n"
    ".endm\n"
    ".set j, 0\n"
    ".rept 256\n"
    "  RF_TAB %j\n"
    "  .set j, j+1\n"
    ".endr\n"
    ".popsection\n");
