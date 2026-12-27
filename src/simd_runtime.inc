/* ------------------------------------------------------------------ */
/* SIMD (AVX2) vectors: rapidc_simd_<tip>_<islem>                      */
/* ------------------------------------------------------------------ */
#if defined(__x86_64__)
typedef double   sm_v4d  __attribute__((vector_size(32)));
typedef float    sm_v8f  __attribute__((vector_size(32)));
typedef int      sm_v8i  __attribute__((vector_size(32)));
typedef unsigned sm_v8u  __attribute__((vector_size(32)));
typedef long long sm_v4l __attribute__((vector_size(32)));
typedef unsigned char sm_v32b __attribute__((vector_size(32)));
typedef double   sm_v8d  __attribute__((vector_size(64)));
typedef long long sm_v8l __attribute__((vector_size(64)));

static double sm_sqrt_d(double x) { double r; __asm__("sqrtsd %1, %0" : "=x"(r) : "x"(x)); return r; }
static float  sm_sqrt_s(float x)  { float r;  __asm__("sqrtss %1, %0" : "=x"(r) : "x"(x)); return r; }

#define SM_BIN(TN, T, FN, OP) T rapidc_simd_##TN##_##FN(T a, T b) { return a OP b; }
#define SM_CMP(TN, T, M, FN, OP) M rapidc_simd_##TN##_##FN(T a, T b) { return (M)(a OP b); }
#define SM_UN(TN, T, FN, EXPR) T rapidc_simd_##TN##_##FN(T a) { T r; for (int i = 0; i < (int)(sizeof(T)/sizeof(a[0])); i++) { T##_lane_t; (void)0; } return r; }

/* f64x4 */
SM_BIN(f64x4, sm_v4d, add, +) SM_BIN(f64x4, sm_v4d, sub, -)
SM_BIN(f64x4, sm_v4d, mul, *) SM_BIN(f64x4, sm_v4d, div, /)
SM_CMP(f64x4, sm_v4d, sm_v4l, eq, ==) SM_CMP(f64x4, sm_v4d, sm_v4l, ne, !=)
SM_CMP(f64x4, sm_v4d, sm_v4l, lt, <)  SM_CMP(f64x4, sm_v4d, sm_v4l, le, <=)
SM_CMP(f64x4, sm_v4d, sm_v4l, gt, >)  SM_CMP(f64x4, sm_v4d, sm_v4l, ge, >=)
sm_v4d rapidc_simd_f64x4_neg(sm_v4d a) { return -a; }
sm_v4d rapidc_simd_f64x4_load(const double *p) { sm_v4d r; __builtin_memcpy(&r, p, 32); return r; }
void rapidc_simd_f64x4_store(double *p, sm_v4d v) { __builtin_memcpy(p, &v, 32); }
sm_v4d rapidc_simd_f64x4_zero(void) { sm_v4d r; for (int i = 0; i < 4; i++) r[i] = 0.0; return r; }
sm_v4d rapidc_simd_f64x4_splat(double x) { sm_v4d r; for (int i = 0; i < 4; i++) r[i] = x; return r; }
sm_v4d rapidc_simd_f64x4_set(double a, double b, double c, double d) { sm_v4d r = {a, b, c, d}; return r; }
double rapidc_simd_f64x4_get(sm_v4d a, long long i) { return a[(int)(i & 3)]; }
sm_v4d rapidc_simd_f64x4_put(sm_v4d a, long long i, double x) { a[(int)(i & 3)] = x; return a; }
double rapidc_simd_f64x4_sum(sm_v4d a) { double s = 0.0; for (int i = 0; i < 4; i++) s += a[i]; return s; }
sm_v4d rapidc_simd_f64x4_min(sm_v4d a, sm_v4d b) { sm_v4d r; for (int i = 0; i < 4; i++) r[i] = a[i] < b[i] ? a[i] : b[i]; return r; }
sm_v4d rapidc_simd_f64x4_max(sm_v4d a, sm_v4d b) { sm_v4d r; for (int i = 0; i < 4; i++) r[i] = a[i] > b[i] ? a[i] : b[i]; return r; }
sm_v4d rapidc_simd_f64x4_sqrt(sm_v4d a) { sm_v4d r; for (int i = 0; i < 4; i++) r[i] = sm_sqrt_d(a[i]); return r; }
sm_v4d rapidc_simd_f64x4_abs(sm_v4d a) { sm_v4d r; for (int i = 0; i < 4; i++) r[i] = a[i] < 0.0 ? -a[i] : a[i]; return r; }
sm_v4d rapidc_simd_f64x4_fma_muladd(sm_v4d a, sm_v4d b, sm_v4d c) { sm_v4d r; for (int i = 0; i < 4; i++) r[i] = a[i] * b[i] + c[i]; return r; }
sm_v4d rapidc_simd_f64x4_fma_mulsub(sm_v4d a, sm_v4d b, sm_v4d c) { sm_v4d r; for (int i = 0; i < 4; i++) r[i] = a[i] * b[i] - c[i]; return r; }
sm_v8f rapidc_simd_f64x4_converttof32(sm_v4d a) { sm_v8f r; r[0] = (float)a[0]; r[1] = (float)a[1]; r[2] = (float)a[2]; r[3] = (float)a[3]; r[4] = r[5] = r[6] = r[7] = 0.0f; return r; }
sm_v4d rapidc_simd_f64x4_select(sm_v4l m, sm_v4d a, sm_v4d b) { sm_v4l am, bm; __builtin_memcpy(&am, &a, 32); __builtin_memcpy(&bm, &b, 32); sm_v4l rm = (m & am) | (~m & bm); sm_v4d r; __builtin_memcpy(&r, &rm, 32); return r; }

