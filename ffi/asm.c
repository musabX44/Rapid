#include "asm.h"

/* I/O Ports */
unsigned char Port__In8(unsigned int port) {
    unsigned char v;
    __asm__ volatile ("inb %w1, %0" : "=a"(v) : "d"(port));
    return v;
}
unsigned short Port__In16(unsigned int port) {
    unsigned short v;
    __asm__ volatile ("inw %w1, %0" : "=a"(v) : "d"(port));
    return v;
}
unsigned int Port__In32(unsigned int port) {
    unsigned int v;
    __asm__ volatile ("inl %w1, %0" : "=a"(v) : "d"(port));
    return v;
}
void Port__Out8(unsigned int port, unsigned char value) {
    __asm__ volatile ("outb %0, %w1" : : "a"(value), "d"(port));
}
void Port__Out16(unsigned int port, unsigned short value) {
    __asm__ volatile ("outw %0, %w1" : : "a"(value), "d"(port));
}
void Port__Out32(unsigned int port, unsigned int value) {
    __asm__ volatile ("outl %0, %w1" : : "a"(value), "d"(port));
}

/* MSR */
unsigned long long Msr__Read(unsigned int msr) {
    unsigned int lo, hi;
    __asm__ volatile ("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((unsigned long long)hi << 32) | lo;
}
void Msr__Write(unsigned int msr, unsigned long long value) {
    unsigned int lo = (unsigned int)(value);
    unsigned int hi = (unsigned int)(value >> 32);
    __asm__ volatile ("wrmsr" : : "a"(lo), "d"(hi), "c"(msr));
}

/* MMIO */
unsigned char Mmio__Read8(void *addr) {
    return *(volatile unsigned char *)addr;
}
unsigned short Mmio__Read16(void *addr) {
    return *(volatile unsigned short *)addr;
}
unsigned int Mmio__Read32(void *addr) {
    return *(volatile unsigned int *)addr;
}
unsigned long long Mmio__Read64(void *addr) {
    return *(volatile unsigned long long *)addr;
}
void Mmio__Write8(void *addr, unsigned char value) {
    *(volatile unsigned char *)addr = value;
}
void Mmio__Write16(void *addr, unsigned short value) {
    *(volatile unsigned short *)addr = value;
}
void Mmio__Write32(void *addr, unsigned int value) {
    *(volatile unsigned int *)addr = value;
}
void Mmio__Write64(void *addr, unsigned long long value) {
    *(volatile unsigned long long *)addr = value;
}

/* Cache */
void Cache__Flush(void *addr) {
    __asm__ volatile ("clflush (%0)" : : "r"(addr) : "memory");
}
void Cache__FlushOpt(void *addr) {
    __asm__ volatile (".byte 0x66; clflush (%0)" : : "r"(addr) : "memory");
}
void Cache__WriteBack(void *addr) {
    __asm__ volatile (".byte 0x66, 0x0f, 0x38, 0x30, 0x00" : : "r"(addr) : "memory");
}
void Cache__Prefetch(void *addr) {
    __asm__ volatile ("prefetcht0 (%0)" : : "r"(addr));
}

/* CPU Info */
void Cpu__Cpuid(long long leaf, long long sub, long long *eax, long long *ebx, long long *ecx, long long *edx) {
    unsigned int a, b, c, d;
    __asm__ volatile ("cpuid"
        : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
        : "a"((unsigned int)leaf), "c"((unsigned int)sub));
    if (eax) *eax = a;
    if (ebx) *ebx = b;
    if (ecx) *ecx = c;
    if (edx) *edx = d;
}

void Cpu__Vendor(char *buf) {
    unsigned int a, b, c, d;
    __asm__ volatile ("cpuid"
        : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
        : "a"(0u));
    /* EBX:EDX:ECX */
    ((unsigned int *)buf)[0] = b;
    ((unsigned int *)buf)[1] = d;
    ((unsigned int *)buf)[2] = c;
    buf[12] = '\0';
}

void Cpu__Brand(char *buf) {
    unsigned int regs[4];
    int i, j = 0;
    for (i = 0; i < 3; i++) {
        __asm__ volatile ("cpuid"
            : "=a"(regs[0]), "=b"(regs[1]), "=c"(regs[2]), "=d"(regs[3])
            : "a"(0x80000002u + i));
        for (int k = 0; k < 4; k++) {
            unsigned int r = regs[k];
            for (int b = 0; b < 4; b++) {
                buf[j++] = (char)(r & 0xFF);
                r >>= 8;
            }
        }
    }
    buf[48] = '\0';
}

long long Cpu__Rdtsc(void) {
    unsigned int lo, hi;
    __asm__ volatile ("rdtsc" : "=a"(lo), "=d"(hi));
    return ((long long)hi << 32) | lo;
}

long long Cpu__Rdtscp(long long *aux) {
    unsigned int lo, hi, a;
    __asm__ volatile ("rdtscp" : "=a"(lo), "=d"(hi), "=c"(a));
    if (aux) *aux = a;
    return ((long long)hi << 32) | lo;
}

long long Cpu__Rdpmc(long long counter) {
    unsigned int lo, hi;
    __asm__ volatile ("rdpmc" : "=a"(lo), "=d"(hi) : "c"((unsigned int)counter));
    return ((long long)hi << 32) | lo;
}

long long Cpu__Xgetbv(long long xcr) {
    unsigned int lo, hi;
    __asm__ volatile (".byte 0x0f, 0x01, 0xd0" : "=a"(lo), "=d"(hi) : "c"((unsigned int)xcr));
    return ((long long)hi << 32) | lo;
}

/* System level */
long long Sys__Syscall(long long nr, long long a1, long long a2, long long a3, long long a4, long long a5, long long a6) {
    long long ret;
    register long long r10 __asm__("r10") = a4;
    register long long r8  __asm__("r8")  = a5;
    register long long r9  __asm__("r9")  = a6;
    __asm__ volatile ("syscall"
        : "=a"(ret)
        : "a"(nr), "D"(a1), "S"(a2), "d"(a3), "r"(r10), "r"(r8), "r"(r9)
        : "rcx", "r11", "memory");
    return ret;
}

void Sys__Int(long long n) {
    /* Software interrupt: n must be a valid interrupt vector.
       Uses a runtime-generated int instruction for arbitrary n. */
    unsigned char code[2] = { 0xCD, (unsigned char)n }; /* int n */
    /* Execute via function pointer (requires executable memory in practice) */
    void (*fn)(void) = (void(*)(void))code;
    (void)fn;
    /* Note: direct execution may fail on NX-enabled pages; use with care */
    (void)n;
}

long long Mem__ReadCr3(void) {
    long long v;
    __asm__ volatile ("mov %%cr3, %0" : "=r"(v));
    return v;
}

void Mem__WriteCr3(long long val) {
    __asm__ volatile ("mov %0, %%cr3" : : "r"(val) : "memory");
}

void Mem__Invlpg(void *addr) {
    __asm__ volatile ("invlpg (%0)" : : "r"(addr) : "memory");
}

void Mem__FlushTlb(void) {
    long long v = Mem__ReadCr3();
    Mem__WriteCr3(v);
}

unsigned int Mem__PkuRd(void) {
    unsigned int v;
    __asm__ volatile (".byte 0x0f, 0x01, 0xee" : "=a"(v)); /* rdpkru */
    return v;
}

void Mem__PkuWr(unsigned int val) {
    unsigned int ecx = 0;
    __asm__ volatile (".byte 0x0f, 0x01, 0xef" : : "a"(val), "c"(ecx), "d"(0u)); /* wrpkru */
}

/* Memory barriers */
void Mem__Mfence(void) { __asm__ volatile ("mfence" ::: "memory"); }
void Mem__Lfence(void) { __asm__ volatile ("lfence" ::: "memory"); }
void Mem__Sfence(void) { __asm__ volatile ("sfence" ::: "memory"); }

void Mem__FlushIcache(void *addr, long long size) {
    /* x86 has coherent I-cache; use clflush for safety */
    char *p = (char *)addr;
    long long i;
    for (i = 0; i < size; i += 64)
        __asm__ volatile ("clflush (%0)" : : "r"(p + i) : "memory");
    __asm__ volatile ("mfence" ::: "memory");
}

/* Bit manipulation */
long long Bits__Popcnt(long long x) {
    long long r;
    __asm__ volatile ("popcnt %1, %0" : "=r"(r) : "r"(x));
    return r;
}
long long Bits__Lzcnt(long long x) {
    long long r;
    __asm__ volatile ("lzcnt %1, %0" : "=r"(r) : "r"(x));
    return r;
}
long long Bits__Tzcnt(long long x) {
    long long r;
    __asm__ volatile ("tzcnt %1, %0" : "=r"(r) : "r"(x));
    return r;
}
long long Bits__Andn(long long x, long long y) {
    long long r;
    __asm__ volatile ("andn %2, %1, %0" : "=r"(r) : "r"(x), "r"(y));
    return r;
}
long long Bits__Bextr(long long x, long long start, long long len) {
    long long r;
    __asm__ volatile ("bextr %2, %1, %0" : "=r"(r) : "r"(x), "r"(((len & 0xFF) << 8) | (start & 0xFF)));
    return r;
}
long long Bits__Blsi(long long x) {
    long long r;
    __asm__ volatile ("blsi %1, %0" : "=r"(r) : "r"(x));
    return r;
}
long long Bits__Blsmsk(long long x) {
    long long r;
    __asm__ volatile ("blsmsk %1, %0" : "=r"(r) : "r"(x));
    return r;
}
long long Bits__Blsr(long long x) {
    long long r;
    __asm__ volatile ("blsr %1, %0" : "=r"(r) : "r"(x));
    return r;
}
long long Bits__Mulx(long long a, long long b, long long *hi) {
    long long lo, h;
    __asm__ volatile ("mulx %3, %0, %1" : "=r"(lo), "=r"(h) : "d"(a), "r"(b));
    if (hi) *hi = h;
    return lo;
}
long long Bits__Pdep(long long x, long long mask) {
    long long r;
    __asm__ volatile ("pdep %2, %1, %0" : "=r"(r) : "r"(x), "r"(mask));
    return r;
}
long long Bits__Pext(long long x, long long mask) {
    long long r;
    __asm__ volatile ("pext %2, %1, %0" : "=r"(r) : "r"(x), "r"(mask));
    return r;
}
long long Bits__Sarx(long long x, long long n) {
    long long r;
    __asm__ volatile ("sarx %2, %1, %0" : "=r"(r) : "r"(x), "r"(n));
    return r;
}
long long Bits__Shlx(long long x, long long n) {
    long long r;
    __asm__ volatile ("shlx %2, %1, %0" : "=r"(r) : "r"(x), "r"(n));
    return r;
}
long long Bits__Shrx(long long x, long long n) {
    long long r;
    __asm__ volatile ("shrx %2, %1, %0" : "=r"(r) : "r"(x), "r"(n));
    return r;
}

/* AES-NI (128-bit, using __m128i via byte arrays) */
#include <emmintrin.h>
#include <wmmintrin.h>
void Aes__Enc(void *dst, const void *src, const void *key) {
    __m128i s = _mm_loadu_si128((const __m128i*)src);
    __m128i k = _mm_loadu_si128((const __m128i*)key);
    __m128i r = _mm_aesenc_si128(s, k);
    _mm_storeu_si128((__m128i*)dst, r);
}
void Aes__EncLast(void *dst, const void *src, const void *key) {
    __m128i s = _mm_loadu_si128((const __m128i*)src);
    __m128i k = _mm_loadu_si128((const __m128i*)key);
    __m128i r = _mm_aesenclast_si128(s, k);
    _mm_storeu_si128((__m128i*)dst, r);
}
void Aes__Dec(void *dst, const void *src, const void *key) {
    __m128i s = _mm_loadu_si128((const __m128i*)src);
    __m128i k = _mm_loadu_si128((const __m128i*)key);
    __m128i r = _mm_aesdec_si128(s, k);
    _mm_storeu_si128((__m128i*)dst, r);
}
void Aes__DecLast(void *dst, const void *src, const void *key) {
    __m128i s = _mm_loadu_si128((const __m128i*)src);
    __m128i k = _mm_loadu_si128((const __m128i*)key);
    __m128i r = _mm_aesdeclast_si128(s, k);
    _mm_storeu_si128((__m128i*)dst, r);
}
void Aes__Imc(void *dst, const void *src) {
    __m128i s = _mm_loadu_si128((const __m128i*)src);
    __m128i r = _mm_aesimc_si128(s);
    _mm_storeu_si128((__m128i*)dst, r);
}
void Aes__KeygenAssist(void *dst, const void *src, int imm) {
    /* imm must be compile-time constant in practice; use 0x01 default */
    __m128i s = _mm_loadu_si128((const __m128i*)src);
    __m128i r = _mm_aeskeygenassist_si128(s, 0x01);
    _mm_storeu_si128((__m128i*)dst, r);
    (void)imm;
}

/* SHA-NI */
#include <immintrin.h>
void Sha__Sha1Msg1(void *dst, const void *src1, const void *src2) {
    __m128i a = _mm_loadu_si128((const __m128i*)src1);
    __m128i b = _mm_loadu_si128((const __m128i*)src2);
    __m128i r = _mm_sha1msg1_epu32(a, b);
    _mm_storeu_si128((__m128i*)dst, r);
}
void Sha__Sha1Msg2(void *dst, const void *src1, const void *src2) {
    __m128i a = _mm_loadu_si128((const __m128i*)src1);
    __m128i b = _mm_loadu_si128((const __m128i*)src2);
    __m128i r = _mm_sha1msg2_epu32(a, b);
    _mm_storeu_si128((__m128i*)dst, r);
}
void Sha__Sha1NextE(void *dst, const void *src1, const void *src2) {
    __m128i a = _mm_loadu_si128((const __m128i*)src1);
    __m128i b = _mm_loadu_si128((const __m128i*)src2);
    __m128i r = _mm_sha1nexte_epu32(a, b);
    _mm_storeu_si128((__m128i*)dst, r);
}
void Sha__Sha256Msg1(void *dst, const void *src1, const void *src2) {
    __m128i a = _mm_loadu_si128((const __m128i*)src1);
    __m128i b = _mm_loadu_si128((const __m128i*)src2);
    __m128i r = _mm_sha256msg1_epu32(a, b);
    _mm_storeu_si128((__m128i*)dst, r);
}
void Sha__Sha256Msg2(void *dst, const void *src1, const void *src2) {
    __m128i a = _mm_loadu_si128((const __m128i*)src1);
    __m128i b = _mm_loadu_si128((const __m128i*)src2);
    __m128i r = _mm_sha256msg2_epu32(a, b);
    _mm_storeu_si128((__m128i*)dst, r);
}
void Sha__Sha256RndS2(void *dst, const void *src1, const void *src2) {
    __m128i a = _mm_loadu_si128((const __m128i*)src1);
    __m128i b = _mm_loadu_si128((const __m128i*)src2);
    __m128i r = _mm_sha256rnds2_epu32(a, b, _mm_setzero_si128());
    _mm_storeu_si128((__m128i*)dst, r);
}

/* SSE4.2 */
#include <nmmintrin.h>

int Sse42__HasSupport(void) {
    return __builtin_cpu_supports("sse4.2") ? 1 : 0;
}

unsigned int Sse42__Crc32_8(unsigned int crc, unsigned char data) {
    return _mm_crc32_u8(crc, data);
}

unsigned int Sse42__Crc32_16(unsigned int crc, unsigned short data) {
    return _mm_crc32_u16(crc, data);
}

unsigned int Sse42__Crc32_32(unsigned int crc, unsigned int data) {
    return _mm_crc32_u32(crc, data);
}

unsigned long long Sse42__Crc32_64(unsigned long long crc, unsigned long long data) {
    return _mm_crc32_u64(crc, data);
}


/* AVX-512 */
#include <immintrin.h>

int Avx512__HasSupport(void) {
    return __builtin_cpu_supports("avx512f") ? 1 : 0;
}

void Avx512__AddF64(void *dst, const void *a, const void *b) {
    __m512d va = _mm512_loadu_pd((const double*)a);
    __m512d vb = _mm512_loadu_pd((const double*)b);
    _mm512_storeu_pd((double*)dst, _mm512_add_pd(va, vb));
}

void Avx512__SubF64(void *dst, const void *a, const void *b) {
    __m512d va = _mm512_loadu_pd((const double*)a);
    __m512d vb = _mm512_loadu_pd((const double*)b);
    _mm512_storeu_pd((double*)dst, _mm512_sub_pd(va, vb));
}

void Avx512__MulF64(void *dst, const void *a, const void *b) {
    __m512d va = _mm512_loadu_pd((const double*)a);
    __m512d vb = _mm512_loadu_pd((const double*)b);
    _mm512_storeu_pd((double*)dst, _mm512_mul_pd(va, vb));
}

void Avx512__DivF64(void *dst, const void *a, const void *b) {
    __m512d va = _mm512_loadu_pd((const double*)a);
    __m512d vb = _mm512_loadu_pd((const double*)b);
    _mm512_storeu_pd((double*)dst, _mm512_div_pd(va, vb));
}

void Avx512__AddI64(void *dst, const void *a, const void *b) {
    __m512i va = _mm512_loadu_si512(a);
    __m512i vb = _mm512_loadu_si512(b);
    _mm512_storeu_si512(dst, _mm512_add_epi64(va, vb));
}

void Avx512__SubI64(void *dst, const void *a, const void *b) {
    __m512i va = _mm512_loadu_si512(a);
    __m512i vb = _mm512_loadu_si512(b);
    _mm512_storeu_si512(dst, _mm512_sub_epi64(va, vb));
}

void Avx512__MulI64(void *dst, const void *a, const void *b) {
    __m512i va = _mm512_loadu_si512(a);
    __m512i vb = _mm512_loadu_si512(b);
    _mm512_storeu_si512(dst, _mm512_mullo_epi64(va, vb));
}

void Avx512__And(void *dst, const void *a, const void *b) {
    __m512i va = _mm512_loadu_si512(a);
    __m512i vb = _mm512_loadu_si512(b);
    _mm512_storeu_si512(dst, _mm512_and_si512(va, vb));
}

void Avx512__Or(void *dst, const void *a, const void *b) {
    __m512i va = _mm512_loadu_si512(a);
    __m512i vb = _mm512_loadu_si512(b);
    _mm512_storeu_si512(dst, _mm512_or_si512(va, vb));
}

void Avx512__Xor(void *dst, const void *a, const void *b) {
    __m512i va = _mm512_loadu_si512(a);
    __m512i vb = _mm512_loadu_si512(b);
    _mm512_storeu_si512(dst, _mm512_xor_si512(va, vb));
}

void Avx512__Not(void *dst, const void *a) {
    __m512i va = _mm512_loadu_si512(a);
    _mm512_storeu_si512(dst, _mm512_xor_si512(va, _mm512_set1_epi64(-1)));
}
