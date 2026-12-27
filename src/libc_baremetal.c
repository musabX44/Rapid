/* rapidc --baremetal: libc / libm alt kumesi (AArch64).

   Bu dosya runtime_baremetal.c icinde runtime_freestanding.c'den SONRA include
   edilir; boylece runtime'in out_bytes/out_char/fmt_g/malloc gibi statik
   yardimcilarini dogrudan kullanir ve stdout tamponu ile sirali kalir.

   Kapsam: C programlarinin ve std/ kutuphanesinin bu hedefte gercekten
   ihtiyac duydugu parcalar. Transandantal libm (sin, cos, exp, log, pow, ...)
   yoktur: donanim komutu olmadigi icin glibc ile bit-dogru eslesmez; kullanilirsa
   link asamasinda "undefined reference" alinir. */

#include <stdarg.h>

/* ---- bellek / string ----------------------------------------------------- */

unsigned long strlen(const char *s) {
    unsigned long n = 0;
    while (s[n]) n++;
    return n;
}

int strcmp(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

int memcmp(const void *a, const void *b, unsigned long n) {
    const unsigned char *x = a, *y = b;
    for (unsigned long i = 0; i < n; i++) {
        if (x[i] != y[i]) return (int)x[i] - (int)y[i];
    }
    return 0;
}

char *strdup(const char *s) {
    unsigned long n = strlen(s) + 1;
    char *d = malloc(n);
    if (d) memcpy(d, s, n);
    return d;
}

void *calloc(unsigned long n, unsigned long sz) {
    void *p = malloc(n * sz);
    if (p) memset(p, 0, n * sz);
    return p;
}

char *strcpy(char *d, const char *s) {
    char *r = d;
    while ((*d++ = *s++)) {
    }
    return r;
}

char *strncpy(char *d, const char *s, unsigned long n) {
    unsigned long i = 0;
    for (; i < n && s[i]; i++) d[i] = s[i];
    for (; i < n; i++) d[i] = '\0';
    return d;
}

char *strcat(char *d, const char *s) {
    strcpy(d + strlen(d), s);
    return d;
}

int strncmp(const char *a, const char *b, unsigned long n) {
    for (unsigned long i = 0; i < n; i++) {
        unsigned char x = (unsigned char)a[i], y = (unsigned char)b[i];
        if (x != y) return (int)x - (int)y;
        if (!x) return 0;
    }
    return 0;
}

char *strchr(const char *s, int c) {
    for (;; s++) {
        if ((unsigned char)*s == (unsigned char)c) return (char *)s;
        if (!*s) return 0;
    }
}

/* atoi/atol/atof: runtime'in kendi ayristiricilari (rapidc_str_to_int/double). */
int atoi(const char *s) { return (int)rapidc_str_to_int(s); }
long atol(const char *s) { return rapidc_str_to_int(s); }
double atof(const char *s) { return rapidc_str_to_double(s); }

/* ---- cikis ------------------------------------------------------------- */

void exit(int code) { rapidc_exit((long)code); }
void abort(void) { rapidc_exit(134); }

/* ---- tamsayi yardimcilari --------------------------------------------- */

long labs(long x) { return x < 0 ? -x : x; }
long long llabs(long long x) { return x < 0 ? -x : x; }
int abs(int x) { return x < 0 ? -x : x; }

/* ---- stdio: putchar/puts/printf ---------------------------------------- */

int putchar(int c) {
    out_char((char)c);
    return c;
}

int puts(const char *s) {
    out_bytes(s, (long)strlen(s));
    out_char('\n');
    return 1;
}

/* printf'in kullandigi bicimleyici. Bayraklar: - 0 + space #; genislik ve hassasiyet
   sayi veya *; uzunluk: l ll z j t (64-bit) — h/hh 32-bit kabul edilir. */

typedef struct {
    long count;
} PfState;

static void pf_out(PfState *st, const char *s, long n) {
    out_bytes(s, n);
    st->count += n;
}

static void pf_pad(PfState *st, char c, long n) {
    while (n-- > 0) {
        out_char(c);
        st->count++;
    }
}

/* %f: |d| * 10^prec'in en yakin tamsayisini (round-half-even, tam ondalik
   acilimdan) bulup noktayi prec basamak sola koyar. Isaret dahil o'ya yazar. */
static long pf_fixed(char *o, double d, long prec) {
    long n = 0;
    if (__builtin_signbit(d)) { o[n++] = '-'; d = -d; }
    char ds[800];
    long p = 0;
    long nd = (d == 0.0) ? (ds[0] = '0', 1) : exact_decimal(d, ds, &p);
    long shift = p + prec;               /* R = round(V * 10^shift) */
    static char R[1024];
    static char T[1024];
    long rl;
    if (d == 0.0) { R[0] = '0'; rl = 1; }
    else if (shift >= 0) {
        for (long i = 0; i < nd; i++) R[i] = ds[i];
        for (long i = nd; i < nd + shift; i++) R[i] = '0';
        rl = nd + shift;
    } else {
        rl = dec_round(ds, nd, nd + shift, R);
    }
    long tl = rl, pad = prec + 1 - rl;
    if (pad < 0) pad = 0;
    for (long i = 0; i < pad; i++) T[i] = '0';
    for (long i = 0; i < rl; i++) T[pad + i] = R[i];
    tl = rl + pad;
    for (long i = 0; i < tl - prec; i++) o[n++] = T[i];
    if (prec > 0) {
        o[n++] = '.';
        for (long i = tl - prec; i < tl; i++) o[n++] = T[i];
    }
    return n;
}

/* %e: d'yi [1,10) mantisi ve ustel ile yazar (round-half-even). */
static long pf_exp(char *o, double d, long prec, char e) {
    long n = 0;
    if (__builtin_signbit(d)) { o[n++] = '-'; d = -d; }
    char ds[800];
    long p = 0;
    long nd;
    int ex = 0;
    if (d == 0.0) { ds[0] = '0'; nd = 1; }
    else { nd = exact_decimal(d, ds, &p); ex = (int)(nd - 1 + p); }
    static char D[1024];
    long rl = dec_round(ds, nd, prec + 1, D);
    if (rl > prec + 1) ex++;
    o[n++] = D[0];
    if (prec > 0) {
        o[n++] = '.';
        for (long i = 1; i <= prec; i++) o[n++] = D[i];
    }
    o[n++] = e;
    o[n++] = ex < 0 ? '-' : '+';
    int ax = ex < 0 ? -ex : ex;
    char t[8];
    long k = 0;
    do { t[k++] = (char)('0' + ax % 10); ax /= 10; } while (ax);
    if (k < 2) t[k++] = '0';
    while (k) o[n++] = t[--k];
    return n;
}

static long pf_udigits(char *t, unsigned long v, unsigned base, int upper) {
    const char *dg = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    long k = 0;
    do { t[k++] = dg[v % base]; v /= base; } while (v);
    return k;
}

static long vpf(const char *f, va_list ap) {
    PfState st = {0};
    for (; *f; f++) {
        if (*f != '%') { out_char(*f); st.count++; continue; }
        f++;
        if (*f == '%') { out_char('%'); st.count++; continue; }

        int left = 0, zero = 0, plus = 0, space = 0, alt = 0;
        for (;; f++) {
            if (*f == '-') left = 1;
            else if (*f == '0') zero = 1;
            else if (*f == '+') plus = 1;
            else if (*f == ' ') space = 1;
            else if (*f == '#') alt = 1;
            else break;
        }
        long width = 0;
        if (*f == '*') { width = va_arg(ap, int); if (width < 0) { left = 1; width = -width; } f++; }
        else while (*f >= '0' && *f <= '9') width = width * 10 + (*f++ - '0');
        long prec = -1;
        if (*f == '.') {
            f++;
            prec = 0;
            if (*f == '*') { prec = va_arg(ap, int); f++; }
            else while (*f >= '0' && *f <= '9') prec = prec * 10 + (*f++ - '0');
        }
        int wide = 0;
        while (*f == 'l' || *f == 'h' || *f == 'z' || *f == 'j' || *f == 't' || *f == 'L' || *f == 'q') {
            if (*f != 'h') wide = 1;
            f++;
        }
        char conv = *f;
        if (!conv) break;

        char buf[96];
        long blen = 0;
        char pre[3] = {0, 0, 0};   /* isaret / 0x on eki */
        long plen = 0;
        int numeric = 0;

        switch (conv) {
        case 'd': case 'i': {
            long v = wide ? va_arg(ap, long) : (long)va_arg(ap, int);
            unsigned long mag = v < 0 ? 0UL - (unsigned long)v : (unsigned long)v;
            if (v < 0) pre[plen++] = '-';
            else if (plus) pre[plen++] = '+';
            else if (space) pre[plen++] = ' ';
            blen = pf_udigits(buf, mag, 10, 0);
            numeric = 1;
            break;
        }
        case 'u': case 'x': case 'X': case 'o': {
            unsigned long v = wide ? va_arg(ap, unsigned long) : (unsigned long)va_arg(ap, unsigned int);
            unsigned base = conv == 'o' ? 8 : (conv == 'u' ? 10 : 16);
            blen = pf_udigits(buf, v, base, conv == 'X');
            if (alt && conv == 'x' && v) { pre[plen++] = '0'; pre[plen++] = 'x'; }
            if (alt && conv == 'X' && v) { pre[plen++] = '0'; pre[plen++] = 'X'; }
            numeric = 1;
            break;
        }
        case 'p': {
            unsigned long v = (unsigned long)va_arg(ap, void *);
            blen = pf_udigits(buf, v, 16, 0);
            pre[plen++] = '0'; pre[plen++] = 'x';
            break;
        }
        case 'c': {
            buf[0] = (char)va_arg(ap, int);
            blen = 1;
            break;
        }
        case 's': {
            const char *s = va_arg(ap, const char *);
            if (!s) s = "(null)";
            blen = (long)strlen(s);
            if (prec >= 0 && prec < blen) blen = prec;
            for (long i = 0; i < blen; i++) buf[i] = s[i];
            break;
        }
        case 'f': case 'F': {
            double d = va_arg(ap, double);
            if (d != d) { blen = 3; memcpy(buf, "nan", 3); }
            else if (d * 2 == d && d != 0) { blen = d < 0 ? 4 : 3; memcpy(buf, d < 0 ? "-inf" : "inf", blen); }
            else { blen = pf_fixed(buf, d, prec < 0 ? 6 : prec); }
            break;
        }
        case 'g': case 'G': {
            double d = va_arg(ap, double);
            long p = prec < 0 ? 6 : (prec == 0 ? 1 : prec);
            blen = fmt_g(buf, d, (int)p);
            break;
        }
        case 'e': case 'E': {
            double d = va_arg(ap, double);
            blen = pf_exp(buf, d, prec < 0 ? 6 : prec, conv);
            break;
        }
        default:
            /* bilinmeyen dönüsüm: oldugu gibi yaz */
            out_char('%');
            out_char(conv);
            st.count += 2;
            continue;
        }

        /* sayisal bicimde 0-dolgu isaretten sonra; hassasiyet varsa 0-dolgu yok */
        long total = plen + blen;
        long zeros = 0;
        if (numeric && prec >= 0 && prec > blen) zeros = prec - blen;
        if (numeric && prec >= 0 && prec > blen) total = plen + blen + zeros;
        long pad = width > total ? width - total : 0;
        int zpad = numeric && zero && !left && prec < 0;
        if (!left && !zpad) pf_pad(&st, ' ', pad);
        pf_out(&st, pre, plen);
        if (zpad) pf_pad(&st, '0', pad);
        if (zeros) pf_pad(&st, '0', zeros);
        /* sayilar tersten yazilir (buf sondan basa) */
        if (numeric) {
            for (long i = blen - 1; i >= 0; i--) out_char(buf[i]);
            st.count += blen;
        } else {
            pf_out(&st, buf, blen);
        }
        if (left) pf_pad(&st, ' ', pad);
    }
    return st.count;
}

int printf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    long n = vpf(fmt, ap);
    va_end(ap);
    return (int)n;
}