/* f32x8 */
SM_BIN(f32x8, sm_v8f, add, +) SM_BIN(f32x8, sm_v8f, sub, -)
SM_BIN(f32x8, sm_v8f, mul, *) SM_BIN(f32x8, sm_v8f, div, /)
SM_CMP(f32x8, sm_v8f, sm_v8i, eq, ==) SM_CMP(f32x8, sm_v8f, sm_v8i, ne, !=)
SM_CMP(f32x8, sm_v8f, sm_v8i, lt, <)  SM_CMP(f32x8, sm_v8f, sm_v8i, le, <=)
SM_CMP(f32x8, sm_v8f, sm_v8i, gt, >)  SM_CMP(f32x8, sm_v8f, sm_v8i, ge, >=)
sm_v8f rapidc_simd_f32x8_neg(sm_v8f a) { return -a; }
sm_v8f rapidc_simd_f32x8_load(const float *p) { sm_v8f r; __builtin_memcpy(&r, p, 32); return r; }
void rapidc_simd_f32x8_store(float *p, sm_v8f v) { __builtin_memcpy(p, &v, 32); }
sm_v8f rapidc_simd_f32x8_zero(void) { sm_v8f r; for (int i = 0; i < 8; i++) r[i] = 0.0f; return r; }
sm_v8f rapidc_simd_f32x8_splat(float x) { sm_v8f r; for (int i = 0; i < 8; i++) r[i] = x; return r; }
sm_v8f rapidc_simd_f32x8_set(float a0, float a1, float a2, float a3, float a4, float a5, float a6, float a7) { sm_v8f r; r[0]=a0;r[1]=a1;r[2]=a2;r[3]=a3;r[4]=a4;r[5]=a5;r[6]=a6;r[7]=a7; return r; }
double rapidc_simd_f32x8_get(sm_v8f a, long long i) { return (double)a[(int)(i & 7)]; }
sm_v8f rapidc_simd_f32x8_put(sm_v8f a, long long i, float x) { a[(int)(i & 7)] = x; return a; }
double rapidc_simd_f32x8_sum(sm_v8f a) { double s = 0.0; for (int i = 0; i < 8; i++) s += (double)a[i]; return s; }
sm_v8f rapidc_simd_f32x8_min(sm_v8f a, sm_v8f b) { sm_v8f r; for (int i = 0; i < 8; i++) r[i] = a[i] < b[i] ? a[i] : b[i]; return r; }
sm_v8f rapidc_simd_f32x8_max(sm_v8f a, sm_v8f b) { sm_v8f r; for (int i = 0; i < 8; i++) r[i] = a[i] > b[i] ? a[i] : b[i]; return r; }
sm_v8f rapidc_simd_f32x8_sqrt(sm_v8f a) { sm_v8f r; for (int i = 0; i < 8; i++) r[i] = sm_sqrt_s(a[i]); return r; }
sm_v8f rapidc_simd_f32x8_abs(sm_v8f a) { sm_v8f r; for (int i = 0; i < 8; i++) r[i] = a[i] < 0.0f ? -a[i] : a[i]; return r; }
sm_v8f rapidc_simd_f32x8_fma_muladd(sm_v8f a, sm_v8f b, sm_v8f c) { sm_v8f r; for (int i = 0; i < 8; i++) r[i] = a[i] * b[i] + c[i]; return r; }
sm_v8f rapidc_simd_f32x8_fma_mulsub(sm_v8f a, sm_v8f b, sm_v8f c) { sm_v8f r; for (int i = 0; i < 8; i++) r[i] = a[i] * b[i] - c[i]; return r; }
sm_v4d rapidc_simd_f32x8_converttof64(sm_v8f a) { sm_v4d r; for (int i = 0; i < 4; i++) r[i] = (double)a[i]; return r; }
sm_v8f rapidc_simd_f32x8_select(sm_v8i m, sm_v8f a, sm_v8f b) { sm_v8i am, bm; __builtin_memcpy(&am, &a, 32); __builtin_memcpy(&bm, &b, 32); sm_v8i rm = (m & am) | (~m & bm); sm_v8f r; __builtin_memcpy(&r, &rm, 32); return r; }

