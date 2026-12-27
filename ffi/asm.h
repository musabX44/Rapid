/* hw.h — Hardware access primitives for Rapid (inline ASM wrappers).
   Compile: gcc -c ffi/hw.c -o ffi/hw.o
   Link:    rapidc prog.rapid -o prog -obj ffi/hw.o
*/
#ifndef ASM_H
#define ASM_H

/* I/O Ports */
unsigned char  Port__In8 (unsigned int port);
unsigned short Port__In16(unsigned int port);
unsigned int   Port__In32 (unsigned int port);
void Port__Out8 (unsigned int port, unsigned char  value);
void Port__Out16(unsigned int port, unsigned short value);
void Port__Out32(unsigned int port, unsigned int   value);

/* MSR */
unsigned long long Msr__Read (unsigned int msr);
void               Msr__Write(unsigned int msr, unsigned long long value);

/* MMIO (volatile) */
unsigned char  Mmio__Read8 (void *addr);
unsigned short Mmio__Read16(void *addr);
unsigned int   Mmio__Read32 (void *addr);
unsigned long long Mmio__Read64 (void *addr);
void Mmio__Write8 (void *addr, unsigned char  value);
void Mmio__Write16(void *addr, unsigned short value);
void Mmio__Write32(void *addr, unsigned int   value);
void Mmio__Write64(void *addr, unsigned long long value);

/* Cache */
void Cache__Flush    (void *addr);   /* CLFLUSH     */
void Cache__FlushOpt (void *addr);   /* CLFLUSHOPT  */
void Cache__WriteBack(void *addr);   /* CLWB        */
void Cache__Prefetch (void *addr);   /* PREFETCHT0  */


/* SSE4.2 */
int Sse42__HasSupport(void);
unsigned int Sse42__Crc32_8 (unsigned int crc, unsigned char data);
unsigned int Sse42__Crc32_16(unsigned int crc, unsigned short data);
unsigned int Sse42__Crc32_32(unsigned int crc, unsigned int data);
unsigned long long Sse42__Crc32_64(unsigned long long crc, unsigned long long data);

/* AVX-512 */
int Avx512__HasSupport(void);
void Avx512__AddF64(void *dst, const void *a, const void *b);
void Avx512__SubF64(void *dst, const void *a, const void *b);
void Avx512__MulF64(void *dst, const void *a, const void *b);
void Avx512__DivF64(void *dst, const void *a, const void *b);
void Avx512__AddI64(void *dst, const void *a, const void *b);
void Avx512__SubI64(void *dst, const void *a, const void *b);
void Avx512__MulI64(void *dst, const void *a, const void *b);
void Avx512__And(void *dst, const void *a, const void *b);
void Avx512__Or(void *dst, const void *a, const void *b);
void Avx512__Xor(void *dst, const void *a, const void *b);
void Avx512__Not(void *dst, const void *a);
#endif

/* CPU Info */
void Cpu__Cpuid(long long leaf, long long sub, long long *eax, long long *ebx, long long *ecx, long long *edx);
void Cpu__Vendor(char *buf);   /* writes 13 bytes (12 + null) */
void Cpu__Brand(char *buf);    /* writes 49 bytes (48 + null) */
long long Cpu__Rdtsc(void);
long long Cpu__Rdtscp(long long *aux);
long long Cpu__Rdpmc(long long counter);
long long Cpu__Xgetbv(long long xcr);

/* System level */
long long Sys__Syscall(long long nr, long long a1, long long a2, long long a3, long long a4, long long a5, long long a6);
void Sys__Int(long long n);
long long Mem__ReadCr3(void);
void Mem__WriteCr3(long long val);
void Mem__Invlpg(void *addr);
void Mem__FlushTlb(void);
unsigned int Mem__PkuRd(void);
void Mem__PkuWr(unsigned int val);

/* Memory barriers */
void Mem__Mfence(void);
void Mem__Lfence(void);
void Mem__Sfence(void);
void Mem__FlushIcache(void *addr, long long size);

/* Bit manipulation (BMI1/BMI2/POPCNT/LZCNT/TZCNT) */
long long Bits__Popcnt(long long x);
long long Bits__Lzcnt(long long x);
long long Bits__Tzcnt(long long x);
long long Bits__Andn(long long x, long long y);
long long Bits__Bextr(long long x, long long start, long long len);
long long Bits__Blsi(long long x);
long long Bits__Blsmsk(long long x);
long long Bits__Blsr(long long x);
long long Bits__Mulx(long long a, long long b, long long *hi);
long long Bits__Pdep(long long x, long long mask);
long long Bits__Pext(long long x, long long mask);
long long Bits__Sarx(long long x, long long n);
long long Bits__Shlx(long long x, long long n);
long long Bits__Shrx(long long x, long long n);

/* AES-NI */
void Aes__Enc(void *dst, const void *src, const void *key);
void Aes__EncLast(void *dst, const void *src, const void *key);
void Aes__Dec(void *dst, const void *src, const void *key);
void Aes__DecLast(void *dst, const void *src, const void *key);
void Aes__Imc(void *dst, const void *src);
void Aes__KeygenAssist(void *dst, const void *src, int imm);

/* SHA-NI */
void Sha__Sha1Msg1(void *dst, const void *src1, const void *src2);
void Sha__Sha1Msg2(void *dst, const void *src1, const void *src2);
void Sha__Sha1NextE(void *dst, const void *src1, const void *src2);
void Sha__Sha256Msg1(void *dst, const void *src1, const void *src2);
void Sha__Sha256Msg2(void *dst, const void *src1, const void *src2);
void Sha__Sha256RndS2(void *dst, const void *src1, const void *src2);