/* ---- libm: donanim komutlariyla bit-dogru --------------------------------- */

/* ==== transandantal libm (yazilimsal, fdlibm yaklasimi) =================
   Kaynaklar: fdlibm / Cody-Waite indirgeme ve minimax polinomlar. Glibc ile
   bit-dogru degildir; tipik girdilerde birkac ulp icinde kalir. Buyuk
   |x| (> ~1e6) icin sin/cos/tan indirgemesi tam hassas degildir (BAREMETAL.md). */

#define RF_LN2_HI 6.93147180369123816490e-01
#define RF_LN2_LO 1.90821492927058770002e-10
#define RF_LN2 6.93147180559945286227e-01
#define RF_LN10 2.30258509299404568402e+00
#define RF_PI 3.14159265358979323846
#define RF_PIO2 1.57079632679489661923
#define RF_INF (1.0 / 0.0)
#define RF_NAN (0.0 / 0.0)

/* pio2 3 parcali (fdlibm): n*pio2_1 tam, boylece kucuk n icin kesin indirgeme */
#define RF_PIO2_1 1.57079632673412561417e+00
#define RF_PIO2_2 6.07710050630396597660e-11
#define RF_PIO2_3 2.02226624871116645580e-21

static unsigned long rf_bits(double d) {
    unsigned long u;
    memcpy(&u, &d, sizeof u);
    return u;
}