/* i32x8 */
SM_BIN(i32x8, sm_v8i, add, +) SM_BIN(i32x8, sm_v8i, sub, -) SM_BIN(i32x8, sm_v8i, mul, *)
SM_BIN(i32x8, sm_v8i, and, &) SM_BIN(i32x8, sm_v8i, or, |) SM_BIN(i32x8, sm_v8i, xor, ^)
SM_CMP(i32x8, sm_v8i, sm_v8i, eq, ==) SM_CMP(i32x8, sm_v8i, sm_v8i, ne, !=)
SM_CMP(i32x8, sm_v8i, sm_v8i, lt, <)  SM_CMP(i32x8, sm_v8i, sm_v8i, le, <=)
SM_CMP(i32x8, sm_v8i, sm_v8i, gt, >)  SM_CMP(i32x8, sm_v8i, sm_v8i, ge, >=)
sm_v8i rapidc_simd_i32x8_neg(sm_v8i a) { return -a; }
sm_v8i rapidc_simd_i32x8_load(const int *p) { sm_v8i r; __builtin_memcpy(&r, p, 32); return r; }
void rapidc_simd_i32x8_store(int *p, sm_v8i v) { __builtin_memcpy(p, &v, 32); }
sm_v8i rapidc_simd_i32x8_zero(void) { sm_v8i r; for (int i = 0; i < 8; i++) r[i] = 0; return r; }
sm_v8i rapidc_simd_i32x8_splat(long long x) { sm_v8i r; for (int i = 0; i < 8; i++) r[i] = (int)x; return r; }
long long rapidc_simd_i32x8_get(sm_v8i a, long long i) { return (long long)a[(int)(i & 7)]; }
sm_v8i rapidc_simd_i32x8_put(sm_v8i a, long long i, long long x) { a[(int)(i & 7)] = (int)x; return a; }
long long rapidc_simd_i32x8_sum(sm_v8i a) { long long s = 0; for (int i = 0; i < 8; i++) s += a[i]; return s; }
sm_v8i rapidc_simd_i32x8_min(sm_v8i a, sm_v8i b) { sm_v8i r; for (int i = 0; i < 8; i++) r[i] = a[i] < b[i] ? a[i] : b[i]; return r; }
sm_v8i rapidc_simd_i32x8_max(sm_v8i a, sm_v8i b) { sm_v8i r; for (int i = 0; i < 8; i++) r[i] = a[i] > b[i] ? a[i] : b[i]; return r; }
sm_v8i rapidc_simd_i32x8_abs(sm_v8i a) { sm_v8i r; for (int i = 0; i < 8; i++) r[i] = a[i] < 0 ? -a[i] : a[i]; return r; }
sm_v4d rapidc_simd_i32x8_converttof64(sm_v8i a) { sm_v4d r; for (int i = 0; i < 4; i++) r[i] = (double)a[i]; return r; }
sm_v8i rapidc_simd_i32x8_select(sm_v8i m, sm_v8i a, sm_v8i b) { return (m & a) | (~m & b); }
#define SM_SHIFT(TN, T) \
    T rapidc_simd_##TN##_shl(T a, T b) { T r; for (int i = 0; i < (int)(sizeof(T)/sizeof(a[0])); i++) r[i] = (T##_dummy)0, 0; return r; }
