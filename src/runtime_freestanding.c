/* rapidc --freestanding runtime (x86_64 Linux).

   Provides the same rapidc_* symbols as runtime.c, but WITHOUT libc: every
   system interaction is a raw syscall, the heap is an mmap-backed allocator,
   and _start replaces crt0. Compiled with -ffreestanding -fno-builtin
   -fno-tree-loop-distribute-patterns so GCC does not silently turn loops into
   libc calls. The only external symbol the program needs is main (emitted by
   rapidc's codegen as $main).

   Known differences from the hosted runtime (documented in FREESTANDING.md):
   - Non-integer float exponents (a ** 0.5) abort with a runtime error.
   - Floating-point output is a 15/6-significant-digit formatter, not glibc
     printf; the last digit can differ for extreme values.
   - toString(double) does not do the round-trip check (always 15 digits).
   - free() does not coalesce blocks; memory is reused only by exact-or-larger
     fit. Suitable for short-lived programs, not for long allocation-heavy ones. */

#if !defined(RAPIDC_BAREMETAL) && (!defined(__x86_64__) || !defined(__linux__))
#error "rapidc --freestanding currently supports only x86_64 Linux (use --baremetal for AArch64 qemu virt)"
#endif

typedef unsigned long size_t;

#define RAPIDC_LIST_HEADER_BYTES 16
#define SYS_READ 0
#define SYS_WRITE 1
#define SYS_OPEN 2
#define SYS_CLOSE 3
#define SYS_MMAP 9
#define SYS_EXIT 60
#define LONG_MIN_V (-9223372036854775807L - 1)

/* ---- raw syscalls -------------------------------------------------------- */

#if defined(RAPIDC_BAREMETAL_X64)
#include "platform_baremetal_x86_64.h"
#else

static long sys3(long n, long a, long b, long c) {
    long r;
    __asm__ volatile("syscall"
                     : "=a"(r)
                     : "a"(n), "D"(a), "S"(b), "d"(c)
                     : "rcx", "r11", "memory");
    return r;
}