static double rf_from_bits(unsigned long u) {
    double d;
    memcpy(&d, &u, sizeof d);
    return d;
}

static int rf_isnan(double x) { return x != x; }
static int rf_isinf(double x) { return x == x && x * 0.5 == x && x != 0.0; }

/* 2^k (k normal aralikta: -1022..1023) */
static double rf_pow2i(long k) {
    return rf_from_bits((unsigned long)(k + 1023) << 52);
}

/* v * 2^k, asiri olcekte kademeli */
static double rf_scalbn(double v, long k) {
    while (k > 1000) { v *= rf_pow2i(1000); k -= 1000; }
    while (k < -1000) { v *= rf_pow2i(-1000); k += 1000; }
    return v * rf_pow2i(k);
}

double fabs(double x) {
    return rf_from_bits(rf_bits(x) & ~(1UL << 63));
}

#if defined(__aarch64__)
double sqrt(double x) {
    double r;
    __asm__("fsqrt %d0, %d1" : "=w"(r) : "w"(x));
    return r;
}

double floor(double x) {
    double r;
    __asm__("frintm %d0, %d1" : "=w"(r) : "w"(x));
    return r;
}

double ceil(double x) {
    double r;
    __asm__("frintp %d0, %d1" : "=w"(r) : "w"(x));
    return r;
}