/* shifts: vector-vector and vector-scalar */
#define SM_SHIFT_BIN(TN, T, FV, FN, OP) T rapidc_simd_##TN##_##FN(T a, T b) { T r; for (int i = 0; i < (int)(sizeof(T)/sizeof(a[0])); i++) r[i] = a[i] OP b[i]; return r; }
#define SM_SHIFT_SC(TN, T, EL, FN, OP) T rapidc_simd_##TN##_##FN##s(T a, long long n) { T r; for (int i = 0; i < (int)(sizeof(T)/sizeof(a[0])); i++) r[i] = (EL)((unsigned long long)a[i] OP (unsigned long long)(n & (sizeof(EL)*8-1))); return r; }
SM_SHIFT_BIN(i32x8, sm_v8i, int, shl, <<) SM_SHIFT_BIN(i32x8, sm_v8i, int, shr, >>);
SM_SHIFT_SC(i32x8, sm_v8i, int, shl, <<) SM_SHIFT_SC(i32x8, sm_v8i, int, shr, >>);

/* i64x4 */
SM_BIN(i64x4, sm_v4l, add, +) SM_BIN(i64x4, sm_v4l, sub, -) SM_BIN(i64x4, sm_v4l, mul, *)
SM_BIN(i64x4, sm_v4l, and, &) SM_BIN(i64x4, sm_v4l, or, |) SM_BIN(i64x4, sm_v4l, xor, ^)
SM_CMP(i64x4, sm_v4l, sm_v4l, eq, ==) SM_CMP(i64x4, sm_v4l, sm_v4l, ne, !=)
SM_CMP(i64x4, sm_v4l, sm_v4l, lt, <)  SM_CMP(i64x4, sm_v4l, sm_v4l, le, <=)
SM_CMP(i64x4, sm_v4l, sm_v4l, gt, >)  SM_CMP(i64x4, sm_v4l, sm_v4l, ge, >=)
sm_v4l rapidc_simd_i64x4_neg(sm_v4l a) { return -a; }
sm_v4l rapidc_simd_i64x4_load(const long long *p) { sm_v4l r; __builtin_memcpy(&r, p, 32); return r; }
void rapidc_simd_i64x4_store(long long *p, sm_v4l v) { __builtin_memcpy(p, &v, 32); }
sm_v4l rapidc_simd_i64x4_zero(void) { sm_v4l r; for (int i = 0; i < 4; i++) r[i] = 0; return r; }
sm_v4l rapidc_simd_i64x4_splat(long long x) { sm_v4l r; for (int i = 0; i < 4; i++) r[i] = x; return r; }
long long rapidc_simd_i64x4_get(sm_v4l a, long long i) { return a[(int)(i & 3)]; }
sm_v4l rapidc_simd_i64x4_put(sm_v4l a, long long i, long long x) { a[(int)(i & 3)] = x; return a; }
long long rapidc_simd_i64x4_sum(sm_v4l a) { long long s = 0; for (int i = 0; i < 4; i++) s += a[i]; return s; }
sm_v4l rapidc_simd_i64x4_min(sm_v4l a, sm_v4l b) { sm_v4l r; for (int i = 0; i < 4; i++) r[i] = a[i] < b[i] ? a[i] : b[i]; return r; }
sm_v4l rapidc_simd_i64x4_max(sm_v4l a, sm_v4l b) { sm_v4l r; for (int i = 0; i < 4; i++) r[i] = a[i] > b[i] ? a[i] : b[i]; return r; }
sm_v4l rapidc_simd_i64x4_abs(sm_v4l a) { sm_v4l r; for (int i = 0; i < 4; i++) r[i] = a[i] < 0 ? -a[i] : a[i]; return r; }
sm_v4l rapidc_simd_i64x4_select(sm_v4l m, sm_v4l a, sm_v4l b) { return (m & a) | (~m & b); }
SM_SHIFT_BIN(i64x4, sm_v4l, long long, shl, <<) SM_SHIFT_BIN(i64x4, sm_v4l, long long, shr, >>);
SM_SHIFT_SC(i64x4, sm_v4l, long long, shl, <<) SM_SHIFT_SC(i64x4, sm_v4l, long long, shr, >>);

