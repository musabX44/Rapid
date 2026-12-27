/* rapidc --baremetal-x64 platform katmani (x86_64, QEMU "pc"/q35).
   runtime_baremetal_x64.c bu basligi SYS_* tanimlarindan sonra include eder.

     SYS_READ  fd 0        COM1'den oku (ilk bayt bloklar)
     SYS_WRITE fd 1, 2     COM1'e yaz
     SYS_OPEN / dosya      dosya sistemi yok: -ENOENT; fd>=3 -> -EBADF
     SYS_MMAP              linker heap'inden bump tahsisi
     SYS_EXIT              isa-debug-exit (port 0xf4): cikis kodu v -> QEMU status (v<<1)|1
     nanosleep (35)        PIT 100 Hz kesmeleriyle bekleme (kesmeler kapaliysa mesgul bekleme)
     time (201)            CMOS RTC (Unix saniyesi; yalnizca 2000-2099)
     getpid (39)           1
     digerleri             -ENOSYS

   Giris: stub (boot/stub_x86_64.s) 64-bit long mode'a gecer ve _start'a dallanir.
   Linker sembolleri (src/baremetal_x86_64.ld): __stack_top, __bss_start, __bss_end,
   __heap_start, __heap_end. */

#ifndef RAPIDC_PLATFORM_BAREMETAL_X86_64_H
#define RAPIDC_PLATFORM_BAREMETAL_X86_64_H

#if !defined(__x86_64__)
#error "rapidc --baremetal-x64 requires x86_64"
#endif

#define RF_COM1 0x3F8
#define RF_EXIT_PORT 0xF4

#define RF_SYS_NANOSLEEP 35
#define RF_SYS_TIME 201
#define RF_SYS_GETPID 39
#define RF_ENOENT 2
#define RF_EBADF 9
#define RF_ENOMEM 12
#define RF_ENOSYS 38

extern char __heap_start[];
extern char __heap_end[];
extern char __stack_top[];
extern char __bss_start[];
extern char __bss_end[];

static inline void rf_outb(unsigned short port, unsigned char v) {
    __asm__ volatile("outb %0, %1" : : "a"(v), "Nd"(port));
}