double trunc(double x) {
    double r;
    __asm__("frintz %d0, %d1" : "=w"(r) : "w"(x));
    return r;
}

/* round: en yakin tamsayi, yarida uzaga (C semantigi) */
double round(double x) {
    double r;
    __asm__("frinta %d0, %d1" : "=w"(r) : "w"(x));
    return r;
}
#else
/* x86_64: sqrt donanim (SSE2); floor/ceil/trunc/round yazilim (SSE4.1 yok: qemu64). */
double sqrt(double x) {
    double r;
    __asm__("sqrtsd %1, %0" : "=x"(r) : "x"(x));
    return r;
}

/* |x| >= 2^52 ise x zaten tamsayidir; aksi halde long'a gidis tam */
static int rf_is_integral_big(double x) {
    return fabs(x) >= 4503599627370496.0;
}

double trunc(double x) {
    if (rf_isnan(x) || rf_is_integral_big(x)) return x;
    return (double)(long)x;
}

double floor(double x) {
    if (rf_isnan(x) || rf_is_integral_big(x)) return x;
    double t = (double)(long)x;
    if (t > x) t -= 1.0;
    return t;
}

double ceil(double x) {
    if (rf_isnan(x) || rf_is_integral_big(x)) return x;
    double t = (double)(long)x;
    if (t < x) t += 1.0;
    return t;
}