/* u32x8 (8 x i32, unsigned islemler) */
SM_BIN(u32x8, sm_v8u, add, +) SM_BIN(u32x8, sm_v8u, sub, -) SM_BIN(u32x8, sm_v8u, mul, *)
SM_BIN(u32x8, sm_v8u, and, &) SM_BIN(u32x8, sm_v8u, or, |) SM_BIN(u32x8, sm_v8u, xor, ^)
SM_CMP(u32x8, sm_v8u, sm_v8i, eq, ==) SM_CMP(u32x8, sm_v8u, sm_v8i, ne, !=)
SM_CMP(u32x8, sm_v8u, sm_v8i, lt, <)  SM_CMP(u32x8, sm_v8u, sm_v8i, le, <=)
SM_CMP(u32x8, sm_v8u, sm_v8i, gt, >)  SM_CMP(u32x8, sm_v8u, sm_v8i, ge, >=)
sm_v8u rapidc_simd_u32x8_neg(sm_v8u a) { sm_v8u z = {0,0,0,0,0,0,0,0}; return z - a; }
sm_v8u rapidc_simd_u32x8_load(const unsigned *p) { sm_v8u r; __builtin_memcpy(&r, p, 32); return r; }
void rapidc_simd_u32x8_store(unsigned *p, sm_v8u v) { __builtin_memcpy(p, &v, 32); }
sm_v8u rapidc_simd_u32x8_zero(void) { sm_v8u r; for (int i = 0; i < 8; i++) r[i] = 0; return r; }
sm_v8u rapidc_simd_u32x8_splat(long long x) { sm_v8u r; for (int i = 0; i < 8; i++) r[i] = (unsigned)x; return r; }
long long rapidc_simd_u32x8_get(sm_v8u a, long long i) { return (long long)a[(int)(i & 7)]; }
sm_v8u rapidc_simd_u32x8_put(sm_v8u a, long long i, long long x) { a[(int)(i & 7)] = (unsigned)x; return a; }
long long rapidc_simd_u32x8_sum(sm_v8u a) { unsigned long long s = 0; for (int i = 0; i < 8; i++) s += a[i]; return (long long)s; }
sm_v8u rapidc_simd_u32x8_min(sm_v8u a, sm_v8u b) { sm_v8u r; for (int i = 0; i < 8; i++) r[i] = a[i] < b[i] ? a[i] : b[i]; return r; }
sm_v8u rapidc_simd_u32x8_max(sm_v8u a, sm_v8u b) { sm_v8u r; for (int i = 0; i < 8; i++) r[i] = a[i] > b[i] ? a[i] : b[i]; return r; }
sm_v8i rapidc_simd_u32x8_select(sm_v8i m, sm_v8u a, sm_v8u b) { sm_v8i am, bm; __builtin_memcpy(&am, &a, 32); __builtin_memcpy(&bm, &b, 32); sm_v8i rm = (m & am) | (~m & bm); sm_v8u r; __builtin_memcpy(&r, &rm, 32); return (sm_v8i)r; }
SM_SHIFT_BIN(u32x8, sm_v8u, unsigned, shl, <<) SM_SHIFT_BIN(u32x8, sm_v8u, unsigned, shr, >>);
SM_SHIFT_SC(u32x8, sm_v8u, unsigned, shl, <<) SM_SHIFT_SC(u32x8, sm_v8u, unsigned, shr, >>);