static long sys6(long n, long a1, long a2, long a3, long a4, long a5, long a6) {
    long r;
    register long r10 __asm__("r10") = a4;
    register long r8 __asm__("r8") = a5;
    register long r9 __asm__("r9") = a6;
    __asm__ volatile("syscall"
                     : "=a"(r)
                     : "a"(n), "D"(a1), "S"(a2), "d"(a3), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return r;
}

/* Linux: platform baslatma gerektirmez. */
static void rf_platform_init(void) {}

#endif /* RAPIDC_BAREMETAL */

/* io:: wrappers return libc-style results: -1 on failure with errno set. */
static long g_errno = 0;

static long set_result(long r) {
    if (r < 0 && r > -4096) {
        g_errno = -r;
        return -1;
    }
    g_errno = 0;
    return r;
}

/* ---- memory primitives (the compiler may emit calls to these) ----------- */

void *memcpy(void *dst, const void *src, size_t n) {
    unsigned char *d = dst;
    const unsigned char *s = src;
    while (n--) *d++ = *s++;
    return dst;
}

void *memmove(void *dst, const void *src, size_t n) {
    unsigned char *d = dst;
    const unsigned char *s = src;
    if (d == s || n == 0) return dst;
    if (d < s) {
        while (n--) *d++ = *s++;
    } else {
        d += n;
        s += n;
        while (n--) *--d = *--s;
    }
    return dst;
}

void *memset(void *dst, int c, size_t n) {
    unsigned char *d = dst;
    while (n--) *d++ = (unsigned char)c;
    return dst;
}

static size_t rf_strlen(const char *s) {
    size_t n = 0;
    while (s[n]) n++;
    return n;
}

/* ---- heap + M66 bellek guvenligi kayit defteri ------------------------- */

typedef struct Blk {
    size_t size;      /* usable payload bytes */
    struct Blk *next; /* only meaningful while on the free list */
} Blk;

static Blk *g_free = 0;
static char *g_cur = 0;
static char *g_end = 0;

static void *map_pages(size_t n) {
    long r = sys6(SYS_MMAP, 0, (long)n, 3 /* PROT_READ|PROT_WRITE */,
                  0x22 /* MAP_PRIVATE|MAP_ANONYMOUS */, -1, 0);
    if (r < 0 && r > -4096) return 0;
    return (void *)r;
}

__attribute__((noreturn)) static void fatal(const char *msg);

/* Metadata icin libc'den bagimsiz bump alan (map_pages uzerinden). */
static char *rf_meta_cur = 0;
static char *rf_meta_end = 0;
static void *rf_meta(size_t n) {
    n = (n + 15) & ~(size_t)15;
    if (!rf_meta_cur || (size_t)(rf_meta_end - rf_meta_cur) < n) {
        size_t chunk = n > 65536 ? ((n + 4095) & ~(size_t)4095) : 65536;
        char *b = (char *)map_pages(chunk);
        if (!b) fatal("out of memory");
        rf_meta_cur = b;
        rf_meta_end = b + chunk;
    }
    void *r = rf_meta_cur;
    rf_meta_cur += n;
    return r;
}
static void *rf_meta_grow(void *old, size_t oldb, size_t newb) {
    void *r = rf_meta(newb);
    if (old && oldb) memcpy(r, old, oldb);
    return r;
}

typedef struct { void *base; size_t size; int live; } RfBlock;
typedef struct { long addr; long size; } RfRegion;
typedef struct { long block; long slot; long next; } RfSlotNode;

static RfBlock *rf_blocks = 0;
static size_t rf_nblocks = 0, rf_capblocks = 0;
static RfRegion *rf_stack = 0;
static size_t rf_nstack = 0, rf_capstack = 0;
static RfRegion *rf_static = 0;
static size_t rf_nstatic = 0, rf_capstatic = 0;
static size_t *rf_scopes = 0;
static size_t rf_nscopes = 0, rf_capscopes = 0;
static long *rf_basehash = 0;
static size_t rf_basecap = 0;
static long *rf_slothead = 0;
static size_t rf_slotcap = 0;
static RfSlotNode *rf_slotnodes = 0;
static size_t rf_nslotnodes = 0, rf_capslotnodes = 0;

static void rf_slot_resize(size_t nc) {
    long *nh = (long *)rf_meta(nc * sizeof(long));
    for (size_t i = 0; i < nc; i++) nh[i] = -1;
    for (size_t i = 0; i < rf_nslotnodes; i++) {
        long sl = rf_slotnodes[i].slot;
        size_t h = (size_t)sl & (nc - 1);
        rf_slotnodes[i].next = nh[h];
        nh[h] = (long)i;
    }
    rf_slothead = nh;
    rf_slotcap = nc;
}
static void rf_slot_add(long bi) {
    unsigned long base = (unsigned long)rf_blocks[bi].base;
    size_t size = rf_blocks[bi].size;
    unsigned long s0 = base >> 6;
    unsigned long s1 = (base + (size ? size - 1 : 0)) >> 6;
    for (unsigned long sl = s0; sl <= s1; sl++) {
        if (rf_slotcap == 0 || rf_nslotnodes + 1 > rf_slotcap * 2)
            rf_slot_resize(rf_slotcap ? rf_slotcap * 2 : 64);
        if (rf_nslotnodes == rf_capslotnodes) {
            size_t nc = rf_capslotnodes ? rf_capslotnodes * 2 : 64;
            rf_slotnodes = (RfSlotNode *)rf_meta_grow(rf_slotnodes, rf_capslotnodes * sizeof(RfSlotNode), nc * sizeof(RfSlotNode));
            rf_capslotnodes = nc;
        }
        size_t h = (size_t)sl & (rf_slotcap - 1);
        long ni = (long)rf_nslotnodes++;
        rf_slotnodes[ni].block = bi;
        rf_slotnodes[ni].slot = (long)sl;
        rf_slotnodes[ni].next = rf_slothead[h];
        rf_slothead[h] = ni;
    }
}
static void rf_basehash_rebuild(void) {
    size_t nc = 64;
    while (nc < rf_nblocks * 4) nc *= 2;
    long *nh = (long *)rf_meta(nc * sizeof(long));
    for (size_t i = 0; i < nc; i++) nh[i] = 0;
    for (long k = 0; k < (long)rf_nblocks; k++) {
        size_t h = ((unsigned long)rf_blocks[k].base >> 4) & (nc - 1);
        while (nh[h] != 0) h = (h + 1) & (nc - 1);
        nh[h] = k + 1;
    }
    rf_basehash = nh;
    rf_basecap = nc;
}
static void rf_block_register(long bi) {
    if (rf_basecap == 0 || rf_nblocks * 2 > rf_basecap) {
        rf_basehash_rebuild();
    } else {
        size_t h = ((unsigned long)rf_blocks[bi].base >> 4) & (rf_basecap - 1);
        while (rf_basehash[h] != 0) h = (h + 1) & (rf_basecap - 1);
        rf_basehash[h] = bi + 1;
    }
    rf_slot_add(bi);
}
static long rf_find_base(void *p) {
    if (!p || !rf_basehash || rf_basecap == 0) return -1;
    size_t h = ((unsigned long)p >> 4) & (rf_basecap - 1);
    for (size_t n = 0; n < rf_basecap; n++) {
        long v = rf_basehash[h];
        if (v == 0) return -1;
        long bi = v - 1;
        if (rf_blocks[bi].base == p) return bi;
        h = (h + 1) & (rf_basecap - 1);
    }
    return -1;
}
static long rf_find_containing_any(unsigned long addr) {
    if (!addr || !rf_slotcap) return -1;
    size_t h = (size_t)(addr >> 6) & (rf_slotcap - 1);
    for (long ni = rf_slothead[h]; ni != -1; ni = rf_slotnodes[ni].next) {
        long bi = rf_slotnodes[ni].block;
        unsigned long b = (unsigned long)rf_blocks[bi].base;
        if (addr >= b && addr - b < rf_blocks[bi].size) return bi;
    }
    return -1;
}
static int rf_block_has(const RfBlock *b, unsigned long addr, size_t width) {
    if (!b->live) return 0;
    unsigned long base = (unsigned long)b->base;
    if (addr < base) return 0;
    unsigned long off = addr - base;
    return width > 0 && off <= b->size && width <= b->size - off;
}
static int rf_region_has(const RfRegion *r, unsigned long addr, size_t width) {
    unsigned long base = (unsigned long)r->addr;
    if (addr < base || r->size <= 0) return 0;
    unsigned long off = addr - base;
    return width > 0 && off <= (unsigned long)r->size && width <= (unsigned long)r->size - off;
}
static int rf_addr_valid(unsigned long addr, size_t width, int *was_freed) {
    if (was_freed) *was_freed = 0;
    if (!addr || !width) return 0;
    if (rf_slotcap) {
        size_t h = (size_t)(addr >> 6) & (rf_slotcap - 1);
        for (long ni = rf_slothead[h]; ni != -1; ni = rf_slotnodes[ni].next) {
            long bi = rf_slotnodes[ni].block;
            if (rf_block_has(&rf_blocks[bi], addr, width)) return 1;
            if (was_freed && !rf_blocks[bi].live) {
                unsigned long b = (unsigned long)rf_blocks[bi].base;
                if (addr >= b && addr - b < rf_blocks[bi].size) *was_freed = 1;
            }
        }
    }
    for (size_t i = 0; i < rf_nstack; i++)
        if (rf_region_has(&rf_stack[i], addr, width)) return 1;
    for (size_t i = 0; i < rf_nstatic; i++)
        if (rf_region_has(&rf_static[i], addr, width)) return 1;
    return 0;
}

long rapidc_ptr_check_addr(long addr, long width, const char *ctx) {
    size_t w = width > 0 ? (size_t)width : 1;
    int freed = 0;
    (void)ctx;
    if (addr > 0 && rf_addr_valid((unsigned long)addr, w, &freed)) return addr;
    fatal(freed ? "unsafe memory access (use after free)"
                : "unsafe memory access (invalid or out-of-bounds pointer)");
}
long rapidc_ptr_check_idx(long base, long idx, long esz, const char *ctx) {
    (void)ctx;
    if (base <= 0 || idx < 0 || esz <= 0)
        fatal("unsafe memory access (invalid or out-of-bounds pointer)");
    __int128 off = (__int128)idx * (__int128)esz;
    __int128 a = (__int128)base + off;
    if (a <= 0 || a > (__int128)9223372036854775807LL)
        fatal("unsafe memory access (invalid or out-of-bounds pointer)");
    return rapidc_ptr_check_addr((long)a, esz, ctx);
}
void rapidc_addr_reg(long addr, long size, long persistent) {
    if (addr == 0 || size <= 0) return;
    {
        long hi = rf_find_containing_any((unsigned long)addr);
        if (hi >= 0 && rf_blocks[hi].live) return;
    }
    if (persistent) {
        for (size_t i = 0; i < rf_nstatic; i++)
            if (rf_static[i].addr == addr && rf_static[i].size >= size) return;
        if (rf_nstatic == rf_capstatic) {
            size_t nc = rf_capstatic ? rf_capstatic * 2 : 16;
            rf_static = (RfRegion *)rf_meta_grow(rf_static, rf_capstatic * sizeof(RfRegion), nc * sizeof(RfRegion));
            rf_capstatic = nc;
        }
        rf_static[rf_nstatic].addr = addr;
        rf_static[rf_nstatic].size = size;
        rf_nstatic++;
        return;
    }
    for (size_t i = 0; i < rf_nstack; i++)
        if (rf_stack[i].addr == addr && rf_stack[i].size >= size) return;
    if (rf_nstack == rf_capstack) {
        size_t nc = rf_capstack ? rf_capstack * 2 : 32;
        rf_stack = (RfRegion *)rf_meta_grow(rf_stack, rf_capstack * sizeof(RfRegion), nc * sizeof(RfRegion));
        rf_capstack = nc;
    }
    rf_stack[rf_nstack].addr = addr;
    rf_stack[rf_nstack].size = size;
    rf_nstack++;
}
void rapidc_scope_enter(void) {
    if (rf_nscopes == rf_capscopes) {
        size_t nc = rf_capscopes ? rf_capscopes * 2 : 32;
        rf_scopes = (size_t *)rf_meta_grow(rf_scopes, rf_capscopes * sizeof(size_t), nc * sizeof(size_t));
        rf_capscopes = nc;
    }
    rf_scopes[rf_nscopes++] = rf_nstack;
}
void rapidc_scope_leave(void) {
    if (rf_nscopes > 0) {
        size_t mark = rf_scopes[--rf_nscopes];
        if (mark < rf_nstack) rf_nstack = mark;
    }
}
void rapidc_mem_shutdown(void) { /* isletim sistemi cikista geri alir */ }

static void *rf_raw_malloc(size_t n) {
    n = (n + 15) & ~(size_t)15;
    Blk **pp = &g_free;
    for (Blk *b = g_free; b; pp = &b->next, b = b->next) {
        if (b->size >= n) {
            size_t rest = b->size - n;
            if (rest >= sizeof(Blk) + 16) {
                Blk *r = (Blk *)((char *)b + sizeof(Blk) + n);
                r->size = rest - sizeof(Blk);
                r->next = b->next;
                *pp = r;
                b->size = n;
            } else {
                *pp = b->next;
            }
            return (char *)b + sizeof(Blk);
        }
    }
    size_t total = n + sizeof(Blk);
    if (!g_cur || (size_t)(g_end - g_cur) < total) {
        size_t chunk = total > (1UL << 20) ? total : (1UL << 20);
        chunk = (chunk + 4095) & ~(size_t)4095;
        char *base = (char *)map_pages(chunk);
        if (!base) fatal("out of memory");
        g_cur = base;
        g_end = base + chunk;
    }
    Blk *b = (Blk *)g_cur;
    g_cur += total;
    b->size = n;
    return (char *)b + sizeof(Blk);
}
static void rf_track_block(void *base, size_t n) {
    if (rf_nblocks == rf_capblocks) {
        size_t nc = rf_capblocks ? rf_capblocks * 2 : 64;
        rf_blocks = (RfBlock *)rf_meta_grow(rf_blocks, rf_capblocks * sizeof(RfBlock), nc * sizeof(RfBlock));
        rf_capblocks = nc;
    }
    rf_blocks[rf_nblocks].base = base;
    rf_blocks[rf_nblocks].size = n;
    rf_blocks[rf_nblocks].live = 1;
    rf_nblocks++;
    rf_block_register((long)rf_nblocks - 1);
}
static void rf_release(void *p) {
    if (!p) return;
    long i = rf_find_base(p);
    if (i >= 0) {
        if (!rf_blocks[i].live) fatal("double free");
        rf_blocks[i].live = 0;
        return;
    }
    long ci = rf_find_containing_any((unsigned long)p);
    if (ci >= 0) fatal("invalid free (interior pointer)");
}
void *malloc(size_t n) {
    void *p = rf_raw_malloc(n);
    rf_track_block(p, n ? n : 1);
    return p;
}
void free(void *p) { rf_release(p); }

#if !defined(RAPIDC_BAREMETAL)
void *calloc(size_t n, size_t sz) {
    size_t total = n * sz;
    void *p = malloc(total);
    if (p) memset(p, 0, total);
    return p;
}
#endif

void *realloc(void *p, size_t n) {
    if (!p) return malloc(n);
    long i = rf_find_base(p);
    if (i < 0) return malloc(n);
    if (!rf_blocks[i].live) fatal("double free");
    size_t old = rf_blocks[i].size;
    void *q = malloc(n);
    memcpy(q, p, old < n ? old : n);
    rf_blocks[i].live = 0;
    return q;
}

/* ---- buffered stdout, direct stderr ------------------------------------- */

static char g_obuf[4096];
static long g_olen = 0;

static void write_all(long fd, const char *s, long n) {
    while (n > 0) {
        long r = sys3(SYS_WRITE, fd, (long)s, n);
        if (r == -4) continue; /* EINTR */
        if (r <= 0) return;
        s += r;
        n -= r;
    }
}

static void flush_out(void) {
    if (g_olen > 0) write_all(1, g_obuf, g_olen);
    g_olen = 0;
}

static void out_bytes(const char *s, long n) {
    if (n > (long)sizeof g_obuf) {
        flush_out();
        write_all(1, s, n);
        return;
    }
    if (g_olen + n > (long)sizeof g_obuf) flush_out();
    memcpy(g_obuf + g_olen, s, (size_t)n);
    g_olen += n;
}

static void out_char(char c) { out_bytes(&c, 1); }

__attribute__((noreturn)) static void rf_exit(long code) {
    flush_out();
    for (;;) sys3(SYS_EXIT, code, 0, 0);
}

/* ---- number formatting -------------------------------------------------- */

/* Writes the decimal digits of v into o (no sign), returns the count. */
static long put_ulong(char *o, unsigned long v) {
    char t[24];
    long n = 0;
    do {
        t[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    for (long i = 0; i < n; i++) o[i] = t[n - 1 - i];
    return n;
}

static long put_long(char *o, long v) {
    long n = 0;
    unsigned long u;
    if (v < 0) {
        o[n++] = '-';
        u = 0UL - (unsigned long)v;
    } else {
        u = (unsigned long)v;
    }
    return n + put_ulong(o + n, u);
}

/* %.<prec>g-style formatting: prec significant digits, trailing zeros removed,
   exponent form when the exponent is < -4 or >= prec. Approximate: scaling is
   done in double arithmetic, so the last digit may differ from glibc for
   extreme magnitudes. Writes at most ~40 bytes into o. */
/* ---- tam ondalik donusum (bignum) ------------------------------------------
   Sonlu pozitif bir double'in ikili degeri, tam ondalik basamaklariyla yazilir:
   d = m * 2^k. k >= 0 ise m*2^k; k < 0 ise m*5^(-k) (deger = V * 10^k). Boylece
   yuvarlama kayan nokta hatasi olmadan, libc printf ile ayni sonucu verir. */
static int bn_mul_small(unsigned int *l, int nl, unsigned int f) {
    unsigned long carry = 0;
    for (int i = 0; i < nl; i++) {
        unsigned long v = (unsigned long)l[i] * f + carry;
        l[i] = (unsigned int)(v % 1000000000UL);
        carry = v / 1000000000UL;
    }
    while (carry) {
        l[nl++] = (unsigned int)(carry % 1000000000UL);
        carry /= 1000000000UL;
    }
    return nl;
}

/* ds[0..n): V'nin ondalik basamaklari (bas sifir yok); deger = V * 10^(*pp).
   ds en az 800 karakter olmali. Donus: n. */
static long exact_decimal(double d, char *ds, long *pp) {
    unsigned long bits;
    memcpy(&bits, &d, sizeof bits);
    unsigned long frac = bits & ((1UL << 52) - 1);
    long bexp = (long)((bits >> 52) & 0x7FF);
    unsigned long m;
    long k;
    if (bexp == 0) { m = frac; k = -1074; }
    else { m = frac | (1UL << 52); k = bexp - 1075; }

    static unsigned int limb[160]; /* 10^9 tabanli, en kucuk basamak once */
    int nl = 0;
    unsigned long t = m;
    do { limb[nl++] = (unsigned int)(t % 1000000000UL); t /= 1000000000UL; } while (t);
    long p = 0;
    if (k >= 0) {
        for (long i = 0; i < k; i++) nl = bn_mul_small(limb, nl, 2);
    } else {
        for (long i = 0; i < -k; i++) nl = bn_mul_small(limb, nl, 5);
        p = k;
    }

    long n = 0;
    char tb[12];
    int tl = 0;
    unsigned int top = limb[nl - 1];
    do { tb[tl++] = (char)('0' + top % 10); top /= 10; } while (top);
    while (tl) ds[n++] = tb[--tl];
    for (int i = nl - 2; i >= 0; i--) {
        unsigned int v = limb[i];
        for (int j = 0; j < 9; j++) { ds[n + 8 - j] = (char)('0' + v % 10); v /= 10; }
        n += 9;
    }
    *pp = p;
    return n;
}

/* ds[0..n) basamaklarinin ilk `keep` tanesini round-half-even ile yuvarlar; out'a
   yazar, uzunlugu doner. keep >= n: sifirla doldurur. keep < 0: sonuc 0. Tasma
   (999 -> 1000) uzunlugu keep+1 yapar (cagiran bunu gorup exponent'i artirir). */
static long dec_round(const char *ds, long n, long keep, char *out) {
    if (keep >= n) {
        for (long i = 0; i < n; i++) out[i] = ds[i];
        for (long i = n; i < keep; i++) out[i] = '0';
        return keep > n ? keep : n;
    }
    if (keep < 0) { out[0] = '0'; return 1; }
    char nxt = ds[keep];
    int after = 0;
    for (long i = keep + 1; i < n; i++) if (ds[i] != '0') { after = 1; break; }
    int up;
    if (nxt > '5') up = 1;
    else if (nxt < '5') up = 0;
    else up = after || (keep > 0 && ((ds[keep - 1] - '0') & 1));
    for (long i = 0; i < keep; i++) out[i] = ds[i];
    if (!up) {
        if (keep == 0) { out[0] = '0'; return 1; }
        return keep;
    }
    long i = keep - 1;
    while (i >= 0 && out[i] == '9') { out[i] = '0'; i--; }
    if (i >= 0) { out[i]++; return keep; }
    out[0] = '1';
    for (long j = 1; j <= keep; j++) out[j] = '0';
    return keep + 1;
}

double rapidc_str_to_double(const char *s);
static long fmt_g(char *o, double d, int prec);

/* Hosted runtime ile ayni kural (runtime.c rapidc_double_to_str): once %.15g;
   geri okunamiyorsa %.17g. (16 hane atlanir.) Uzunluk doner. */
static long fmt_shortest(char *o, double d) {
    long k = fmt_g(o, d, 15);
    o[k] = '\0';
    if (rapidc_str_to_double(o) != d) {
        k = fmt_g(o, d, 17);
        o[k] = '\0';
    }
    return k;
}

static long fmt_g(char *o, double d, int prec) {
    long n = 0;
    if (d != d) {
        memcpy(o, "nan", 3);
        return 3;
    }
    if (d != 0 && d * 2 == d) {
        if (d < 0) {
            memcpy(o, "-inf", 4);
            return 4;
        }
        memcpy(o, "inf", 3);
        return 3;
    }
    if (__builtin_signbit(d)) {
        o[n++] = '-';
        d = -d;
    }
    if (d == 0) {
        o[n++] = '0';
        return n;
    }

    if (prec < 1) prec = 1;
    if (prec > 30) prec = 30;
    char ds[800];
    long dp = 0;
    long dn = exact_decimal(d, ds, &dp);
    int e = (int)(dn - 1 + dp);          /* ilk basamagin ondalik exponenti */
    char D[32];
    long rl = dec_round(ds, dn, prec, D);
    if (rl > prec) e++;                  /* 999.. -> 1000..: exponent artar */
    int len = prec;
    while (len > 1 && D[len - 1] == '0') len--;

    if (e < -4 || e >= prec) {
        o[n++] = D[0];
        if (len > 1) {
            o[n++] = '.';
            for (int i = 1; i < len; i++) o[n++] = D[i];
        }
        o[n++] = 'e';
        o[n++] = e < 0 ? '-' : '+';
        int ae = e < 0 ? -e : e;
        if (ae < 10) o[n++] = '0';
        n += put_ulong(o + n, (unsigned long)ae);
    } else if (e >= 0) {
        for (int i = 0; i <= e; i++) o[n++] = i < len ? D[i] : '0';
        if (len > e + 1) {
            o[n++] = '.';
            for (int i = e + 1; i < len; i++) o[n++] = D[i];
        }
    } else {
        o[n++] = '0';
        o[n++] = '.';
        for (int i = 0; i < -e - 1; i++) o[n++] = '0';
        for (int i = 0; i < len; i++) o[n++] = D[i];
    }
    return n;
}

/* ---- runtime error helper ----------------------------------------------- */

__attribute__((noreturn)) static void fatal(const char *msg) {
    flush_out();
    write_all(2, "rapidc: runtime error: ", 23);
    write_all(2, msg, (long)rf_strlen(msg));
    write_all(2, "\n", 1);
    rf_exit(1);
}

/* ---- string helpers ----------------------------------------------------- */

/* A4: null-koruyan kopya. NULL ise NULL (strcat'in "" donmesi null anlamini
   bozardi); degilse yeni heap kopyasi. Sahiplik kopyalari icin kullanilir. */
char *rapidc_strcat(const char *a, const char *b);
char *rapidc_strdup_nn(const char *s) {
    if (!s) return (char *)0;
    return rapidc_strcat(s, "");
}

char *rapidc_strcat(const char *a, const char *b) {
    if (!a) a = "";
    if (!b) b = "";
    size_t la = rf_strlen(a), lb = rf_strlen(b);
    char *r = malloc(la + lb + 1);
    memcpy(r, a, la);
    memcpy(r + la, b, lb);
    r[la + lb] = '\0';
    return r;
}

char *rapidc_substr(const char *s, long start, long n) {
    if (!s) s = "";
    size_t len = rf_strlen(s);
    long b = start;
    if (b < 0) b = 0;
    if ((size_t)b > len) b = (long)len;
    long e = b + n;
    if (n < 0) e = b;
    if (e > (long)len) e = (long)len;
    if (e < b) e = b;
    size_t outlen = (size_t)(e - b);
    char *r = malloc(outlen + 1);
    if (outlen > 0) memcpy(r, s + b, outlen);
    r[outlen] = '\0';
    return r;
}

char *rapidc_str_repeat(const char *s, long n) {
    if (!s) s = "";
    size_t ls = rf_strlen(s);
    if (n <= 0 || ls == 0) {
        char *r = malloc(1);
        r[0] = '\0';
        return r;
    }
    size_t total = ls * (size_t)n;
    char *r = malloc(total + 1);
    for (long i = 0; i < n; i++) memcpy(r + (size_t)i * ls, s, ls);
    r[total] = '\0';
    return r;
}

void rapidc_out_str(const char *s) {
    if (!s) s = "(null)";
    out_bytes(s, (long)rf_strlen(s));
    out_char('\n');
}

/* io::out(<int>), io::out(<byte>), io::out(<double>): codegen calls these in
   freestanding mode instead of printf. */
void rapidc_out_int(long v) {
    char b[24];
    long n = put_long(b, v);
    out_bytes(b, n);
    out_char('\n');
}

/* uint64: isaretsiz basim (hosted'daki %lu ile ayni). */
void rapidc_out_uint(unsigned long v) {
    char b[24];
    long n = put_ulong(b, v);
    out_bytes(b, n);
    out_char('\n');
}

void rapidc_out_byte(long c) {
    out_char((char)c);
    out_char('\n');
}

void rapidc_out_double(double d) {
    char b[48];
    long n = fmt_shortest(b, d);
    out_bytes(b, n);
    out_char('\n');
}

long rapidc_strcmp(const char *a, const char *b) {
    if (a == b) return 0;
    if (!a) return -1;
    if (!b) return 1;
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return (long)(unsigned char)*a - (long)(unsigned char)*b;
}

long rapidc_strlen(const char *s) {
    if (!s) return 0;
    return (long)rf_strlen(s);
}

char *rapidc_int_to_str(long n) {
    char *buf = malloc(24);
    long k = put_long(buf, n);
    buf[k] = '\0';
    return buf;
}

char *rapidc_double_to_str(double d) {
    char *buf = malloc(48);
    long k = fmt_shortest(buf, d);
    buf[k] = '\0';
    return buf;
}

long rapidc_str_to_int(const char *s) {
    if (!s) return 0;
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r' || *s == '\v' || *s == '\f') s++;
    int neg = 0;
    if (*s == '-' || *s == '+') {
        neg = (*s == '-');
        s++;
    }
    unsigned long v = 0;
    while (*s >= '0' && *s <= '9') {
        v = v * 10 + (unsigned long)(*s - '0');
        s++;
    }
    return neg ? (long)(0UL - v) : (long)v;
}

/* ---- io:: primitives ---------------------------------------------------- */

long rapidc_open(const char *path, long flags, long mode) {
    return set_result(sys3(SYS_OPEN, (long)path, flags, mode));
}

long rapidc_read(long fd, void *buf, long count) {
    if (fd == 0) flush_out();
    return set_result(sys3(0, fd, (long)buf, count));
}

long rapidc_write(long fd, const void *buf, long count) {
    if (fd == 1 || fd == 2) flush_out();
    return set_result(sys3(SYS_WRITE, fd, (long)buf, count));
}

long rapidc_close(long fd) {
    return set_result(sys3(SYS_CLOSE, fd, 0, 0));
}

long rapidc_errno(void) {
    return g_errno;
}

long rapidc_syscall6(long nr, long a1, long a2, long a3, long a4, long a5, long a6) {
    flush_out();
    return sys6(nr, a1, a2, a3, a4, a5, a6);
}

/* std.rapid binds `extern fn syscall(nr, ...)` to libc's syscall(2). Without
   libc we provide the same symbol: up to six arguments in registers, libc's
   return convention (-1 and errno on failure). Callers passing fewer
   arguments leave the unused registers ignored by the kernel. */
long syscall(long nr, long a1, long a2, long a3, long a4, long a5, long a6) {
    flush_out();
    return set_result(sys6(nr, a1, a2, a3, a4, a5, a6));
}

char *rapidc_readline(void) {
    flush_out();
    size_t cap = 128, len = 0;
    char *buf = malloc(cap);
    char c;
    for (;;) {
        long r = sys3(SYS_READ, 0, (long)&c, 1);
        if (r == -4) continue;
        if (r <= 0) break;
        if (c == '\n') break;
        if (len + 1 >= cap) {
            size_t ncap = cap * 2;
            buf = realloc(buf, ncap);
            cap = ncap;
        }
        buf[len++] = c;
    }
    buf[len] = '\0';
    return buf;
}

/* ---- bounds checks, arithmetic ----------------------------------------- */

/* Sifira bolme: calisma zamani hatasi. */
void rapidc_div_zero(void) {
    fatal("division or remainder by zero");
}

void rapidc_bounds_check(long idx, long len, const char *ctx) {
    if (idx < 0 || idx >= len) {
        flush_out();
        char b[160];
        long n = 0;
        const char *head = "rapidc: runtime error: index ";
        size_t hl = rf_strlen(head);
        memcpy(b, head, hl);
        n += (long)hl;
        n += put_long(b + n, idx);
        const char *mid = " out of bounds (len=";
        size_t ml = rf_strlen(mid);
        memcpy(b + n, mid, ml);
        n += (long)ml;
        n += put_long(b + n, len);
        b[n++] = ')';
        b[n++] = ' ';
        b[n++] = 'i';
        b[n++] = 'n';
        b[n++] = ' ';
        const char *c = ctx ? ctx : "index expression";
        size_t cl = rf_strlen(c);
        if (cl > 60) cl = 60;
        memcpy(b + n, c, cl);
        n += (long)cl;
        b[n++] = '\n';
        write_all(2, b, n);
        rf_exit(1);
    }
}

/* M68: string index check (null string is a clean runtime error, not a
   dereference of address 0). Same len+1 rule as the hosted runtime. */
void rapidc_str_index_check(const char *s, long idx, const char *ctx) {
    if (!s) fatal("unsafe memory access (null string)");
    rapidc_bounds_check(idx, rapidc_strlen(s) + 1, ctx ? ctx : "string index");
}

/* Store variant: no strlen() on possibly-unterminated buffer. */
void rapidc_str_index_check_store(const char *s, long idx, const char *ctx) {
    (void)ctx;
    if (!s) fatal("unsafe memory access (null string)");
    if (idx < 0) fatal("negative index");
}

long rapidc_ipow(long a, long b) {
    if (b < 0) return 0;
    long result = 1;
    while (b > 0) {
        if (b & 1) result *= a;
        a *= a;
        b >>= 1;
    }
    return result;
}

/* Only integer-valued exponents are supported without libm. */
double pow(double a, double b);
double rapidc_fpow(double a, double b) {
    if (b >= -1e15 && b <= 1e15 && b == (double)(long)b) {
        long n = (long)b;
        unsigned long k = n < 0 ? 0UL - (unsigned long)n : (unsigned long)n;
        double r = 1.0, base = a;
        while (k) {
            if (k & 1) r *= base;
            base *= base;
            k >>= 1;
        }
        return n < 0 ? 1.0 / r : r;
    }
#if defined(RAPIDC_BAREMETAL)
    return pow(a, b); /* libc_baremetal.c: tam olmayan us */
#else
    fatal("non-integer exponent is not supported with --freestanding");
#endif
}

float rapidc_fpow_s(float a, float b) {
    return (float)rapidc_fpow((double)a, (double)b);
}

long rapidc_d_to_int(double d) {
    if (d != d || d >= 9223372036854775808.0 || d < -9223372036854775808.0) return LONG_MIN_V;
    return (long)d;
}
long rapidc_f_to_int(float f) { return rapidc_d_to_int((double)f); }
double rapidc_int_to_d(long n) { return (double)n; }
float rapidc_int_to_f(long n) { return (float)n; }
double rapidc_uint_to_d(unsigned long n) { return (double)n; }
float rapidc_uint_to_f(unsigned long n) { return (float)n; }
double rapidc_f_to_d(float f) { return (double)f; }
float rapidc_d_to_f(double d) { return (float)d; }

/* ---- heap allocation builtins ------------------------------------------ */

long *rapidc_alloc(long size) {
    if (size < 0) fatal("invalid allocation size");
    return (long *)malloc((size_t)size);
}

/* M74: freestanding'de nesil etiketi yok; kodgen ayni adi kullanabilir. */
long *rapidc_alloc_tagged(long size) { return rapidc_alloc(size); }
long rapidc_ptr_untag(long p) { return p; }
void rapidc_set_reclaim(long on) { (void)on; }

void rapidc_free(long *ptr) {
    free(ptr);
}


/* ---- io::format --------------------------------------------------------- */

void rapidc_format(const char *fmt, const char *kinds, long *vals, long argc) {
    long ai = 0;
    for (const char *p = fmt; *p; p++) {
        if (p[0] == '{' && p[1] == '}' && ai < argc) {
            switch (kinds[ai]) {
                case 's': {
                    const char *sv = (const char *)(long)vals[ai];
                    if (!sv) sv = "(null)";
                    out_bytes(sv, (long)rf_strlen(sv));
                    break;
                }
                case 'c':
                    out_char((char)vals[ai]);
                    break;
                case 'd': {
                    union { long l; double d; } u;
                    u.l = vals[ai];
                    char b[48];
                    long n = fmt_shortest(b, u.d);
                    out_bytes(b, n);
                    break;
                }
                default: {
                    char b[24];
                    long n = put_long(b, vals[ai]);
                    out_bytes(b, n);
                    break;
                }
            }
            ai++;
            p++;
        } else {
            out_char(*p);
        }
    }
    out_char('\n');
}

/* ---- lists (same layout as runtime.c) ---------------------------------- */

static long *list_alloc(long cap) {
    long *hdr = (long *)malloc(RAPIDC_LIST_HEADER_BYTES + (cap > 0 ? cap : 1) * 8);
    hdr[0] = 0;
    hdr[1] = cap;
    return hdr;
}

long *rapidc_list_new(long *elems, long n) {
    long *hdr = list_alloc(n);
    hdr[0] = n;
    if (n > 0) memcpy((char *)hdr + RAPIDC_LIST_HEADER_BYTES, elems, (size_t)n * 8);
    return hdr;
}

long *rapidc_list_push(long *hdr, long val) {
    long len = hdr[0], cap = hdr[1];
    if (len >= cap) {
        long newcap = cap > 0 ? cap * 2 : 4;
        long *bigger = (long *)malloc(RAPIDC_LIST_HEADER_BYTES + (size_t)newcap * 8);
        bigger[0] = len;
        bigger[1] = newcap;
        if (len > 0) memcpy((char *)bigger + RAPIDC_LIST_HEADER_BYTES,
                            (char *)hdr + RAPIDC_LIST_HEADER_BYTES, (size_t)len * 8);
        free(hdr);
        hdr = bigger;
    }
    ((long *)((char *)hdr + RAPIDC_LIST_HEADER_BYTES))[len] = val;
    hdr[0] = len + 1;
    return hdr;
}

long *rapidc_list_copy(long *hdr) {
    long len = hdr[0];
    long *out = list_alloc(len);
    out[0] = len;
    if (len > 0) memcpy((char *)out + RAPIDC_LIST_HEADER_BYTES,
                        (char *)hdr + RAPIDC_LIST_HEADER_BYTES, (size_t)len * 8);
    return out;
}

/* A1: sahipli liste degerinin serbest birakilmasi (derleyici ekler). Elemanlar
   skaler oldugu icin tek free yeterli: O(1). */
void rapidc_list_free(long *hdr) { free(hdr); }
void rapidc_blist_free(char *hdr) { free(hdr); }

long rapidc_list_len(long *hdr) {
    return hdr[0];
}
long rapidc_list_len_int32(long *hdr) { return rapidc_list_len(hdr); }
long rapidc_list_len_int64(long *hdr) { return rapidc_list_len(hdr); }
long rapidc_list_len_uint8(long *hdr) { return rapidc_list_len(hdr); }
long *rapidc_list_copy_int32(long *hdr) { return rapidc_list_copy(hdr); }
long *rapidc_list_copy_int64(long *hdr) { return rapidc_list_copy(hdr); }
long *rapidc_list_copy_uint8(long *hdr) { return rapidc_list_copy(hdr); }

/* Dilim (T[]) yardimcilari. Baslik: {uzunluk@0, veri@8, sahip@16}.
   Baslik ve veri erisimleri kayit defterinden dogrulanir. */
long *rapidc_slice_data_alloc(long size) {
    if (size < 0) fatal("invalid allocation size");
    return (long *)malloc((size_t)(size > 0 ? size : 1));
}
static long *rf_slice_hdr(long *s) {
    if (!s) fatal("unsafe memory access (invalid or out-of-bounds pointer)");
    return (long *)rapidc_ptr_check_addr((long)s, 24, "slice");
}
long *rapidc_slice_alloc(long *data, long len, long owns) {
    long *s = (long *)malloc(24);
    if (!s) return 0;
    s[0] = len;
    s[1] = (long)data;
    s[2] = owns;
    return s;
}
long *rapidc_slice_from_list(long *hdr, long is_byte) {
    (void)is_byte;
    if (hdr) hdr = (long *)rapidc_ptr_check_addr((long)hdr, RAPIDC_LIST_HEADER_BYTES, "slice from list");
    long *s = (long *)malloc(24);
    if (!s) return 0;
    s[0] = hdr ? hdr[0] : 0;
    s[1] = hdr ? (long)((char *)hdr + RAPIDC_LIST_HEADER_BYTES) : 0;
    s[2] = 0;
    return s;
}
long *rapidc_slice_from_list_copy(long *hdr, long is_byte) {
    long n = 0;
    if (hdr) {
        hdr = (long *)rapidc_ptr_check_addr((long)hdr, RAPIDC_LIST_HEADER_BYTES, "slice conversion");
        n = hdr[0];
    }
    long esz = is_byte ? 1 : 8;
    if (n < 0 || (unsigned long)n > (unsigned long)-1 / (unsigned long)esz)
        fatal("unsafe memory access (invalid or out-of-bounds pointer)");
    char *data = (char *)malloc((size_t)(n > 0 ? n * esz : 1));
    if (!data) return 0;
    if (hdr && n > 0) {
        long src = rapidc_ptr_check_addr((long)((char *)hdr + RAPIDC_LIST_HEADER_BYTES),
                                         n * esz, "slice conversion");
        memcpy(data, (void *)src, (size_t)(n * esz));
    }
    return rapidc_slice_alloc((long *)data, n, 1);
}
long *rapidc_slice_copy_stride(long *s, long esz) {
    if (!s) return 0;
    long *h = rf_slice_hdr(s);
    long n = h[0];
    if (n < 0 || esz <= 0 || (unsigned long)n > (unsigned long)-1 / (unsigned long)esz)
        fatal("unsafe memory access (invalid or out-of-bounds pointer)");
    char *data = (char *)malloc((size_t)(n > 0 ? n * esz : 1));
    if (!data) return 0;
    if (n > 0) {
        if (!h[1]) fatal("unsafe memory access (invalid or out-of-bounds pointer)");
        long src = rapidc_ptr_check_addr(h[1], n * esz, "slice copy");
        memcpy(data, (void *)src, (size_t)(n * esz));
    }
    return rapidc_slice_alloc((long *)data, n, 1);
}
void rapidc_slice_free(long *s) {
    if (!s) return;
    long *h = rf_slice_hdr(s);
    long data = h[1], owns = h[2];
    if (owns && data) {
        rapidc_ptr_check_addr(data, 1, "slice free");
        free((void *)data);
    }
    free(h);
}
long rapidc_slice_len(long *s) {
    if (!s) return 0;
    return rf_slice_hdr(s)[0];
}
#define RAPIDC_SLICE_LEN_FN(tag) long rapidc_slice_len_##tag(long *s) { return rapidc_slice_len(s); }
RAPIDC_SLICE_LEN_FN(int)
RAPIDC_SLICE_LEN_FN(byte)
RAPIDC_SLICE_LEN_FN(int8)
RAPIDC_SLICE_LEN_FN(int16)
RAPIDC_SLICE_LEN_FN(int32)
RAPIDC_SLICE_LEN_FN(int64)
RAPIDC_SLICE_LEN_FN(uint8)
RAPIDC_SLICE_LEN_FN(uint16)
RAPIDC_SLICE_LEN_FN(uint32)
RAPIDC_SLICE_LEN_FN(uint64)
RAPIDC_SLICE_LEN_FN(float)
RAPIDC_SLICE_LEN_FN(double)
RAPIDC_SLICE_LEN_FN(bool)
RAPIDC_SLICE_LEN_FN(string)
#undef RAPIDC_SLICE_LEN_FN

static char *blist_alloc(long cap) {
    long *hdr = (long *)malloc(RAPIDC_LIST_HEADER_BYTES + (cap > 0 ? cap : 1));
    hdr[0] = 0;
    hdr[1] = cap;
    return (char *)hdr;
}

char *rapidc_blist_new(char *elems, long n) {
    char *hdr = blist_alloc(n);
    ((long *)hdr)[0] = n;
    if (n > 0) memcpy(hdr + RAPIDC_LIST_HEADER_BYTES, elems, (size_t)n);
    return hdr;
}

char *rapidc_blist_push(char *hdr, long val) {
    long len = ((long *)hdr)[0], cap = ((long *)hdr)[1];
    if (len >= cap) {
        long newcap = cap > 0 ? cap * 2 : 4;
        char *bigger = (char *)malloc(RAPIDC_LIST_HEADER_BYTES + (size_t)newcap);
        ((long *)bigger)[0] = len;
        ((long *)bigger)[1] = newcap;
        if (len > 0) memcpy(bigger + RAPIDC_LIST_HEADER_BYTES,
                            hdr + RAPIDC_LIST_HEADER_BYTES, (size_t)len);
        free(hdr);
        hdr = bigger;
    }
    (hdr + RAPIDC_LIST_HEADER_BYTES)[len] = (char)val;
    ((long *)hdr)[0] = len + 1;
    return hdr;
}

char *rapidc_blist_copy(char *hdr) {
    long len = ((long *)hdr)[0];
    char *out = blist_alloc(len);
    ((long *)out)[0] = len;
    if (len > 0) memcpy(out + RAPIDC_LIST_HEADER_BYTES,
                        hdr + RAPIDC_LIST_HEADER_BYTES, (size_t)len);
    return out;
}

long rapidc_blist_len(char *hdr) {
    return ((long *)hdr)[0];
}
char *rapidc_bool_list_copy(char *hdr) { return rapidc_blist_copy(hdr); }
long rapidc_bool_list_len(char *hdr) { return rapidc_blist_len(hdr); }

/* ---- error handling (M43), same contract as runtime.c ------------------ */

long rapid_err = 0;
long rapid_last = 0;
extern long rapid_errcount __attribute__((weak));
extern const char *rapid_errnames[] __attribute__((weak));

void rapidc_fail(long code) { rapid_err = code ? code : 1; }
long rapidc_lasterr(void) { return rapid_last; }
const char *rapidc_errname(long code) {
    if (!&rapid_errcount || !rapid_errnames || code < 1 || code > rapid_errcount) return "Unknown";
    return rapid_errnames[code];
}

/* ---- entry point --------------------------------------------------------
   Replaces crt0: clears the frame pointer, aligns the stack as the SysV ABI
   expects, calls the program's main (rapidc's $main), then exits with 0. */

extern void main(void);

void rapidc_fs_entry(void) {
    rf_platform_init();
    main();
    rf_exit(0);
}

#if !defined(RAPIDC_BAREMETAL)
__attribute__((naked, noreturn)) void _start(void) {
    __asm__ volatile(
        "xorl %ebp, %ebp\n\t"
        "andq $-16, %rsp\n\t"
        "call rapidc_fs_entry\n\t"
        "hlt\n\t");
}
#endif /* !RAPIDC_BAREMETAL */

/* ---- sayi <-> string donusumleri (std/std.rapid'de sarmalanir) ----------- */
/* Ondalik ayristirma: mantis tam sayi olarak biriktirilir, sonra 10'un kuvvetiyle
   bolunur/carpilir. 10^k (k <= 22) tam olarak temsil edilir, bu yuzden sonuc
   cogu girdi icin dogru yuvarlanir (or. "0.3" -> 0.3). */
double rapidc_str_to_double(const char *s) {
    if (!s) return 0.0;
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
    int neg = 0;
    if (*s == '-' || *s == '+') { neg = (*s == '-'); s++; }
    unsigned long m = 0;
    long ex = 0;
    int any = 0, digits = 0;
    while (*s >= '0' && *s <= '9') {
        any = 1;
        if (digits < 18) { m = m * 10 + (unsigned long)(*s - '0'); if (m) digits++; }
        else ex++;
        s++;
    }
    if (*s == '.') {
        s++;
        while (*s >= '0' && *s <= '9') {
            any = 1;
            if (digits < 18) { m = m * 10 + (unsigned long)(*s - '0'); if (m) digits++; ex--; }
            s++;
        }
    }
    if (!any) return 0.0;
    if (*s == 'e' || *s == 'E') {
        s++;
        int eneg = 0;
        if (*s == '-' || *s == '+') { eneg = (*s == '-'); s++; }
        long e = 0;
        while (*s >= '0' && *s <= '9') { if (e < 100000) e = e * 10 + (*s - '0'); s++; }
        ex += eneg ? -e : e;
    }
    double p = 1.0;
    long k = ex < 0 ? -ex : ex;
    for (long i = 0; i < k; i++) p *= 10.0;
    double v = (double)m;
    v = (ex < 0) ? v / p : v * p;
    return neg ? -v : v;
}

static char *rapidc_radix_out(unsigned long m, int neg, long base) {
    static const char dg[] = "0123456789abcdefghijklmnopqrstuvwxyz";
    char tmp[80];
    int pos = 79;
    tmp[pos] = '\0';
    do { tmp[--pos] = dg[m % (unsigned long)base]; m /= (unsigned long)base; } while (m);
    if (neg) tmp[--pos] = '-';
    int len = 79 - pos;
    char *out = malloc(len + 1);
    for (int i = 0; i <= len; i++) out[i] = tmp[pos + i];
    return out;
}

char *rapidc_int_to_radix(long n, long base) {
    if (base < 2 || base > 36) {
        char *e = malloc(1);
        e[0] = '\0';
        return e;
    }
    int neg = n < 0;
    unsigned long m = neg ? 0UL - (unsigned long)n : (unsigned long)n;
    return rapidc_radix_out(m, neg, base);
}

char *rapidc_uint_to_str(unsigned long n) {
    return rapidc_radix_out(n, 0, 10);
}

long rapidc_str_to_radix(const char *s, long base) {
    if (!s || base < 2 || base > 36) return 0;
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
    int neg = 0;
    if (*s == '-' || *s == '+') { neg = (*s == '-'); s++; }
    unsigned long v = 0;
    for (;; s++) {
        int d;
        if (*s >= '0' && *s <= '9') d = *s - '0';
        else if (*s >= 'a' && *s <= 'z') d = *s - 'a' + 10;
        else if (*s >= 'A' && *s <= 'Z') d = *s - 'A' + 10;
        else break;
        if (d >= base) break;
        v = v * (unsigned long)base + (unsigned long)d;
    }
    return neg ? (long)(0UL - v) : (long)v;
}

/* ---- M53: liste yardimcilari, char->string, sort ------------------------ */
char *rapidc_char_to_str(long b) {
    char *s = (char *)malloc(2);
    s[0] = (char)(b & 0xFF);
    s[1] = '\0';
    return s;
}

long rapidc_list_pop(long *hdr) {
    if (hdr[0] <= 0) fatal("pop from empty list");
    hdr[0]--;
    return ((long *)((char *)hdr + RAPIDC_LIST_HEADER_BYTES))[hdr[0]];
}

long rapidc_blist_pop(char *hdr) {
    long len = ((long *)hdr)[0];
    if (len <= 0) fatal("pop from empty list");
    ((long *)hdr)[0] = len - 1;
    return (long)(unsigned char)(hdr + RAPIDC_LIST_HEADER_BYTES)[len - 1];
}

void rapidc_list_clear(long *hdr) { hdr[0] = 0; }
void rapidc_blist_clear(char *hdr) { ((long *)hdr)[0] = 0; }

static void rapidc_sift_long(long *a, long start, long end) {
    long root = start;
    while (2 * root + 1 <= end) {
        long child = 2 * root + 1, sw = root;
        if (a[sw] < a[child]) sw = child;
        if (child + 1 <= end && a[sw] < a[child + 1]) sw = child + 1;
        if (sw == root) return;
        long t = a[root]; a[root] = a[sw]; a[sw] = t;
        root = sw;
    }
}

void rapidc_list_sort(long *hdr) {
    long n = hdr[0];
    long *a = (long *)((char *)hdr + RAPIDC_LIST_HEADER_BYTES);
    if (n < 2) return;
    for (long s = (n - 2) / 2; s >= 0; s--) rapidc_sift_long(a, s, n - 1);
    for (long end = n - 1; end > 0; end--) {
        long t = a[0]; a[0] = a[end]; a[end] = t;
        rapidc_sift_long(a, 0, end - 1);
    }
}

void rapidc_blist_sort(char *hdr) {
    long n = ((long *)hdr)[0];
    unsigned char *d = (unsigned char *)(hdr + RAPIDC_LIST_HEADER_BYTES);
    long cnt[256];
    for (int i = 0; i < 256; i++) cnt[i] = 0;
    for (long i = 0; i < n; i++) cnt[d[i]]++;
    long k = 0;
    for (int v = 0; v < 256; v++)
        for (long c = 0; c < cnt[v]; c++) d[k++] = (unsigned char)v;
}

/* ---- M54: sistem yardimcilari (std/sys.rapid) ---------------------------- */
/* Freestanding: argv/env yok (_start argumansiz main cagirir), getenv NULL,
   zaman/uyku/cikis Linux syscall'lari ile. */
void rapidc_set_args(int argc, char **argv) { (void)argc; (void)argv; }
#if defined(RAPIDC_BAREMETAL)
/* baremetal: tek bir "program" var (argv[0]); komut satiri argumani yok. */
long rapidc_argc(void) { return 1; }
char *rapidc_argv(long i) {
    static const char name[] = "baremetal";
    char *e = malloc(sizeof name);
    for (unsigned long k = 0; k < sizeof name; k++) e[k] = (i == 0) ? name[k] : '\0';
    return e;
}
#else
long rapidc_argc(void) { return 0; }
char *rapidc_argv(long i) { (void)i; char *e = malloc(1); e[0] = '\0'; return e; }
#endif
char *rapidc_getenv(const char *name) { (void)name; return (char *)0; }

void rapidc_exit(long code) {
    flush_out();
    sys3(60, code, 0, 0);       /* exit */
    for (;;) {}
}

long rapidc_time(void) { return sys3(201, 0, 0, 0); }   /* time(NULL) */

void rapidc_sleep_ms(long ms) {
    if (ms <= 0) return;
    long ts[2];
    ts[0] = ms / 1000;
    ts[1] = (ms % 1000) * 1000000L;
    sys3(35, (long)ts, 0, 0);   /* nanosleep */
}

char *rapidc_read_file(const char *path) {
    long fd = rapidc_open(path, 0, 0);
    if (fd < 0) return (char *)0;
    long cap = 4096, len = 0;
    char *buf = malloc(cap + 1);
    for (;;) {
        if (len == cap) {
            char *nb = malloc(cap * 2 + 1);
            for (long i = 0; i < len; i++) nb[i] = buf[i];
            buf = nb;
            cap *= 2;
        }
        long n = rapidc_read(fd, buf + len, cap - len);
        if (n <= 0) break;
        len += n;
    }
    rapidc_close(fd);
    buf[len] = '\0';
    return buf;
}

long rapidc_write_file(const char *path, const char *s) {
    /* O_WRONLY|O_CREAT|O_TRUNC = 1|64|512, mode 0644 */
    long fd = rapidc_open(path, 1 | 64 | 512, 0644);
    if (fd < 0) return -1;
    long n = (long)rf_strlen(s ? s : "");
    long w = rapidc_write(fd, s ? s : "", n);
    rapidc_close(fd);
    return w == n ? 0 : -1;
}

long rapidc_append_file(const char *path, const char *s) {
    /* O_WRONLY|O_CREAT|O_APPEND = 1|64|1024, mode 0644 */
    long fd = rapidc_open(path, 1 | 64 | 1024, 0644);
    if (fd < 0) return -1;
    long n = (long)rf_strlen(s ? s : "");
    long w = rapidc_write(fd, s ? s : "", n);
    rapidc_close(fd);
    return w == n ? 0 : -1;
}

long rapidc_file_exists(const char *path) {
    long fd = rapidc_open(path, 0, 0);
    if (fd < 0) return 0;
    rapidc_close(fd);
    return 1;
}

long rapidc_remove_file(const char *path) {
#if defined(RAPIDC_BAREMETAL)
    (void)path;
    return -1;
#else
    return sys3(87, (long)path, 0, 0) == 0 ? 0 : -1; /* unlink */
#endif
}

char *rapidc_cwd(void) {
#if defined(RAPIDC_BAREMETAL)
    char *e = malloc(1); e[0] = '\0'; return e;
#else
    char *buf = malloc(4096);
    if (!buf) return (char *)0;
    long r = sys3(79, (long)buf, 4096, 0); /* getcwd */
    if (r < 0) buf[0] = '\0';
    return buf;
#endif
}

long rapidc_mkdir(const char *path) {
#if defined(RAPIDC_BAREMETAL)
    (void)path;
    return -1;
#else
    return sys3(83, (long)path, 0755, 0) == 0 ? 0 : -1; /* mkdir */
#endif
}

char *rapidc_read_line(void) {
    long cap = 128, len = 0;
    char *buf = malloc(cap + 1);
    int any = 0;
    for (;;) {
        char c;
        long n = rapidc_read(0, &c, 1);
        if (n <= 0) break;
        any = 1;
        if (c == '\n') break;
        if (len == cap) {
            char *nb = malloc(cap * 2 + 1);
            for (long i = 0; i < len; i++) nb[i] = buf[i];
            buf = nb;
            cap *= 2;
        }
        buf[len++] = c;
    }
    if (!any) return (char *)0;
    if (len > 0 && buf[len - 1] == '\r') len--;
    buf[len] = '\0';
    return buf;
}

static unsigned long g_rapidc_rng = 88172645463325252UL;
void rapidc_seed(long s) {
    g_rapidc_rng = (unsigned long)s ? (unsigned long)s : 88172645463325252UL;
}
long rapidc_rand(void) {
    unsigned long x = g_rapidc_rng;
    x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    g_rapidc_rng = x;
    return (long)((x * 2685821657736338717UL) >> 1);
}

/* sabit sifira bolme: QBE "null divisor" reddettigi icin codegen buraya yonlendirir */
double rapidc_fdiv_d(double a, double b) { return a / b; }
float rapidc_fdiv_s(float a, float b) { return a / b; }

/* Freestanding/baremetal runtime has no host threads. These stubs keep
   programs that mention thread::spawn linkable; spawn returns -1. */
long rapidc_thread_spawn(long clos) { (void)clos; return -1; }
long rapidc_thread_join(long handle) { (void)handle; return -1; }


#include "simd_runtime.inc"

/* Hash stubs (not available in freestanding builds). */
char *rapidc_hash_md5(const char *s){ (void)s; char *p=(char*)rapidc_alloc(1); p[0]='\0'; return p; }
char *rapidc_hash_md5_bytes(void *hdr){ (void)hdr; char *p=(char*)rapidc_alloc(1); p[0]='\0'; return p; }
char *rapidc_hash_sha256(const char *s){ (void)s; char *p=(char*)rapidc_alloc(1); p[0]='\0'; return p; }
char *rapidc_hash_sha256_bytes(void *hdr){ (void)hdr; char *p=(char*)rapidc_alloc(1); p[0]='\0'; return p; }
char *rapidc_hash_sha1(const char *s){ (void)s; char *p=(char*)rapidc_alloc(1); p[0]='\0'; return p; }
char *rapidc_hash_sha1_bytes(void *hdr){ (void)hdr; char *p=(char*)rapidc_alloc(1); p[0]='\0'; return p; }
char *rapidc_hash_sha512(const char *s){ (void)s; char *p=(char*)rapidc_alloc(1); p[0]='\0'; return p; }
char *rapidc_hash_sha512_bytes(void *hdr){ (void)hdr; char *p=(char*)rapidc_alloc(1); p[0]='\0'; return p; }