double round(double x) {
    if (rf_isnan(x) || rf_is_integral_big(x)) return x;
    double t = (double)(long)x;
    double d = x - t;                 /* kesin (t ile x ayni isaret, |d| < 1) */
    if (d >= 0.5) t += 1.0;
    else if (d <= -0.5) t -= 1.0;
    return t;
}
#endif

/* ---- exp ---- */
double exp(double x) {
    if (rf_isnan(x)) return x;
    if (x > 709.782712893384) return RF_INF;
    if (x < -745.1332191019412) return 0.0;
    long k = (long)(x * 1.44269504088896338700 + (x >= 0 ? 0.5 : -0.5));
    double r = x - (double)k * RF_LN2_HI - (double)k * RF_LN2_LO;
    /* exp(r), |r| <= 0.35: Taylor (Horner), katsayilar 1/n! */
    double p = 1.0 / 6227020800.0;   /* 1/13! */
    p = p * r + 1.0 / 479001600.0;   /* 1/12! */
    p = p * r + 1.0 / 39916800.0;    /* 1/11! */
    p = p * r + 1.0 / 3628800.0;     /* 1/10! */
    p = p * r + 1.0 / 362880.0;      /* 1/9! */
    p = p * r + 1.0 / 40320.0;       /* 1/8! */
    p = p * r + 1.0 / 5040.0;        /* 1/7! */
    p = p * r + 1.0 / 720.0;         /* 1/6! */
    p = p * r + 1.0 / 120.0;
    p = p * r + 1.0 / 24.0;
    p = p * r + 1.0 / 6.0;
    p = p * r + 1.0 / 2.0;
    p = p * r + 1.0;
    p = p * r + 1.0;
    return rf_scalbn(p, k);
}

double exp2(double x) {
    return exp(x * RF_LN2);
}

/* ---- log ---- */
double log(double x) {
    if (rf_isnan(x)) return x;
    if (x < 0) return RF_NAN;
    if (x == 0) return -RF_INF;
    if (rf_isinf(x)) return x;
    long e = 0;
    if (x < 2.2250738585072014e-308) { x *= 18014398509481984.0; e = -54; } /* 2^54 */
    unsigned long u = rf_bits(x);
    e += (long)((u >> 52) & 0x7FF) - 1023;
    u = (u & ~(0x7FFUL << 52)) | (1023UL << 52);   /* m in [1,2) */
    double m = rf_from_bits(u);
    if (m > 1.41421356237309504880) { m *= 0.5; e++; } /* m in [sqrt(1/2), sqrt(2)] */
    double f = m - 1.0;
    double hfsq = 0.5 * f * f;
    double s = f / (2.0 + f);
    double z = s * s;
    double w = z * z;
    double t1 = w * (3.999999999940941908e-01 + w * (2.222219843214978396e-01 +
                w * 1.531383769920937332e-01));
    double t2 = z * (6.666666666666735130e-01 + w * (2.857142874366239149e-01 +
                w * (1.818357216161805012e-01 + w * 1.479819860511658591e-01)));
    double R = t1 + t2;
    double dk = (double)e;
    return dk * RF_LN2_HI - ((hfsq - (s * (hfsq + R) + dk * RF_LN2_LO)) - f);
}

double log2(double x) {
    if (rf_isnan(x) || x <= 0 || rf_isinf(x)) return log(x);
    /* 2'nin kuvvetleri tam sonuc verir */
    unsigned long u = rf_bits(x);
    if ((u & ((1UL << 52) - 1)) == 0 && ((u >> 52) & 0x7FF) != 0) {
        return (double)((long)((u >> 52) & 0x7FF) - 1023);
    }
    return log(x) / RF_LN2;
}

double log10(double x) {
    return log(x) / RF_LN10;
}

/* ---- sin / cos / tan ----
   x'i [-pi/4, pi/4]'e indirger: n tam sayi, r = x - n*pi/2. */