static inline unsigned char rf_inb(unsigned short port) {
    unsigned char v;
    __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

/* ---- UART (16550, COM1) ------------------------------------------------- */

static void rf_uart_putc(unsigned char c) {
    while (!(rf_inb(RF_COM1 + 5) & 0x20)) {
    }
    rf_outb(RF_COM1, c);
}

static int rf_uart_rx_ready(void) {
    return rf_inb(RF_COM1 + 5) & 0x01;
}

static unsigned char rf_uart_getc(void) {
    while (!rf_uart_rx_ready()) {
    }
    return rf_inb(RF_COM1);
}

static void rf_platform_init(void) {
    rf_outb(RF_COM1 + 1, 0x00);   /* kesmeler kapali */
    rf_outb(RF_COM1 + 3, 0x80);   /* DLAB */
    rf_outb(RF_COM1 + 0, 0x01);   /* bolen 1 (115200) */
    rf_outb(RF_COM1 + 1, 0x00);
    rf_outb(RF_COM1 + 3, 0x03);   /* 8N1 */
    /* FCR yazilmaz: 0xC7 RX FIFO'yu temizler ve bekleyen ilk girdiyi atar. */
    rf_outb(RF_COM1 + 4, 0x0B);   /* DTR RTS OUT2 */
}

/* ---- heap: linker'in __heap_start..__heap_end araligini bump eder ------- */

static char *rf_heap_cur;
static char *rf_heap_end;

static long rf_mmap(unsigned long n) {
    if (!rf_heap_cur) {
        rf_heap_cur = __heap_start;
        rf_heap_end = __heap_end;
    }
    unsigned long len = (n + 4095UL) & ~4095UL;
    if ((unsigned long)(rf_heap_end - rf_heap_cur) < len) return -RF_ENOMEM;
    char *p = rf_heap_cur;
    rf_heap_cur += len;
    return (long)p;
}

/* Kesme altyapisi (irq_baremetal_x64.c). rf_irq_on=1 ise zamanlayici tiklari beklenir. */
extern volatile unsigned long rf_irq_ticks;
extern int rf_irq_on;
unsigned long rf_irq_wait_ticks(unsigned long n);

/* nanosleep: zamanlayici aciksa 10 ms'lik tiklarla hlt ile bekler; degilse kaba dongu. */
static long rf_nanosleep(const long *ts) {
    if (rf_irq_on) {
        unsigned long units = (unsigned long)ts[0] * 100UL + (unsigned long)ts[1] / 10000000UL;
        if ((unsigned long)ts[1] % 10000000UL) units++;
        rf_irq_wait_ticks(units);
        return 0;
    }
    unsigned long loops = (unsigned long)ts[0] * 1000000UL + (unsigned long)ts[1] / 1000UL;
    for (volatile unsigned long i = 0; i < loops * 100UL; i++) {
    }
    return 0;
}

/* ---- cikis: isa-debug-exit --------------------------------------------- */

__attribute__((noreturn)) static void rf_poweroff(long code) {
    rf_outb(RF_EXIT_PORT, (unsigned char)code);
    for (;;) __asm__ volatile("hlt");
}

/* ---- saat: CMOS RTC (portlar 0x70/0x71) -> Unix zamani ------------------ */

static unsigned char rf_cmos_read(unsigned char reg) {
    rf_outb(0x70, reg);
    return rf_inb(0x71);
}

static unsigned long rf_days_from_civil(long y, unsigned m, unsigned d) {
    y -= m <= 2;
    long era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (unsigned long)(era * 146097 + (long)doe - 719468);
}

static long rf_rtc_now(void) {
    /* guncelleme sirasinda okuma yapma */
    while (rf_cmos_read(0x0A) & 0x80) {
    }
    unsigned char sec = rf_cmos_read(0x00), min = rf_cmos_read(0x02);
    unsigned char hr = rf_cmos_read(0x04), day = rf_cmos_read(0x07);
    unsigned char mon = rf_cmos_read(0x08), yr = rf_cmos_read(0x09);
    unsigned char regb = rf_cmos_read(0x0B);
    if (!(regb & 0x04)) {   /* BCD */
        sec = (sec & 0x0F) + (sec >> 4) * 10;
        min = (min & 0x0F) + (min >> 4) * 10;
        hr = (hr & 0x0F) + ((hr & 0x70) >> 4) * 10 + (hr & 0x80);
        day = (day & 0x0F) + (day >> 4) * 10;
        mon = (mon & 0x0F) + (mon >> 4) * 10;
        yr = (yr & 0x0F) + (yr >> 4) * 10;
    }
    long year = 2000 + yr;   /* yalnizca 2000-2099 */
    unsigned long days = rf_days_from_civil(year, mon, day);
    return (long)(days * 86400UL + hr * 3600UL + min * 60UL + sec);
}

/* ---- sistem cagrisi emulasyonu ----------------------------------------- */

static long sys3(long n, long a, long b, long c) {
    switch (n) {
    case SYS_READ: {
        if (a != 0) return -RF_EBADF;
        if (c <= 0) return 0;
        unsigned char *p = (unsigned char *)b;
        long i = 0;
        p[i++] = rf_uart_getc();
        while (i < c && rf_uart_rx_ready()) p[i++] = rf_uart_getc();
        return i;
    }
    case SYS_WRITE: {
        if (a != 1 && a != 2) return -RF_EBADF;
        const char *s = (const char *)b;
        for (long i = 0; i < c; i++) rf_uart_putc((unsigned char)s[i]);
        return c;
    }
    case SYS_OPEN:
        return -RF_ENOENT;
    case SYS_CLOSE:
        return 0;
    case SYS_EXIT:
        rf_poweroff(a);
    case RF_SYS_NANOSLEEP:
        return rf_nanosleep((const long *)a);
    case RF_SYS_TIME:
        return rf_rtc_now();
    default:
        return -RF_ENOSYS;
    }
}

static long sys6(long n, long a1, long a2, long a3, long a4, long a5, long a6) {
    (void)a1; (void)a3; (void)a4; (void)a5; (void)a6;
    if (n == SYS_MMAP) return rf_mmap((unsigned long)a2);
    if (n == RF_SYS_GETPID) return 1;
    return -RF_ENOSYS;
}

#endif /* RAPIDC_PLATFORM_BAREMETAL_X86_64_H */