/* u8x32 */
SM_BIN(u8x32, sm_v32b, add, +) SM_BIN(u8x32, sm_v32b, sub, -)
SM_BIN(u8x32, sm_v32b, and, &) SM_BIN(u8x32, sm_v32b, or, |) SM_BIN(u8x32, sm_v32b, xor, ^)
SM_CMP(u8x32, sm_v32b, sm_v32b, eq, ==) SM_CMP(u8x32, sm_v32b, sm_v32b, ne, !=)
SM_CMP(u8x32, sm_v32b, sm_v32b, lt, <)  SM_CMP(u8x32, sm_v32b, sm_v32b, le, <=)
SM_CMP(u8x32, sm_v32b, sm_v32b, gt, >)  SM_CMP(u8x32, sm_v32b, sm_v32b, ge, >=)
sm_v32b rapidc_simd_u8x32_load(const unsigned char *p) { sm_v32b r; __builtin_memcpy(&r, p, 32); return r; }
void rapidc_simd_u8x32_store(unsigned char *p, sm_v32b v) { __builtin_memcpy(p, &v, 32); }
sm_v32b rapidc_simd_u8x32_zero(void) { sm_v32b r; for (int i = 0; i < 32; i++) r[i] = 0; return r; }
sm_v32b rapidc_simd_u8x32_splat(long long x) { sm_v32b r; for (int i = 0; i < 32; i++) r[i] = (unsigned char)x; return r; }
long long rapidc_simd_u8x32_get(sm_v32b a, long long i) { return (long long)a[(int)(i & 31)]; }
sm_v32b rapidc_simd_u8x32_put(sm_v32b a, long long i, long long x) { a[(int)(i & 31)] = (unsigned char)x; return a; }
long long rapidc_simd_u8x32_sum(sm_v32b a) { long long s = 0; for (int i = 0; i < 32; i++) s += a[i]; return s; }
sm_v32b rapidc_simd_u8x32_min(sm_v32b a, sm_v32b b) { sm_v32b r; for (int i = 0; i < 32; i++) r[i] = a[i] < b[i] ? a[i] : b[i]; return r; }
sm_v32b rapidc_simd_u8x32_max(sm_v32b a, sm_v32b b) { sm_v32b r; for (int i = 0; i < 32; i++) r[i] = a[i] > b[i] ? a[i] : b[i]; return r; }
sm_v32b rapidc_simd_u8x32_select(sm_v32b m, sm_v32b a, sm_v32b b) { return (m & a) | (~m & b); }