static long rf_reduce(double x, double *r) {
    double n = (double)(long)(x * 0.63661977236758134308 + (x >= 0 ? 0.5 : -0.5));
    double t = x - n * RF_PIO2_1;
    t = t - n * RF_PIO2_2;
    t = t - n * RF_PIO2_3;
    *r = t;
    return (long)n;
}

static double rf_sin_poly(double r) {
    /* sin r = r + r*z*p, p = -1/3! + z/5! - z^2/7! + ... + z^7/17!
       (|r| <= pi/4 icin kalan terim ~ r^19/19! ~ 1e-18). */
    double z = r * r;
    double p = 1.0 / 355687428096000.0;        /* 1/17! */
    p = p * z - 1.0 / 1307674368000.0;         /* -1/15! */
    p = p * z + 1.0 / 6227020800.0;            /* 1/13! */
    p = p * z - 1.0 / 39916800.0;              /* -1/11! */
    p = p * z + 1.0 / 362880.0;                /* 1/9! */
    p = p * z - 1.0 / 5040.0;                  /* -1/7! */
    p = p * z + 1.0 / 120.0;                   /* 1/5! */
    p = p * z - 1.0 / 6.0;                     /* -1/3! */
    return r + r * z * p;
}

static double rf_cos_poly(double r) {
    double z = r * r;
    double p = 1.0 / 20922789888000.0;       /* 1/16! */
    p = p * z - 1.0 / 87178291200.0;         /* -1/14! */
    p = p * z + 1.0 / 479001600.0;           /* 1/12! */
    p = p * z - 1.0 / 3628800.0;
    p = p * z + 1.0 / 40320.0;
    p = p * z - 1.0 / 720.0;
    p = p * z + 1.0 / 24.0;
    p = p * z - 1.0 / 2.0;
    return 1.0 + z * p;
}

double sin(double x) {
    if (rf_isnan(x) || rf_isinf(x)) return RF_NAN;
    double r;
    long n = rf_reduce(x, &r);
    switch (n & 3) {
    case 0: return rf_sin_poly(r);
    case 1: return rf_cos_poly(r);
    case 2: return -rf_sin_poly(r);
    default: return -rf_cos_poly(r);
    }
}

double cos(double x) {
    if (rf_isnan(x) || rf_isinf(x)) return RF_NAN;
    double r;
    long n = rf_reduce(x, &r);
    switch (n & 3) {
    case 0: return rf_cos_poly(r);
    case 1: return -rf_sin_poly(r);
    case 2: return -rf_cos_poly(r);
    default: return rf_sin_poly(r);
    }
}

double tan(double x) {
    if (rf_isnan(x) || rf_isinf(x)) return RF_NAN;
    double r;
    long n = rf_reduce(x, &r);
    double s = rf_sin_poly(r), c = rf_cos_poly(r);
    return (n & 1) ? -c / s : s / c;
}

/* ---- atan (fdlibm s_atan.c) ---- */
static const double rf_atanhi[4] = {4.63647609000806093515e-01, 7.85398163397448278999e-01,
                                    9.82793723247329054082e-01, 1.57079632679489655800e+00};
static const double rf_atanlo[4] = {2.26987774529616870924e-17, 3.06161699786838301793e-17,
                                    1.39033110312309984516e-17, 6.12323399573676588613e-17};
static const double rf_aT[11] = {3.33333333333329318027e-01, -1.99999999998764832476e-01,
                                 1.42857142725034663711e-01, -1.11111104054623557880e-01,
                                 9.09088713343650656196e-02, -7.69187620504482999495e-02,
                                 6.66107313738753120669e-02, -5.83357013379057348645e-02,
                                 4.97687799461593236017e-02, -3.65315727442169155270e-02,
                                 1.62858201153657823623e-02};

double atan(double x) {
    if (rf_isnan(x)) return x;
    double sign = x < 0 ? -1.0 : 1.0;
    double ax = fabs(x);
    if (ax >= 1.6e16) return sign * RF_PIO2;
    int id;
    if (ax < 0.4375) {
        id = -1;
    } else if (ax < 0.6875) {
        id = 0;
        ax = (2.0 * ax - 1.0) / (2.0 + ax);
    } else if (ax < 1.1875) {
        id = 1;
        ax = (ax - 1.0) / (ax + 1.0);
    } else if (ax < 2.4375) {
        id = 2;
        ax = (ax - 1.5) / (1.0 + 1.5 * ax);
    } else {
        id = 3;
        ax = -1.0 / ax;
    }
    double z = ax * ax, w = z * z;
    double s1 = z * (rf_aT[0] + w * (rf_aT[2] + w * (rf_aT[4] + w * (rf_aT[6] + w * (rf_aT[8] + w * rf_aT[10])))));
    double s2 = w * (rf_aT[1] + w * (rf_aT[3] + w * (rf_aT[5] + w * (rf_aT[7] + w * rf_aT[9]))));
    if (id < 0) return sign * (ax - ax * (s1 + s2));
    double r = rf_atanhi[id] - ((ax * (s1 + s2) - rf_atanlo[id]) - ax);
    return sign * r;
}

double atan2(double y, double x) {
    if (rf_isnan(x) || rf_isnan(y)) return x + y;
    int xneg = rf_bits(x) >> 63, yneg = rf_bits(y) >> 63;
    if (y == 0.0) {
        if (x > 0 || (x == 0 && !xneg)) return yneg ? -0.0 : 0.0;
        return yneg ? -RF_PI : RF_PI;
    }
    if (x == 0.0) return yneg ? -RF_PIO2 : RF_PIO2;
    double r = atan(y / x);
    if (x < 0) return yneg ? r - RF_PI : r + RF_PI;
    return r;
}

double asin(double x) {
    if (rf_isnan(x) || x > 1.0 || x < -1.0) return RF_NAN;
    return atan2(x, sqrt((1.0 - x) * (1.0 + x)));
}

double acos(double x) {
    if (rf_isnan(x) || x > 1.0 || x < -1.0) return RF_NAN;
    return atan2(sqrt((1.0 - x) * (1.0 + x)), x);
}

/* ---- hiperbolik ---- */
/* |x| < 0.5: Taylor (iptal yok); buyuk |x|: (e^x - e^-x)/2 */
static double rf_sinh_series(double x) {
    double z = x * x;
    double p = 1.0 / 51090942171709440000.0;   /* 1/21! */
    p = p * z + 1.0 / 121645100408832000.0;    /* 1/19! */
    p = p * z + 1.0 / 355687428096000.0;       /* 1/17! */
    p = p * z + 1.0 / 1307674368000.0;         /* 1/15! */
    p = p * z + 1.0 / 6227020800.0;            /* 1/13! */
    p = p * z + 1.0 / 39916800.0;              /* 1/11! */
    p = p * z + 1.0 / 362880.0;                /* 1/9! */
    p = p * z + 1.0 / 5040.0;                  /* 1/7! */
    p = p * z + 1.0 / 120.0;                   /* 1/5! */
    p = p * z + 1.0 / 6.0;                     /* 1/3! */
    return x * (1.0 + z * p);
}

double sinh(double x) {
    if (rf_isnan(x) || rf_isinf(x)) return x;
    if (fabs(x) < 0.5) return rf_sinh_series(x);
    double e = exp(x);
    return (e - 1.0 / e) * 0.5;
}

double cosh(double x) {
    if (rf_isnan(x)) return x;
    double e = exp(fabs(x));
    return (e + 1.0 / e) * 0.5;
}

double tanh(double x) {
    if (rf_isnan(x)) return x;
    if (fabs(x) < 0.5) {
        double ex = exp(x);                  /* kucuk x: sinh/cosh, iptal yok */
        return rf_sinh_series(x) / ((ex + 1.0 / ex) * 0.5);
    }
    if (x > 20.0) return 1.0;
    if (x < -20.0) return -1.0;
    double e = exp(2.0 * x);
    return (e - 1.0) / (e + 1.0);
}