static long long sm_cpuid_bit(long long leaf, long long sub, long long bit) {
    unsigned a = (unsigned)leaf, b = 0, c = 0, d = 0;
    __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "=c"(c), "=d"(d) : "c"((unsigned)sub));
    (void)d;
    unsigned val = (leaf == 7) ? b : c;
    return (long long)((val >> bit) & 1u);
}
long long rapidc_simd_has_avx2(void) { return sm_cpuid_bit(7, 0, 5); }
long long rapidc_simd_has_fma(void) { return sm_cpuid_bit(1, 0, 12); }
/* f64x8 (AVX-512, 8 x double) */
sm_v8d rapidc_simd_f64x8_add(sm_v8d a, sm_v8d b) { return a + b; }
sm_v8d rapidc_simd_f64x8_sub(sm_v8d a, sm_v8d b) { return a - b; }
sm_v8d rapidc_simd_f64x8_mul(sm_v8d a, sm_v8d b) { return a * b; }
sm_v8d rapidc_simd_f64x8_div(sm_v8d a, sm_v8d b) { return a / b; }
sm_v8d rapidc_simd_f64x8_neg(sm_v8d a) { return -a; }
sm_v8l rapidc_simd_f64x8_eq(sm_v8d a, sm_v8d b) { return (sm_v8l)(a == b); }
sm_v8l rapidc_simd_f64x8_ne(sm_v8d a, sm_v8d b) { return (sm_v8l)(a != b); }
sm_v8l rapidc_simd_f64x8_lt(sm_v8d a, sm_v8d b) { return (sm_v8l)(a < b); }
sm_v8l rapidc_simd_f64x8_le(sm_v8d a, sm_v8d b) { return (sm_v8l)(a <= b); }
sm_v8l rapidc_simd_f64x8_gt(sm_v8d a, sm_v8d b) { return (sm_v8l)(a > b); }
sm_v8l rapidc_simd_f64x8_ge(sm_v8d a, sm_v8d b) { return (sm_v8l)(a >= b); }
sm_v8d rapidc_simd_f64x8_load(const double *p) { sm_v8d r; __builtin_memcpy(&r, p, 64); return r; }
void rapidc_simd_f64x8_store(double *p, sm_v8d v) { __builtin_memcpy(p, &v, 64); }
sm_v8d rapidc_simd_f64x8_zero(void) { sm_v8d r; for (int i = 0; i < 8; i++) r[i] = 0.0; return r; }
sm_v8d rapidc_simd_f64x8_splat(double x) { sm_v8d r; for (int i = 0; i < 8; i++) r[i] = x; return r; }
double rapidc_simd_f64x8_get(sm_v8d a, long long i) { return a[(int)(i & 7)]; }
sm_v8d rapidc_simd_f64x8_put(sm_v8d a, long long i, double x) { a[(int)(i & 7)] = x; return a; }
double rapidc_simd_f64x8_sum(sm_v8d a) { double s = 0.0; for (int i = 0; i < 8; i++) s += a[i]; return s; }
sm_v8d rapidc_simd_f64x8_min(sm_v8d a, sm_v8d b) { sm_v8d r; for (int i = 0; i < 8; i++) r[i] = a[i] < b[i] ? a[i] : b[i]; return r; }
sm_v8d rapidc_simd_f64x8_max(sm_v8d a, sm_v8d b) { sm_v8d r; for (int i = 0; i < 8; i++) r[i] = a[i] > b[i] ? a[i] : b[i]; return r; }
sm_v8d rapidc_simd_f64x8_sqrt(sm_v8d a) { sm_v8d r; for (int i = 0; i < 8; i++) r[i] = sm_sqrt_d(a[i]); return r; }
sm_v8d rapidc_simd_f64x8_abs(sm_v8d a) { sm_v8d r; for (int i = 0; i < 8; i++) r[i] = a[i] < 0.0 ? -a[i] : a[i]; return r; }
sm_v8d rapidc_simd_f64x8_fma_muladd(sm_v8d a, sm_v8d b, sm_v8d c) { sm_v8d r; for (int i = 0; i < 8; i++) r[i] = a[i] * b[i] + c[i]; return r; }
sm_v8d rapidc_simd_f64x8_fma_mulsub(sm_v8d a, sm_v8d b, sm_v8d c) { sm_v8d r; for (int i = 0; i < 8; i++) r[i] = a[i] * b[i] - c[i]; return r; }
sm_v8d rapidc_simd_f64x8_select(sm_v8l m, sm_v8d a, sm_v8d b) { sm_v8l am, bm; __builtin_memcpy(&am, &a, 64); __builtin_memcpy(&bm, &b, 64); sm_v8l rm = (m & am) | (~m & bm); sm_v8d r; __builtin_memcpy(&r, &rm, 64); return r; }

/* i64x8 (mask) */
sm_v8l rapidc_simd_i64x8_and(sm_v8l a, sm_v8l b) { return a & b; }
sm_v8l rapidc_simd_i64x8_or(sm_v8l a, sm_v8l b) { return a | b; }
sm_v8l rapidc_simd_i64x8_xor(sm_v8l a, sm_v8l b) { return a ^ b; }
sm_v8l rapidc_simd_i64x8_not(sm_v8l a) { return ~a; }

#endif