/* ---- cbrt, hypot, fmod ---- */
double cbrt(double x) {
    if (rf_isnan(x) || rf_isinf(x) || x == 0.0) return x;
    double ax = fabs(x);
    double r = exp(log(ax) / 3.0);
    r = r - (r * r * r - ax) / (3.0 * r * r);   /* Newton */
    r = r - (r * r * r - ax) / (3.0 * r * r);
    return x < 0 ? -r : r;
}

double hypot(double x, double y) {
    if (rf_isinf(x) || rf_isinf(y)) return RF_INF;
    if (rf_isnan(x) || rf_isnan(y)) return RF_NAN;
    double ax = fabs(x), ay = fabs(y);
    double m = ax > ay ? ax : ay, n = ax > ay ? ay : ax;
    if (m == 0.0) return 0.0;
    double t = n / m;
    return m * sqrt(1.0 + t * t);
}

/* fmod: tam (C semantigi): sonuc x ile ayni isaretli, |r| < |y|.
   Cikarmalar kesindir (Sterbenz): her adimda t <= x < 2t. */
double fmod(double x, double y) {
    if (rf_isnan(x) || rf_isnan(y) || rf_isinf(x) || y == 0.0) return RF_NAN;
    if (rf_isinf(y)) return x;
    int neg = rf_bits(x) >> 63;
    double ax = fabs(x), ay = fabs(y);
    if (ax < ay) return x;
    while (ax >= ay) {
        double t = ay;
        while (t + t <= ax) t = t + t;
        ax = ax - t;
    }
    return neg ? -ax : ax;
}

/* pow: tam sayi ussu icin double-double (FMA hata telafisi); tam olmayan us
   icin exp(y*log(x)) (x > 0). Hassasiyet: |y*log(x)| buyudukce goreli hata artar. */
/* Dekker: a*b'nin yuvarlama hatasi (p = fl(a*b) ise a*b - p tam olarak).
   __builtin_fma yerine kullanilir: x86'da FMA donanimi yok (qemu64). */
static void rf_split(double x, double *hi, double *lo) {
    double c = 134217729.0 * x;        /* 2^27 + 1 */
    double h = c - (c - x);
    *hi = h;
    *lo = x - h;
}

static double rf_prod_err(double a, double b, double p) {
    double ah, al, bh, bl;
    rf_split(a, &ah, &al);
    rf_split(b, &bh, &bl);
    return ((ah * bh - p) + ah * bl + al * bh) + al * bl;
}

typedef struct { double h, l; } DD;

static DD dd_mul(DD a, DD b) {
    double p = a.h * b.h;
    double e = rf_prod_err(a.h, b.h, p) + (a.h * b.l + a.l * b.h);
    DD r;
    r.h = p + e;
    r.l = e - (r.h - p);
    return r;
}

double pow(double x, double y) {
    if (y == 0.0) return 1.0;
    if (x == 1.0) return 1.0;
    if (rf_isnan(x) || rf_isnan(y)) return x + y;
    if (y == (double)(long)y && y <= 9.0e15 && y >= -9.0e15) {
        long n = (long)y;
        unsigned long m = n < 0 ? 0UL - (unsigned long)n : (unsigned long)n;
        DD acc = {1.0, 0.0};
        DD base = {x, 0.0};
        while (m) {
            if (m & 1) acc = dd_mul(acc, base);
            m >>= 1;
            if (m) base = dd_mul(base, base);
        }
        if (n < 0) {
            double q = 1.0 / acc.h;
            double pq = acc.h * q;
            double res = ((1.0 - pq) - rf_prod_err(acc.h, q, pq)) - acc.l * q;
            return q + q * res;
        }
        return acc.h + acc.l;
    }
    if (x == 0.0) return y < 0 ? RF_INF : 0.0;
    if (x < 0) return RF_NAN;          /* tam olmayan us, negatif taban */
    if (rf_isinf(x) || rf_isinf(y)) return exp(y * log(x));
    return exp(y * log(x));
}
