/* rapidc runtime support: tiny helpers that are simplest to implement in C
   and link into every compiled program, rather than emitting inline QBE IL
   for them (M5: string concatenation via '+'). */
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "platform.h"
#ifndef _WIN32
#include <unistd.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <pthread.h>
#endif
#include <math.h>
#include <time.h>
#include <stdio.h>

/* M66 registry is shared by every thread; one global spinlock keeps the
   allocator/registry data structures consistent. */
static volatile int g_rc_lk = 0;
static void rc_lock(void) {
    while (__atomic_test_and_set(&g_rc_lk, __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(&g_rc_lk, __ATOMIC_RELAXED)) { }
    }
}
static void rc_unlock(void) { __atomic_clear(&g_rc_lk, __ATOMIC_RELEASE); }

/* ---- M66: bellek guvenligi kayit defteri --------------------------------
   Bu runtime'a ait butun heap bloklari (alloc, list, string, slice...) burada
   izlenir. Dereference/index/free noktalarinda blok canli mi ve istenen aralik
   blogun icinde mi diye bakilir; hata olursa bellek bozulmadan once temiz bir
   calisma zamani hatasi verilir. Serbest birakilan bloklar sinirli bir
   karantinada tutulur (boyut/sayi ust siniri asilinca en eskiler gercekten
   serbest birakilir); boylece uzun suren programlarda bellek buysumesi
   engellenir, yakin zamanli erisimlerde UAF/double-free tespiti korunur.
   Program sonunda (ve main donusunde) tum bloklar deterministik olarak
   serbest birakilir. */
typedef struct { void *base; size_t size; int live; int viewed; int freed_mem; unsigned gen; int rawtag; } RcBlock;
static RcBlock *g_rc_blocks;

/* Sinirli karantina: yakin zamanda gercek olarak serbest birakilan bloklarin
   taban/adres araligi kucuk bir halka tamponunda tutulur. Boylece eski
   isaretciyle erisim/ikinci free, karantinadan cikip kayittan silindikten
   sonra da (halka dolmadikca) UAF/double-free olarak yakalanir. */
#define RC_TOMB_N 65536u
static struct { void *base; size_t size; unsigned gen; } g_rc_tombs[RC_TOMB_N];
static size_t g_rc_tomb_next = 0;
static void rc_tomb_add(void *base, size_t size, unsigned gen) {
    if (!base) return;
    g_rc_tombs[g_rc_tomb_next].base = base;
    g_rc_tombs[g_rc_tomb_next].size = size;
    g_rc_tombs[g_rc_tomb_next].gen = gen;
    g_rc_tomb_next = (g_rc_tomb_next + 1) % RC_TOMB_N;
}
static int rc_tomb_contains(rc_u64 addr, size_t width) {
    for (size_t i = 0; i < RC_TOMB_N; i++) {
        rc_u64 b = (rc_u64)g_rc_tombs[i].base;
        size_t sz = g_rc_tombs[i].size;
        if (sz && addr >= b && addr - b < sz &&
            width > 0 && width <= sz - (addr - b)) return 1;
    }
    return 0;
}

/* M74: karantina kuyrugu kaldirildi; yalnizca compaction sayaci kaldi. */
#define RC_COMPACT_AFTER 65536u
static size_t g_rc_nreclaimed = 0;

/* M74: nesil etiketli bellek geri kazanimi tum dilin varsayilan bellek
   modelidir. Serbest birakilan bloklar karantinaya koyulmadan hemen
   serbest birakilir ve yeniden kullanilir; ham alloc/free isaretcileri ust
   16 bitte 16-bit nesil numarasi tasir. Yapisal bloklar (liste, string,
   dilim) etiketsiz isaretci tasir, ayni havuzdan hemen geri kazanilir ve
   canli/olu kayit+nesil denetimiyle korunur. */
#define RC_TAG_SHIFT 48
#define RC_ADDR_MASK 0x0000FFFFFFFFFFFFULL
static int g_reclaim_mode = 1;
static unsigned g_reclaim_gen = 0;
static unsigned rc_reclaim_next_gen_locked(void) {
    g_reclaim_gen = (g_reclaim_gen + 1u) & 0xFFFFu;
    if (g_reclaim_gen == 0) g_reclaim_gen = 1;
    return g_reclaim_gen;
}
void rapidc_set_reclaim(rc_i64 on) {
    /* M74: geriye uyum. Model daima etkindir; eski binary'lerin cagrisi
       etkisizdir. */
    (void)on;
}

/* M69: sicak aralik onbellegi. Gecerli son erisimin bulundugu blok/bolge
   [lo, hi) olarak tutulur; uretilen kod her isaretci indeksinde bu iki
   siniri satir ici karsilastirir. Serbest birakma, buyutme, kapsam
   degisimi ve yeni bolge kaydi bu onbellegi temizler. */
rc_i64 rapidc_hot_lo = 0;
rc_i64 rapidc_hot_nlo = 0; /* M70: -hot_lo; hizli denetimde sub yerine add (QBE neg uretmesin) */
rc_i64 rapidc_hot_hi = 0;
/* M69: genislige ozel gecerli baslangic sayilari: cnt_w = (hi - lo) - w + 1.
   Uretilen kod tek unsigned karsilastirma yapar: (addr - lo) < cnt_w.
   Bos onbellekte cnt = 0 oldugundan hicbir adres gecemez. */
rc_i64 rapidc_hot_cnt1 = 0, rapidc_hot_cnt2 = 0, rapidc_hot_cnt4 = 0, rapidc_hot_cnt8 = 0;
static void rc_hot_clear(void) {
    rapidc_hot_lo = 0;
    rapidc_hot_nlo = 0;
    rapidc_hot_hi = 0;
    rapidc_hot_cnt1 = rapidc_hot_cnt2 = rapidc_hot_cnt4 = rapidc_hot_cnt8 = 0;
}
static void rc_hot_set(rc_u64 lo, rc_u64 hi) {
    rapidc_hot_lo = (rc_i64)lo;
    rapidc_hot_nlo = -(rc_i64)lo;
    rapidc_hot_hi = (rc_i64)hi;
    rc_u64 span = hi > lo ? hi - lo : 0;
    rapidc_hot_cnt1 = (rc_i64)(span >= 1 ? span : 0);
    rapidc_hot_cnt2 = (rc_i64)(span >= 2 ? span - 1 : 0);
    rapidc_hot_cnt4 = (rc_i64)(span >= 4 ? span - 3 : 0);
    rapidc_hot_cnt8 = (rc_i64)(span >= 8 ? span - 7 : 0);
}
static size_t g_rc_nblocks, g_rc_capblocks;

typedef struct { rc_i64 addr; rc_i64 size; } RcRegion;
static RcRegion *g_rc_stack;
static size_t g_rc_nstack, g_rc_capstack;
static RcRegion *g_rc_static;
static size_t g_rc_nstatic, g_rc_capstatic;
static size_t *g_rc_scopes;
static size_t g_rc_nscopes, g_rc_capscopes;
static int g_rc_shutdown;

/* Hizli arama: blok tabani -> indeks (acik adresleme) ve adres -> blok
   (64 baytlik kova zincirleri). Bloklar karantinada kaldigi icin kayit
   silinmez; free yalniz live=0 yapar. */
typedef struct { rc_i64 block; rc_i64 slot; rc_i64 next; } RcSlotNode;
static rc_i64 *g_rc_basehash;
static size_t g_rc_basecap;
static rc_i64 *g_rc_slothead;
static size_t g_rc_slotcap;
static RcSlotNode *g_rc_slotnodes;
static size_t g_rc_nslotnodes, g_rc_capslotnodes;

static void rc_mem_error(const char *kind, const char *ctx);

static void rc_slot_resize(size_t nc) {
    rc_i64 *nh = (rc_i64 *)malloc(nc * sizeof(rc_i64));
    if (!nh) rc_mem_error("out of memory", NULL);
    for (size_t i = 0; i < nc; i++) nh[i] = -1;
    for (size_t i = 0; i < g_rc_nslotnodes; i++) {
        rc_i64 s = g_rc_slotnodes[i].slot;
        size_t h = (size_t)s & (nc - 1);
        g_rc_slotnodes[i].next = nh[h];
        nh[h] = (rc_i64)i;
    }
    free(g_rc_slothead);
    g_rc_slothead = nh;
    g_rc_slotcap = nc;
}

static void rc_slot_add_one(rc_i64 bi, rc_u64 s) {
    if (g_rc_slotcap == 0 || g_rc_nslotnodes + 1 > g_rc_slotcap * 2)
        rc_slot_resize(g_rc_slotcap ? g_rc_slotcap * 2 : 64);
    if (g_rc_nslotnodes == g_rc_capslotnodes) {
        size_t nc = g_rc_capslotnodes ? g_rc_capslotnodes * 2 : 64;
        RcSlotNode *nn = (RcSlotNode *)realloc(g_rc_slotnodes, nc * sizeof(RcSlotNode));
        if (!nn) rc_mem_error("out of memory", NULL);
        g_rc_slotnodes = nn; g_rc_capslotnodes = nc;
    }
    size_t h = (size_t)s & (g_rc_slotcap - 1);
    rc_i64 ni = (rc_i64)g_rc_nslotnodes++;
    g_rc_slotnodes[ni].block = bi;
    g_rc_slotnodes[ni].slot = (rc_i64)s;
    g_rc_slotnodes[ni].next = g_rc_slothead[h];
    g_rc_slothead[h] = ni;
}

static void rc_slot_add(rc_i64 bi) {
    rc_u64 base = (rc_u64)g_rc_blocks[bi].base;
    size_t size = g_rc_blocks[bi].size;
    rc_u64 s0 = base >> 12;
    rc_u64 s1 = (base + (size ? size - 1 : 0)) >> 12;
    for (rc_u64 s = s0; s <= s1; s++)
        rc_slot_add_one(bi, s);
}

/* Buyuyen bir blok icin yalnizca yeni kuyruk bolgelerini kapsama ekler. */
static void rc_slot_extend(rc_i64 bi, rc_u64 oldsize, rc_u64 newsize) {
    if (newsize <= oldsize) return;
    rc_u64 base = (rc_u64)g_rc_blocks[bi].base;
    rc_u64 s0 = (base + oldsize) >> 12;
    rc_u64 s1 = (base + newsize - 1) >> 12;
    for (rc_u64 s = s0; s <= s1; s++)
        rc_slot_add_one(bi, s);
}

static void rc_basehash_rebuild(void) {
    size_t nc = 64;
    while (nc < g_rc_nblocks * 4) nc *= 2;
    rc_i64 *nh = (rc_i64 *)malloc(nc * sizeof(rc_i64));
    if (!nh) rc_mem_error("out of memory", NULL);
    for (size_t i = 0; i < nc; i++) nh[i] = 0;
    for (rc_i64 k = 0; k < (rc_i64)g_rc_nblocks; k++) {
        size_t h = ((rc_u64)g_rc_blocks[k].base >> 4) & (nc - 1);
        while (nh[h] != 0) h = (h + 1) & (nc - 1);
        nh[h] = k + 1;
    }
    free(g_rc_basehash);
    g_rc_basehash = nh;
    g_rc_basecap = nc;
}

static void rc_block_register(rc_i64 bi) {
    if (g_rc_basecap == 0 || g_rc_nblocks * 2 > g_rc_basecap) {
        rc_basehash_rebuild();
    } else {
        size_t h = ((rc_u64)g_rc_blocks[bi].base >> 4) & (g_rc_basecap - 1);
        while (g_rc_basehash[h] != 0) h = (h + 1) & (g_rc_basecap - 1);
        g_rc_basehash[h] = bi + 1;
    }
    rc_slot_add(bi);
}

/* Ayni taban adresi birden fazla kayitta olabilir: realloc ile tasinan
   eski blok "olu" olarak kalir, libc o adresi yeni bir tahsiste yeniden
   kullanabilir. Bu yuzden canli kaydi tercih et; yalnizca canli yoksa olu
   kaydi dondur (boylece gercek cift serbest kalma hala yakalanir). */
static rc_i64 rc_find_base(void *p) {
    if (!p || !g_rc_basehash || g_rc_basecap == 0) return -1;
    size_t h = ((rc_u64)p >> 4) & (g_rc_basecap - 1);
    rc_i64 dead = -1;
    for (size_t n = 0; n < g_rc_basecap; n++) {
        rc_i64 v = g_rc_basehash[h];
        if (v == 0) break;
        rc_i64 bi = v - 1;
        if (g_rc_blocks[bi].base == p) {
            if (g_rc_blocks[bi].live) return bi;
            if (dead < 0) dead = bi;
        }
        h = (h + 1) & (g_rc_basecap - 1);
    }
    return dead;
}

static rc_i64 rc_find_containing_any(rc_u64 addr) {
    if (!addr || !g_rc_slotcap) return -1;
    size_t h = (size_t)(addr >> 12) & (g_rc_slotcap - 1);
    rc_i64 dead = -1;
    for (rc_i64 ni = g_rc_slothead[h]; ni != -1; ni = g_rc_slotnodes[ni].next) {
        rc_i64 bi = g_rc_slotnodes[ni].block;
        rc_u64 b = (rc_u64)g_rc_blocks[bi].base;
        if (addr >= b && addr - b < g_rc_blocks[bi].size) {
            if (g_rc_blocks[bi].live) return bi;
            if (dead < 0) dead = bi;
        }
    }
    return dead;
}

static void rc_mem_error(const char *kind, const char *ctx) {
    fflush(stdout);
    fprintf(stderr, "rapidc: runtime error: %s", kind);
    if (ctx) fprintf(stderr, " in %s", ctx);
    fprintf(stderr, "\n");
    fflush(stderr);
    _exit(1);
}

static rc_i64 rc_block_append(void *p, size_t n) {
    if (g_rc_nblocks == g_rc_capblocks) {
        size_t nc = g_rc_capblocks ? g_rc_capblocks * 2 : 64;
        RcBlock *nb = (RcBlock *)realloc(g_rc_blocks, nc * sizeof(RcBlock));
        if (!nb) rc_mem_error("out of memory", NULL);
        g_rc_blocks = nb;
        g_rc_capblocks = nc;
    }
    rc_i64 bi = (rc_i64)g_rc_nblocks++;
    g_rc_blocks[bi].base = p;
    g_rc_blocks[bi].size = n;
    g_rc_blocks[bi].live = 1;
    g_rc_blocks[bi].viewed = 0;
    g_rc_blocks[bi].freed_mem = 0;
    g_rc_blocks[bi].gen = 0;
    g_rc_blocks[bi].rawtag = 0;
    rc_block_register(bi);
    return bi;
}

#define RAPIDC_ALLOC_MAGIC ((rc_i64)0x5241504944424C4BLL)
static int rc_alloc_magic_ok(void *p, size_t n) {
    if (!p) return 0;
    if (n == 0) n = 1;
    return *(rc_i64 *)((char *)p + n) == RAPIDC_ALLOC_MAGIC;
}
static void *rc_reclaim_alloc_unlocked(size_t n);
/* M74: yapisal bloklar (liste, string, dilim) da ayni hemen geri kazanilan
   havuzdan alinir; isaretcileri etiketsizdir (rawtag=0). */
static void *rc_alloc_unlocked(size_t n) {
    void *p = rc_reclaim_alloc_unlocked(n);
    rc_i64 bi = rc_find_base(p);
    if (bi >= 0) g_rc_blocks[bi].rawtag = 0;
    return p;
}

static void *rc_alloc(size_t n) {
    rc_lock();
    void *p = rc_alloc_unlocked(n);
    rc_unlock();
    return p;
}

/* Odenmis blok kayitlarini kayittan dusurur, canli bloklari yeni
   indekslere tasir, hash/kova tablolarini bu kalan bloklardan yeniden kurar.
   Boylece kayit defteri toplam tahsis sayisiyla degil, canli blok
   sayisiyla sinirlanir. */
static void rc_compact_locked(void) {
    if (g_rc_nreclaimed == 0 || !g_rc_blocks) return;
    size_t keep = 0;
    for (size_t i = 0; i < g_rc_nblocks; i++) {
        RcBlock *b = &g_rc_blocks[i];
        if (b->live || !b->freed_mem) keep++;
    }
    RcBlock *nb = (RcBlock *)malloc((keep ? keep : 1) * sizeof(RcBlock));
    rc_i64 *map = (rc_i64 *)malloc((g_rc_nblocks ? g_rc_nblocks : 1) * sizeof(rc_i64));
    if (!nb || !map) {
        free(nb); free(map);
        rc_mem_error("out of memory", NULL);
    }
    size_t k = 0;
    for (size_t i = 0; i < g_rc_nblocks; i++) {
        RcBlock *b = &g_rc_blocks[i];
        if (b->live || !b->freed_mem) {
            nb[k] = *b;
            map[i] = (rc_i64)k++;
        } else {
            rc_tomb_add(b->base, b->size, b->gen);
            map[i] = -1;
        }
    }
    free(g_rc_blocks);
    g_rc_blocks = nb;
    g_rc_nblocks = keep;
    g_rc_capblocks = keep ? keep : 1;

    free(g_rc_basehash); g_rc_basehash = NULL; g_rc_basecap = 0;
    rc_basehash_rebuild();
    free(g_rc_slothead); g_rc_slothead = NULL; g_rc_slotcap = 0;
    free(g_rc_slotnodes); g_rc_slotnodes = NULL;
    g_rc_nslotnodes = g_rc_capslotnodes = 0;
    for (size_t i = 0; i < g_rc_nblocks; i++) rc_slot_add((rc_i64)i);
    g_rc_nreclaimed = 0;
    free(map);
}

/* M74: karantina kaldirildi; tum bloklar hemen geri kazanilir. Eski
   isaretciyle erisim/ikinci free, canli/olu kayit ve nesil denetimiyle
   yakalanir. */

/* Etiketli (ham alloc/free) ve etiketsiz (liste, string, dilim) blok
   serbest birakma. gen==0 ise etiketsiz isaretcidir; yalnizca blok canli mi
   ve magic dogru mu diye bakilir. Nesil uyusmazligi veya olu blok yeniden
   free -> double free. */
static void rc_reclaim_free_unlocked(void *p) {
    if (!p || g_rc_shutdown) return;
    rc_u64 u = (rc_u64)p;
    rc_u64 raw = u & RC_ADDR_MASK;
    unsigned gen = (unsigned)((u >> RC_TAG_SHIFT) & 0xFFFFu);
    if (!raw) return;
    rc_i64 i = rc_find_base((void *)raw);
    if (i >= 0) {
        if (!rc_alloc_magic_ok((void *)raw, g_rc_blocks[i].size)) return;
        RcBlock *b = &g_rc_blocks[i];
        if (b->live) {
            if (gen && (!b->rawtag || b->gen != gen)) rc_mem_error("double free", NULL);
            rc_hot_clear();
            b->live = 0;
            if (b->base) free(b->base);
            b->freed_mem = 1;
            g_rc_nreclaimed++;
            if (g_rc_nreclaimed >= RC_COMPACT_AFTER) rc_compact_locked();
            return;
        }
        rc_mem_error("double free", NULL);
    }
    for (size_t k = 0; k < RC_TOMB_N; k++) {
        if (g_rc_tombs[k].base == (void *)raw && g_rc_tombs[k].size &&
            rc_alloc_magic_ok((void *)raw, g_rc_tombs[k].size) &&
            (!gen || g_rc_tombs[k].gen == gen))
            rc_mem_error("double free", NULL);
    }
    rc_i64 ci = rc_find_containing_any(raw);
    if (ci >= 0) rc_mem_error("invalid free (interior pointer)", NULL);
}

static void rc_release_unlocked(void *p) {
    rc_reclaim_free_unlocked(p);
}

static void rc_release(void *p) {
    rc_lock();
    rc_release_unlocked(p);
    rc_unlock();
}

static void *rc_realloc_locked(void *p, size_t n) {
    if (!p) return rc_alloc_unlocked(n);
    rc_i64 i = rc_find_base(p);
    if (i < 0) return rc_alloc_unlocked(n);
    if (!g_rc_blocks[i].live) rc_mem_error("double free", "realloc");
    rc_hot_clear();
    size_t old = g_rc_blocks[i].size;
    void *q = rc_alloc_unlocked(n);
    memcpy(q, p, old < n ? old : n);
    rc_reclaim_free_unlocked(p);
    return q;
}

/* M74: liste buyutmesi. Hemen geri kazanilan modelde realloc yerine yeni
   blok + eski blogun hemen serbest birakilmasi kullanilir. */
static void *rc_grow_block(void *p, size_t oldsize, size_t newsize) {
    (void)p; (void)oldsize; (void)newsize;
    return NULL;
}

/* Bir liste uzerinde dilim gorunumu olusturuldugunda blok buyumesinin eski
   veriyi yerinde tasimamasi icin isaretlenir. */
static void rc_mark_viewed(void *p) {
    rc_lock();
    rc_i64 i = rc_find_base(p);
    if (i >= 0) g_rc_blocks[i].viewed = 1;
    rc_unlock();
}

static void *rc_realloc(void *p, size_t n) {
    rc_lock();
    void *q = rc_realloc_locked(p, n);
    rc_unlock();
    return q;
}

static char *rc_strdup(const char *s) {
    if (!s) s = "";
    size_t n = strlen(s) + 1;
    char *d = (char *)rc_alloc(n);
    memcpy(d, s, n);
    return d;
}

static int rc_block_has(const RcBlock *b, rc_u64 addr, size_t width) {
    if (!b->live) return 0;
    rc_u64 base = (rc_u64)b->base;
    if (addr < base) return 0;
    rc_u64 off = addr - base;
    return width > 0 && off <= b->size && width <= b->size - off;
}

static int rc_region_has(const RcRegion *r, rc_u64 addr, size_t width) {
    rc_u64 base = (rc_u64)r->addr;
    if (addr < base || r->size <= 0) return 0;
    rc_u64 off = addr - base;
    return width > 0 && off <= (rc_u64)r->size &&
           width <= (rc_u64)r->size - off;
}

static int rc_addr_valid(rc_u64 addr, size_t width, int *was_freed,
                         rc_u64 *out_lo, rc_u64 *out_hi) {
    if (was_freed) *was_freed = 0;
    if (!addr || !width) return 0;
    if (g_rc_slotcap) {
        size_t h = (size_t)(addr >> 12) & (g_rc_slotcap - 1);
        for (rc_i64 ni = g_rc_slothead[h]; ni != -1; ni = g_rc_slotnodes[ni].next) {
            rc_i64 bi = g_rc_slotnodes[ni].block;
            if (rc_block_has(&g_rc_blocks[bi], addr, width)) {
                if (out_lo) *out_lo = (rc_u64)g_rc_blocks[bi].base;
                if (out_hi) *out_hi = (rc_u64)g_rc_blocks[bi].base +
                                      g_rc_blocks[bi].size;
                return 1;
            }
            if (was_freed && !g_rc_blocks[bi].live) {
                rc_u64 b = (rc_u64)g_rc_blocks[bi].base;
                if (addr >= b && addr - b < g_rc_blocks[bi].size) *was_freed = 1;
            }
        }
    }
    for (size_t i = 0; i < g_rc_nstack; i++)
        if (rc_region_has(&g_rc_stack[i], addr, width)) {
            if (out_lo) *out_lo = (rc_u64)g_rc_stack[i].addr;
            if (out_hi) *out_hi = (rc_u64)g_rc_stack[i].addr +
                                  (rc_u64)g_rc_stack[i].size;
            return 1;
        }
    for (size_t i = 0; i < g_rc_nstatic; i++)
        if (rc_region_has(&g_rc_static[i], addr, width)) {
            if (out_lo) *out_lo = (rc_u64)g_rc_static[i].addr;
            if (out_hi) *out_hi = (rc_u64)g_rc_static[i].addr +
                                  (rc_u64)g_rc_static[i].size;
            return 1;
        }
    if (rc_tomb_contains(addr, width)) {
        if (was_freed) *was_freed = 1;
        return 0;
    }
    return 0;
}

/* --reclaim: etiketli isaretciyi dogrular. Basariliysa etiketsiz ham
   adresi dondurur (UREME kodu belleğe bu adresle erisir). */
static rc_i64 rc_reclaim_check_addr_locked(rc_i64 tagged, rc_i64 width, const char *ctx) {
    rc_u64 u = (rc_u64)tagged;
    unsigned gen = (unsigned)((u >> RC_TAG_SHIFT) & 0xFFFFu);
    rc_u64 raw = u & RC_ADDR_MASK;
    size_t w = width > 0 ? (size_t)width : 1;
    int matched_live = 0, freed = 0;
    if (!raw) rc_mem_error("unsafe memory access (invalid or out-of-bounds pointer)",
                           ctx ? ctx : "pointer dereference");
    if (g_rc_slotcap) {
        size_t h = (size_t)(raw >> 12) & (g_rc_slotcap - 1);
        for (rc_i64 ni = g_rc_slothead[h]; ni != -1; ni = g_rc_slotnodes[ni].next) {
            rc_i64 bi = g_rc_slotnodes[ni].block;
            RcBlock *b = &g_rc_blocks[bi];
            if (!b->rawtag) continue;
            rc_u64 base = (rc_u64)b->base;
            if (raw < base || raw - base >= b->size) continue;
            rc_u64 off = raw - base;
            if (b->live && b->gen == gen) {
                matched_live = 1;
                if (w > 0 && off <= b->size && w <= b->size - off) {
                    rc_hot_clear();
                    return (rc_i64)raw;
                }
            } else {
                freed = 1;
            }
        }
    }
    if (matched_live)
        rc_mem_error("unsafe memory access (invalid or out-of-bounds pointer)",
                     ctx ? ctx : "pointer dereference");
    if (!freed) {
        for (size_t k = 0; k < RC_TOMB_N; k++) {
            rc_u64 base = (rc_u64)g_rc_tombs[k].base;
            size_t sz = g_rc_tombs[k].size;
            if (sz && raw >= base && raw - base < sz &&
                w > 0 && w <= sz - (raw - base) &&
                g_rc_tombs[k].gen == gen) { freed = 1; break; }
        }
    }
    rc_mem_error(freed ? "unsafe memory access (use after free)"
                       : "unsafe memory access (invalid or out-of-bounds pointer)",
                 ctx ? ctx : "pointer dereference");
    return (rc_i64)raw;
}

static rc_i64 rapidc_ptr_check_addr_locked(rc_i64 addr, rc_i64 width, const char *ctx) {
    size_t w = width > 0 ? (size_t)width : 1;
    int freed = 0;
    rc_u64 lo = 0, hi = 0;
    if (addr > 0 && rc_addr_valid((rc_u64)addr, w, &freed, &lo, &hi)) {
        rc_hot_set(lo, hi);
        return addr;
    }
    rc_mem_error(freed ? "unsafe memory access (use after free)"
                       : "unsafe memory access (invalid or out-of-bounds pointer)",
                 ctx ? ctx : "pointer dereference");
    return addr;
}

rc_i64 rapidc_ptr_check_addr(rc_i64 addr, rc_i64 width, const char *ctx) {
    rc_i64 w = width > 0 ? width : 1;
    if (g_reclaim_mode && (((rc_u64)addr >> RC_TAG_SHIFT) & 0xFFFFu)) {
        rc_lock();
        rc_i64 r = rc_reclaim_check_addr_locked(addr, width, ctx);
        rc_unlock();
        return r;
    }
    if (addr > 0 && addr >= rapidc_hot_lo &&
        addr <= rapidc_hot_hi - w && rapidc_hot_hi >= rapidc_hot_lo)
        return addr;
    rc_lock();
    rc_i64 r = rapidc_ptr_check_addr_locked(addr, width, ctx);
    rc_unlock();
    return r;
}

rc_i64 rapidc_ptr_check_idx(rc_i64 base, rc_i64 idx, rc_i64 esz, const char *ctx) {
    if (g_reclaim_mode && (((rc_u64)base >> RC_TAG_SHIFT) & 0xFFFFu)) {
        rc_u64 ub = (rc_u64)base;
        rc_u64 tag = ub & ~RC_ADDR_MASK;
        rc_u64 raw = ub & RC_ADDR_MASK;
        if (!raw || idx < 0 || esz <= 0)
            rc_mem_error("unsafe memory access (invalid or out-of-bounds pointer)",
                         ctx ? ctx : "pointer index");
        __int128 off = (__int128)idx * (__int128)esz;
        __int128 a = (__int128)raw + off;
        if (a <= 0 || a > (__int128)RC_ADDR_MASK)
            rc_mem_error("unsafe memory access (invalid or out-of-bounds pointer)",
                         ctx ? ctx : "pointer index");
        rc_i64 tagged = (rc_i64)(((rc_u64)a) | tag);
        return rapidc_ptr_check_addr(tagged, esz, ctx ? ctx : "pointer index");
    }
    if (base <= 0 || idx < 0 || esz <= 0)
        rc_mem_error("unsafe memory access (invalid or out-of-bounds pointer)",
                     ctx ? ctx : "pointer index");
    __int128 off = (__int128)idx * (__int128)esz;
    __int128 a = (__int128)base + off;
    if (a <= 0 || a > (__int128)9223372036854775807LL)
        rc_mem_error("unsafe memory access (invalid or out-of-bounds pointer)",
                     ctx ? ctx : "pointer index");
    rc_i64 r = (rc_i64)a;
    if (r >= rapidc_hot_lo && r <= rapidc_hot_hi - (esz > 0 ? esz : 1) &&
        rapidc_hot_hi >= rapidc_hot_lo)
        return r;
    return rapidc_ptr_check_addr(r, esz, ctx ? ctx : "pointer index");
}

static void rapidc_addr_reg_locked(rc_i64 addr, rc_i64 size, rc_i64 persistent) {
    if (addr == 0 || size <= 0) return;
    /* Heap blok icindeki adresler (liste elemani, struct alani...) zaten
       kayitli blogun kapsamindadir; ayrica kaydetme. */
    {
        rc_i64 hi = rc_find_containing_any((rc_u64)addr);
        if (hi >= 0 && g_rc_blocks[hi].live) return;
    }
    if (persistent) {
        for (size_t i = 0; i < g_rc_nstatic; i++)
            if (g_rc_static[i].addr == addr && g_rc_static[i].size >= size) return;
        if (g_rc_nstatic == g_rc_capstatic) {
            size_t nc = g_rc_capstatic ? g_rc_capstatic * 2 : 16;
            RcRegion *nr = (RcRegion *)realloc(g_rc_static, nc * sizeof(RcRegion));
            if (!nr) rc_mem_error("out of memory", NULL);
            g_rc_static = nr; g_rc_capstatic = nc;
        }
        g_rc_static[g_rc_nstatic].addr = addr;
        g_rc_static[g_rc_nstatic].size = size;
        g_rc_nstatic++;
        return;
    }
    for (size_t i = 0; i < g_rc_nstack; i++)
        if (g_rc_stack[i].addr == addr && g_rc_stack[i].size >= size) return;
    if (g_rc_nstack == g_rc_capstack) {
        size_t nc = g_rc_capstack ? g_rc_capstack * 2 : 32;
        RcRegion *nr = (RcRegion *)realloc(g_rc_stack, nc * sizeof(RcRegion));
        if (!nr) rc_mem_error("out of memory", NULL);
        g_rc_stack = nr; g_rc_capstack = nc;
    }
    g_rc_stack[g_rc_nstack].addr = addr;
    g_rc_stack[g_rc_nstack].size = size;
    g_rc_nstack++;
}

void rapidc_addr_reg(rc_i64 addr, rc_i64 size, rc_i64 persistent) {
    rc_lock();
    rapidc_addr_reg_locked(addr, size, persistent);
    rc_hot_clear();
    rc_unlock();
}

static void rapidc_scope_enter_locked(void) {
    if (g_rc_nscopes == g_rc_capscopes) {
        size_t nc = g_rc_capscopes ? g_rc_capscopes * 2 : 32;
        size_t *ns = (size_t *)realloc(g_rc_scopes, nc * sizeof(size_t));
        if (!ns) rc_mem_error("out of memory", NULL);
        g_rc_scopes = ns; g_rc_capscopes = nc;
    }
    g_rc_scopes[g_rc_nscopes++] = g_rc_nstack;
}

void rapidc_scope_enter(void) {
    rc_lock();
    rapidc_scope_enter_locked();
    rc_unlock();
}

static void rapidc_scope_leave_locked(void) {
    if (g_rc_nscopes > 0) {
        size_t mark = g_rc_scopes[--g_rc_nscopes];
        if (mark < g_rc_nstack) g_rc_nstack = mark;
        rc_hot_clear();
    }
}

void rapidc_scope_leave(void) {
    rc_lock();
    rapidc_scope_leave_locked();
    rc_unlock();
}

static void rapidc_mem_shutdown_locked(void) {
    if (g_rc_shutdown) return;
    g_rc_shutdown = 1;
    rc_hot_clear();
    for (size_t i = 0; i < g_rc_nblocks; i++) {
        if (g_rc_blocks[i].base && !g_rc_blocks[i].freed_mem)
            free(g_rc_blocks[i].base);
        g_rc_blocks[i].base = NULL;
    }
    free(g_rc_blocks); g_rc_blocks = NULL; g_rc_nblocks = g_rc_capblocks = 0;
    free(g_rc_stack); g_rc_stack = NULL; g_rc_nstack = g_rc_capstack = 0;
    free(g_rc_static); g_rc_static = NULL; g_rc_nstatic = g_rc_capstatic = 0;
    free(g_rc_scopes); g_rc_scopes = NULL; g_rc_nscopes = g_rc_capscopes = 0;
    free(g_rc_basehash); g_rc_basehash = NULL; g_rc_basecap = 0;
    free(g_rc_slothead); g_rc_slothead = NULL; g_rc_slotcap = 0;
    free(g_rc_slotnodes); g_rc_slotnodes = NULL; g_rc_nslotnodes = g_rc_capslotnodes = 0;
    g_rc_nreclaimed = 0;
    memset(g_rc_tombs, 0, sizeof(g_rc_tombs));
    g_rc_tomb_next = 0;
    g_reclaim_gen = 0;
}

void rapidc_mem_shutdown(void) {
    rc_lock();
    rapidc_mem_shutdown_locked();
    rc_unlock();
}

__attribute__((destructor)) static void rc_shutdown_dtor(void) { rapidc_mem_shutdown(); }

/* A4: null-koruyan kopya. NULL ise NULL (strcat'in "" donmesi null anlamini
   bozardi); degilse yeni heap kopyasi. Sahiplik kopyalari icin kullanilir. */
char *rapidc_strcat(const char *a, const char *b);
char *rapidc_strdup_nn(const char *s) {
    if (!s) return NULL;
    return rapidc_strcat(s, "");
}

char *rapidc_strcat(const char *a, const char *b) {
    /* M37: `null` string, birlestirmede bos string gibi davranir (eskiden
       strlen(NULL) ile cokerdi). Sonuc her zaman yeni heap string'idir. */
    if (!a) a = "";
    if (!b) b = "";
    size_t la = strlen(a), lb = strlen(b);
    char *r = rc_alloc(la + lb + 1);
    memcpy(r, a, la);
    memcpy(r + la, b, lb);
    r[la + lb] = '\0';
    return r;
}

char *rapidc_substr(const char *s, rc_i64 start, rc_i64 n) {
    if (!s) s = "";
    size_t len = strlen(s);
    rc_i64 b = start;
    if (b < 0) b = 0;
    if ((size_t)b > len) b = (rc_i64)len;
    rc_i64 e = b + n;
    if (n < 0) e = b;
    if (e > (rc_i64)len) e = (rc_i64)len;
    if (e < b) e = b;
    size_t outlen = (size_t)(e - b);
    char *r = rc_alloc(outlen + 1);
    if (outlen > 0) memcpy(r, s + b, outlen);
    r[outlen] = '\0';
    return r;
}

char *rapidc_str_repeat(const char *s, rc_i64 n) {
    if (!s) s = "";
    size_t ls = strlen(s);
    if (n <= 0 || ls == 0) {
        char *r = rc_alloc(1);
        r[0] = '\0';
        return r;
    }
    size_t total = ls * (size_t)n;
    char *r = rc_alloc(total + 1);
    for (rc_i64 i = 0; i < n; i++) memcpy(r + (size_t)i * ls, s, ls);
    r[total] = '\0';
    return r;
}

/* M37: io::out(<string>) — tek argumanli string yazdirma. Eskiden dogrudan
   printf("%s\n", s) cagriliyordu; NULL icin "(null)" basmak glibc'ye ozgu,
   standart-disi bir davranistir (musl'da cokerdi). Artik acik ve tasinabilir. */
void rapidc_out_str(const char *s) {
    printf("%s\n", s ? s : "(null)");
}

/* Lexicographic string comparison for `<`/`<=`/`>`/`>=` on strings — thin
   wrapper over libc strcmp (returns <0/0/>0, same convention codegen's
   comparison-against-0 lowering expects). M36'dan beri `==`/`!=` de bunu
   kullanir (icerik karsilastirmasi). */
rc_i64 rapidc_strcmp(const char *a, const char *b) {
    /* M37: NULL-guvenli. `null` her string'den KUCUK sayilir (bos string ""
       dahil): null < "" < "a". Iki null birbirine ESITtir. Boylece `==`/`!=`
       ve `<`/`>` runtime'da NULL olan bir string ile cokmez. */
    if (a == b) return 0;
    if (!a) return -1;
    if (!b) return 1;
    return (rc_i64)strcmp(a, b);
}

/* M9: dynamic int lists.
   A list value is a pointer to a header:
     [0]  int64 len   (element count)
     [8]  int64 cap   (allocated element capacity)
     [16] int64 data[cap]
   `data` is always contiguous right after the header, so codegen can get the
   element address for `xs[i]` as `hdr + 16 + i*8` without another indirection. */
#define RAPIDC_LIST_HEADER_BYTES 16

static rc_i64 *rapidc_list_alloc(rc_i64 cap) {
    rc_i64 *hdr = (rc_i64 *)rc_alloc(RAPIDC_LIST_HEADER_BYTES + (size_t)(cap > 0 ? cap : 1) * 8);
    hdr[0] = 0;   /* len */
    hdr[1] = cap; /* cap */
    return hdr;
}

/* Builds a new list from `n` elements already laid out contiguously at
   `elems` (codegen fills a scratch stack block for an array literal, then
   calls this once to turn it into a proper heap-backed list). */
rc_i64 *rapidc_list_new(rc_i64 *elems, rc_i64 n) {
    rc_i64 *hdr = rapidc_list_alloc(n);
    hdr[0] = n;
    if (n > 0) memcpy((char *)hdr + RAPIDC_LIST_HEADER_BYTES, elems, n * 8);
    return hdr;
}

/* Appends `val`, growing (doubling) if needed. Returns the (possibly new)
   header pointer — callers must reassign their list variable to this. */
rc_i64 *rapidc_list_push(rc_i64 *hdr, rc_i64 val) {
    rc_i64 len = hdr[0], cap = hdr[1];
    if (len >= cap) {
        rc_i64 newcap = cap > 0 ? cap * 2 : 4;
        size_t oldbytes = RAPIDC_LIST_HEADER_BYTES + (size_t)(cap > 0 ? cap : 1) * 8;
        size_t newbytes = RAPIDC_LIST_HEADER_BYTES + (size_t)newcap * 8;
        rc_i64 *bigger = (rc_i64 *)rc_grow_block(hdr, oldbytes, newbytes);
        if (bigger) {
            bigger[1] = newcap; /* veri realloc ile kopyalandi; len ayni */
        } else {
            bigger = (rc_i64 *)rc_alloc(newbytes);
            bigger[0] = len;
            bigger[1] = newcap;
            if (len > 0) memcpy((char *)bigger + RAPIDC_LIST_HEADER_BYTES,
                                 (char *)hdr + RAPIDC_LIST_HEADER_BYTES, len * 8);
            rc_release(hdr);
        }
        hdr = bigger;
    }
    ((rc_i64 *)((char *)hdr + RAPIDC_LIST_HEADER_BYTES))[len] = val;
    hdr[0] = len + 1;
    return hdr;
}

/* Deep copy: a fresh, independently-growable list with the same elements. */
rc_i64 *rapidc_list_copy(rc_i64 *hdr) {
    rc_i64 len = hdr[0];
    rc_i64 *out = rapidc_list_alloc(len);
    out[0] = len;
    if (len > 0) memcpy((char *)out + RAPIDC_LIST_HEADER_BYTES,
                         (char *)hdr + RAPIDC_LIST_HEADER_BYTES, len * 8);
    return out;
}

/* A1: sahipli liste degerinin serbest birakilmasi (derleyici ekler). Elemanlar
   skaler oldugu icin tek free yeterli: O(1). */
void rapidc_list_free(rc_i64 *hdr) { rc_release(hdr); }
void rapidc_blist_free(char *hdr) { rc_release(hdr); }

rc_i64 rapidc_list_len(rc_i64 *hdr) {
    return hdr[0];
}
rc_i64 rapidc_list_len_int32(rc_i64 *hdr) { return rapidc_list_len(hdr); }
rc_i64 rapidc_list_len_int64(rc_i64 *hdr) { return rapidc_list_len(hdr); }
rc_i64 rapidc_list_len_uint8(rc_i64 *hdr) { return rapidc_list_len(hdr); }
rc_i64 *rapidc_list_copy_int32(rc_i64 *hdr) { return rapidc_list_copy(hdr); }
rc_i64 *rapidc_list_copy_int64(rc_i64 *hdr) { return rapidc_list_copy(hdr); }
rc_i64 *rapidc_list_copy_uint8(rc_i64 *hdr) { return rapidc_list_copy(hdr); }

/* M77: list<float>, list<double>, list<string>, list<struct>. */
static rc_i64 *rapidc_list_grow(rc_i64 *hdr) {
    rc_i64 len = hdr[0], cap = hdr[1];
    if (len >= cap) {
        rc_i64 newcap = cap > 0 ? cap * 2 : 4;
        size_t oldbytes = RAPIDC_LIST_HEADER_BYTES + (size_t)(cap > 0 ? cap : 1) * 8;
        size_t newbytes = RAPIDC_LIST_HEADER_BYTES + (size_t)newcap * 8;
        rc_i64 *bigger = (rc_i64 *)rc_grow_block(hdr, oldbytes, newbytes);
        if (bigger) {
            bigger[1] = newcap;
        } else {
            bigger = rapidc_list_alloc(newcap);
            bigger[0] = len;
            bigger[1] = newcap;
            if (len > 0) memcpy((char *)bigger + RAPIDC_LIST_HEADER_BYTES,
                                 (char *)hdr + RAPIDC_LIST_HEADER_BYTES, (size_t)len * 8);
            rc_release(hdr);
        }
        hdr = bigger;
    }
    return hdr;
}
rc_i64 *rapidc_flist_push(rc_i64 *hdr, float val) {
    hdr = rapidc_list_grow(hdr);
    rc_i64 len = hdr[0];
    memcpy((char *)hdr + RAPIDC_LIST_HEADER_BYTES + (size_t)len * 8, &val, sizeof(float));
    hdr[0] = len + 1;
    return hdr;
}
rc_i64 *rapidc_dlist_push(rc_i64 *hdr, double val) {
    hdr = rapidc_list_grow(hdr);
    rc_i64 len = hdr[0];
    memcpy((char *)hdr + RAPIDC_LIST_HEADER_BYTES + (size_t)len * 8, &val, sizeof(double));
    hdr[0] = len + 1;
    return hdr;
}
rc_i64 *rapidc_slist_new(const char **elems, rc_i64 n) {
    rc_i64 *hdr = rapidc_list_alloc(n);
    hdr[0] = n;
    for (rc_i64 i = 0; i < n; i++) {
        char *d = rapidc_strdup_nn(elems ? elems[i] : NULL);
        memcpy((char *)hdr + RAPIDC_LIST_HEADER_BYTES + (size_t)i * 8, &d, 8);
    }
    return hdr;
}
rc_i64 *rapidc_slist_push(rc_i64 *hdr, const char *s) {
    char *d = rapidc_strdup_nn(s);
    hdr = rapidc_list_grow(hdr);
    rc_i64 len = hdr[0];
            memcpy((char *)hdr + RAPIDC_LIST_HEADER_BYTES + (size_t)len * 8, &d, 8);
    hdr[0] = len + 1;
    return hdr;
}
rc_i64 *rapidc_slist_copy(rc_i64 *hdr) {
    rc_i64 n = hdr ? hdr[0] : 0;
    rc_i64 *out = rapidc_list_alloc(n);
    out[0] = n;
    for (rc_i64 i = 0; i < n; i++) {
        const char *s;
        memcpy(&s, (char *)hdr + RAPIDC_LIST_HEADER_BYTES + (size_t)i * 8, 8);
        char *d = rapidc_strdup_nn(s);
        memcpy((char *)out + RAPIDC_LIST_HEADER_BYTES + (size_t)i * 8, &d, 8);
    }
    return out;
}
void rapidc_free(rc_i64 *ptr);
void rapidc_slist_free(rc_i64 *hdr) {
    if (!hdr) return;
    rc_i64 n = hdr[0];
    for (rc_i64 i = 0; i < n; i++) {
        rc_i64 s;
        memcpy(&s, (char *)hdr + RAPIDC_LIST_HEADER_BYTES + (size_t)i * 8, 8);
        if (s) rapidc_free((rc_i64 *)s);
    }
    rc_release(hdr);
}
rc_i64 *rapidc_glist_new(rc_i64 *elems, rc_i64 n, rc_i64 stride) {
    if (stride <= 0) stride = 8;
    rc_i64 cap = n > 0 ? n : 1;
    char *hdr = (char *)rc_alloc(RAPIDC_LIST_HEADER_BYTES + (size_t)cap * (size_t)stride);
    ((rc_i64 *)hdr)[0] = n;
    ((rc_i64 *)hdr)[1] = n;
    if (n > 0 && elems) memcpy(hdr + RAPIDC_LIST_HEADER_BYTES, elems, (size_t)n * (size_t)stride);
    return (rc_i64 *)hdr;
}
rc_i64 *rapidc_glist_push(rc_i64 *hdr, rc_i64 *elem, rc_i64 stride) {
    if (stride <= 0) stride = 8;
    rc_i64 len = hdr[0], cap = hdr[1];
    if (len >= cap) {
        rc_i64 newcap = cap > 0 ? cap * 2 : 4;
        size_t oldbytes = RAPIDC_LIST_HEADER_BYTES + (size_t)(cap > 0 ? cap : 1) * (size_t)stride;
        size_t newbytes = RAPIDC_LIST_HEADER_BYTES + (size_t)newcap * (size_t)stride;
        rc_i64 *bigger = (rc_i64 *)rc_grow_block(hdr, oldbytes, newbytes);
        if (bigger) {
            bigger[1] = newcap;
        } else {
            char *b = (char *)rc_alloc(newbytes);
            ((rc_i64 *)b)[0] = len;
            ((rc_i64 *)b)[1] = newcap;
            if (len > 0) memcpy(b + RAPIDC_LIST_HEADER_BYTES, (char *)hdr + RAPIDC_LIST_HEADER_BYTES, (size_t)len * (size_t)stride);
            rc_release(hdr);
            bigger = (rc_i64 *)b;
        }
        hdr = bigger;
    }
    memcpy((char *)hdr + RAPIDC_LIST_HEADER_BYTES + (size_t)len * (size_t)stride, elem, (size_t)stride);
    hdr[0] = len + 1;
    return hdr;
}
rc_i64 *rapidc_glist_copy(rc_i64 *hdr, rc_i64 stride) {
    if (stride <= 0) stride = 8;
    rc_i64 n = hdr ? hdr[0] : 0;
    char *out = (char *)rc_alloc(RAPIDC_LIST_HEADER_BYTES + (size_t)(n > 0 ? n : 1) * (size_t)stride);
    ((rc_i64 *)out)[0] = n;
    ((rc_i64 *)out)[1] = n;
    if (n > 0) memcpy(out + RAPIDC_LIST_HEADER_BYTES, (char *)hdr + RAPIDC_LIST_HEADER_BYTES, (size_t)n * (size_t)stride);
    return (rc_i64 *)out;
}
void rapidc_glist_free(rc_i64 *hdr) { rc_release(hdr); }

rc_i64 rapidc_list_len_float(rc_i64 *hdr) { return rapidc_list_len(hdr); }
rc_i64 rapidc_list_len_double(rc_i64 *hdr) { return rapidc_list_len(hdr); }
rc_i64 rapidc_list_len_string(rc_i64 *hdr) { return rapidc_list_len(hdr); }
rc_i64 *rapidc_list_copy_float(rc_i64 *hdr) { return rapidc_list_copy(hdr); }
rc_i64 *rapidc_list_copy_double(rc_i64 *hdr) { return rapidc_list_copy(hdr); }
rc_i64 *rapidc_list_copy_string(rc_i64 *hdr) { return rapidc_slist_copy(hdr); }

/* Dilim (T[]) yardimcilari. Baslik: {uzunluk@0, veri@8, sahip@16}.
   sahip=1 ise veri blogu da dilime aittir; 0 ise liste/parametre oduncudur.
   Baslik ve veri erisimleri M66 kayit defterinden dogrulanir; bozuk, sinir
   disi ya da serbest birakilmis dilimler bellek bozulmadan temiz hata verir. */
rc_i64 *rapidc_slice_data_alloc(rc_i64 size) {
    if (size < 0) rc_mem_error("invalid allocation size", "slice");
    return (rc_i64 *)rc_alloc((size_t)(size > 0 ? size : 1));
}
static rc_i64 *rc_slice_hdr(rc_i64 *s, const char *ctx) {
    if (!s) rc_mem_error("unsafe memory access (invalid or out-of-bounds pointer)",
                         ctx ? ctx : "slice");
    return (rc_i64 *)rapidc_ptr_check_addr((rc_i64)s, 24, ctx ? ctx : "slice");
}
static void rc_slice_release_data(rc_i64 data) {
    if (!data) return;
    if (g_reclaim_mode && (((rc_u64)data >> RC_TAG_SHIFT) & 0xFFFFu)) {
        rc_lock();
        rc_reclaim_free_unlocked((void *)data);
        rc_unlock();
        return;
    }
    rc_release((void *)data);
}
rc_i64 *rapidc_slice_alloc(rc_i64 *data, rc_i64 len, rc_i64 owns) {
    rc_i64 *s = (rc_i64 *)rc_alloc(24);
    if (!s) return 0;
    s[0] = len;
    s[1] = (rc_i64)data;
    s[2] = owns;
    return s;
}
rc_i64 *rapidc_slice_from_list(rc_i64 *hdr, rc_i64 is_byte) {
    (void)is_byte;
    if (hdr) {
        hdr = (rc_i64 *)rapidc_ptr_check_addr((rc_i64)hdr, RAPIDC_LIST_HEADER_BYTES, "slice from list");
        rc_mark_viewed(hdr);
    }
    rc_i64 *s = (rc_i64 *)rc_alloc(24);
    if (!s) return 0;
    s[0] = hdr ? hdr[0] : 0;
    s[1] = hdr ? (rc_i64)((char *)hdr + RAPIDC_LIST_HEADER_BYTES) : 0;
    s[2] = 0;
    return s;
}
rc_i64 *rapidc_slice_from_list_copy(rc_i64 *hdr, rc_i64 is_byte) {
    rc_i64 n = 0;
    if (hdr) {
        hdr = (rc_i64 *)rapidc_ptr_check_addr((rc_i64)hdr, RAPIDC_LIST_HEADER_BYTES, "slice conversion");
        n = hdr[0];
    }
    rc_i64 esz = is_byte ? 1 : 8;
    if (n < 0 || (rc_u64)n > (rc_u64)-1 / (rc_u64)esz)
        rc_mem_error("unsafe memory access (invalid or out-of-bounds pointer)", "slice conversion");
    size_t bytes = (size_t)(n > 0 ? n * esz : 1);
    char *data = (char *)rc_alloc(bytes);
    if (!data) return 0;
    if (hdr && n > 0) {
        rc_i64 src = rapidc_ptr_check_addr((rc_i64)((char *)hdr + RAPIDC_LIST_HEADER_BYTES),
                                         n * esz, "slice conversion");
        memcpy(data, (void *)src, (size_t)(n * esz));
    }
    return rapidc_slice_alloc((rc_i64 *)data, n, 1);
}
rc_i64 *rapidc_slice_copy_stride(rc_i64 *s, rc_i64 esz) {
    if (!s) return 0;
    rc_i64 *h = rc_slice_hdr(s, "slice copy");
    rc_i64 n = h[0];
    if (n < 0 || esz <= 0 || (rc_u64)n > (rc_u64)-1 / (rc_u64)esz)
        rc_mem_error("unsafe memory access (invalid or out-of-bounds pointer)", "slice copy");
    size_t bytes = (size_t)(n > 0 ? n * esz : 1);
    char *data = (char *)rc_alloc(bytes);
    if (!data) return 0;
    if (n > 0) {
        if (!h[1]) rc_mem_error("unsafe memory access (invalid or out-of-bounds pointer)", "slice copy");
        rc_i64 src = rapidc_ptr_check_addr(h[1], n * esz, "slice copy");
        memcpy(data, (void *)src, (size_t)(n * esz));
    }
    return rapidc_slice_alloc((rc_i64 *)data, n, 1);
}
void rapidc_slice_free(rc_i64 *s) {
    if (!s) return;
    rc_i64 *h = rc_slice_hdr(s, "slice free");
    rc_i64 data = h[1], owns = h[2];
    if (owns && data) rc_slice_release_data(data);
    rc_release(h);
}
rc_i64 rapidc_slice_len(rc_i64 *s) {
    if (!s) return 0;
    return rc_slice_hdr(s, "slice len")[0];
}
#define RAPIDC_SLICE_LEN_FN(tag) rc_i64 rapidc_slice_len_##tag(rc_i64 *s) { return rapidc_slice_len(s); }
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

/* Production-hardening fix: runtime bounds check for list<int>/list<byte>
   indexing (read or write). Previously `xs[i]` compiled straight to
   `header + 16 + i*stride` with no check at all, so an out-of-range or
   negative `i` was silent heap corruption (or a hard-to-diagnose segfault
   far from the actual bug) instead of a clean, deterministic failure.
   gen_elem_addr's callers now emit a call to this before every list
   element address computation. Deliberately NOT applied to raw T* pointer
   indexing or `string[i]`, which (like C) carry no length at the pointee
   and have no header to check against — those remain documented, unchecked
   pointer arithmetic (see RAPID-MANUAL.md "Bilinen sinirlar"). */
/* Sifira bolme: calisma zamani hatasi (C'deki SIGFPE yerine temiz mesaj). */
void rapidc_div_zero(void) {
    fflush(stdout);
    fprintf(stderr, "rapidc: runtime error: division or remainder by zero\n");
    _exit(1);
}

void rapidc_bounds_check(rc_i64 idx, rc_i64 len, const char *ctx) {
    if (idx < 0 || idx >= len) {
        fprintf(stderr, "rapidc: runtime error: index %lld out of bounds (len=%lld) in %s\n",
                (long long)idx, (long long)len, ctx ? ctx : "index expression");
        _exit(1);
    }
}

/* M68: string index check in one call. Rejects a null string before any
   dereference (previously s[0] on a null string passed the len+1 bound and
   read address 0), then allows 0..strlen(s) inclusive so s[len] (the NUL
   terminator) stays readable. */
void rapidc_str_index_check(const char *s, rc_i64 idx, const char *ctx) {
    if (!s) {
        fflush(stdout);
        fprintf(stderr, "rapidc: runtime error: unsafe memory access (null string) in %s\n",
                ctx ? ctx : "string index");
        _exit(1);
    }
    rapidc_bounds_check(idx, (rc_i64)strlen(s) + 1, ctx ? ctx : "string index");
}

/* Store variant: no strlen() on possibly-unterminated buffer. */
void rapidc_str_index_check_store(const char *s, rc_i64 idx, const char *ctx) {
    if (!s) {
        fflush(stdout);
        fprintf(stderr, "rapidc: runtime error: unsafe memory access (null string) in %s\n",
                ctx ? ctx : "string index");
        _exit(1);
    }
    if (idx < 0) {
        fflush(stdout);
        fprintf(stderr, "rapidc: runtime error: negative index in %s\n",
                ctx ? ctx : "string index");
        _exit(1);
    }
}

/* M20: dynamic byte lists (list<byte>). Same {len, cap, data} header shape
   as the int-list above, so codegen can reuse the same 16-byte header
   offset for both — but `data` here is a packed array of single bytes
   (1-byte stride) rather than 8-byte longs, since that's what makes this a
   real byte[] instead of an int list holding small ints. */
static char *rapidc_blist_alloc(rc_i64 cap) {
    rc_i64 *hdr = (rc_i64 *)rc_alloc(RAPIDC_LIST_HEADER_BYTES + (size_t)(cap > 0 ? cap : 1));
    hdr[0] = 0;   /* len */
    hdr[1] = cap; /* cap */
    return (char *)hdr;
}

/* Builds a new byte list from `n` bytes already laid out contiguously at
   `elems` (mirrors rapidc_list_new for ints). */
char *rapidc_blist_new(char *elems, rc_i64 n) {
    char *hdr = rapidc_blist_alloc(n);
    ((rc_i64 *)hdr)[0] = n;
    if (n > 0) memcpy(hdr + RAPIDC_LIST_HEADER_BYTES, elems, n);
    return hdr;
}

/* Appends `val` (only the low 8 bits are stored), growing (doubling) if
   needed. Returns the (possibly new) header pointer, same push/reassign
   contract as rapidc_list_push. */
char *rapidc_blist_push(char *hdr, rc_i64 val) {
    rc_i64 len = ((rc_i64 *)hdr)[0], cap = ((rc_i64 *)hdr)[1];
    if (len >= cap) {
        rc_i64 newcap = cap > 0 ? cap * 2 : 4;
        size_t oldbytes = RAPIDC_LIST_HEADER_BYTES + (size_t)(cap > 0 ? cap : 1);
        size_t newbytes = RAPIDC_LIST_HEADER_BYTES + (size_t)newcap;
        char *bigger = (char *)rc_grow_block(hdr, oldbytes, newbytes);
        if (bigger) {
            ((rc_i64 *)bigger)[1] = newcap;
        } else {
            bigger = (char *)rc_alloc(newbytes);
            ((rc_i64 *)bigger)[0] = len;
            ((rc_i64 *)bigger)[1] = newcap;
            if (len > 0) memcpy(bigger + RAPIDC_LIST_HEADER_BYTES,
                                 hdr + RAPIDC_LIST_HEADER_BYTES, len);
            rc_release(hdr);
        }
        hdr = bigger;
    }
    (hdr + RAPIDC_LIST_HEADER_BYTES)[len] = (char)val;
    ((rc_i64 *)hdr)[0] = len + 1;
    return hdr;
}

/* Deep copy: a fresh, independently-growable byte list with the same
   elements (mirrors rapidc_list_copy). */
char *rapidc_blist_copy(char *hdr) {
    rc_i64 len = ((rc_i64 *)hdr)[0];
    char *out = rapidc_blist_alloc(len);
    ((rc_i64 *)out)[0] = len;
    if (len > 0) memcpy(out + RAPIDC_LIST_HEADER_BYTES,
                         hdr + RAPIDC_LIST_HEADER_BYTES, len);
    return out;
}

rc_i64 rapidc_blist_len(char *hdr) {
    return ((rc_i64 *)hdr)[0];
}
char *rapidc_bool_list_copy(char *hdr) { return rapidc_blist_copy(hdr); }
rc_i64 rapidc_bool_list_len(char *hdr) { return rapidc_blist_len(hdr); }

/* M12: sysprog:: module - raw system-programming primitives.
   alloc/free are thin wrappers over libc malloc/free (Rapid's `int*` is
   reused as a generic untyped pointer here, same as EXPR_ADDR_OF/DEREF's
   existing pointer type). `size` is a byte count, exactly like C's malloc. */
static void *rc_reclaim_alloc_unlocked(size_t n) {
    if (n == 0) n = 1;
    void *p = malloc(n + sizeof(rc_i64));
    if (!p) rc_mem_error("out of memory", NULL);
    rc_i64 bi = rc_find_base(p);
    if (bi >= 0 && !g_rc_blocks[bi].live) {
        /* Ayni adres yeniden kullanildi: eski kaydi geri donustur, yeni
           kayit ekleme (boylece kayit/hash kumesi tek adres icin buyumez).
           Nesil artar; eski isaretcinin etiketi artik uyusmaz. */
        RcBlock *b = &g_rc_blocks[bi];
        rc_u64 oldsize = b->size;
        b->size = n;
        b->live = 1;
        b->viewed = 0;
        b->freed_mem = 0;
        b->rawtag = 1;
        b->gen = rc_reclaim_next_gen_locked();
        if (n > oldsize) rc_slot_extend(bi, oldsize, n);
        *(rc_i64 *)((char *)p + n) = RAPIDC_ALLOC_MAGIC;
        return p;
    }
    rc_block_append(p, n);
    bi = (rc_i64)g_rc_nblocks - 1;
    g_rc_blocks[bi].rawtag = 1;
    g_rc_blocks[bi].gen = rc_reclaim_next_gen_locked();
    *(rc_i64 *)((char *)p + n) = RAPIDC_ALLOC_MAGIC;
    return p;
}

/* M74: iki giris. `rapidc_alloc` kodgen'in ic kullanimlari (yapi kabugu,
   lambda ortami, kapanis kaydi) icin etiketsiz ham isaretci dondurur.
   Kullanici `alloc(...)` cagrisi `rapidc_alloc_tagged` uzerinden nesil
   etiketli isaretci alir. */
rc_i64 *rapidc_alloc(rc_i64 size) {
    if (size < 0) rc_mem_error("invalid allocation size", "alloc");
    rc_lock();
    void *p = rc_reclaim_alloc_unlocked((size_t)size);
    rc_i64 bi = rc_find_base(p);
    if (bi >= 0) g_rc_blocks[bi].rawtag = 0;
    rc_unlock();
    return (rc_i64 *)p;
}

rc_i64 *rapidc_alloc_tagged(rc_i64 size) {
    if (size < 0) rc_mem_error("invalid allocation size", "alloc");
    rc_lock();
    void *p = rc_reclaim_alloc_unlocked((size_t)size);
    rc_i64 bi = rc_find_base(p);
    unsigned gen = bi >= 0 ? g_rc_blocks[bi].gen : 1;
    rc_u64 tagged = (rc_u64)p | ((rc_u64)gen << RC_TAG_SHIFT);
    rc_unlock();
    return (rc_i64 *)tagged;
}

void rapidc_free(rc_i64 *ptr) {
    rc_lock();
    rc_reclaim_free_unlocked(ptr);
    rc_unlock();
}

/* M74: FFI siniri. C tarafina giden isaretcinin ust 16 bitindeki nesil
   etiketi silinir; Rapid tarafindaki tam adres elle tutulur. */
rc_i64 rapidc_ptr_untag(rc_i64 p) {
    return (rc_i64)((rc_u64)p & RC_ADDR_MASK);
}

/* M18: io:: file syscall wrappers - thin libc wrappers (not raw syscall(2),
   unlike sysprog::syscall) so errno-style negative return values and the
   usual open() flag/mode conventions behave exactly like they do in C.
   Rapid has no varargs, so open() always takes a mode argument; it's
   simply ignored by the OS when O_CREAT isn't set. buf is a byte pointer
   (raw pointer, same representation as int-ptr/byte-ptr elsewhere),
   count/nbytes are in bytes, matching read(2)/write(2). */
#include <fcntl.h>
#include <errno.h>

/* M19: last errno observed from an io:: syscall wrapper. Saved right after
   the underlying libc call, before anything else can clobber `errno`, so
   io::errno() can be called afterwards to inspect *why* the previous
   io::open/read/write/close failed (their own return value only says
   whether it failed, same as raw POSIX). Not thread-safe, but neither is
   anything else in this single-threaded runtime. */
static rc_i64 g_rapidc_errno = 0;

rc_i64 rapidc_open(const char *path, rc_i64 flags, rc_i64 mode) {
    path = (const char *)((rc_u64)path & RC_ADDR_MASK);
    rc_i64 r = plat_open(path, flags, mode);
    g_rapidc_errno = errno;
    return r;
}

rc_i64 rapidc_read(rc_i64 fd, void *buf, rc_i64 count) {
    buf = (void *)((rc_u64)buf & RC_ADDR_MASK);
    rc_i64 r = plat_read(fd, buf, count);
    g_rapidc_errno = errno;
    return r;
}

rc_i64 rapidc_write(rc_i64 fd, const void *buf, rc_i64 count) {
    buf = (const void *)((rc_u64)buf & RC_ADDR_MASK);
    rc_i64 r = plat_write(fd, buf, count);
    g_rapidc_errno = errno;
    return r;
}

rc_i64 rapidc_close(rc_i64 fd) {
    rc_i64 r = plat_close(fd);
    g_rapidc_errno = errno;
    return r;
}

/* M19: io::errno() - returns the errno value saved by the most recent
   io::open/read/write/close call (0 if that call succeeded). Only reflects
   io::'s own syscalls, not sysprog::syscall or anything else. */
rc_i64 rapidc_errno(void) {
    return g_rapidc_errno;
}

#ifdef _WIN32
/* Windows has no libc syscall(); provide a stub so the std/std.rapid 
   extern (and the Syscall overloads) link. Always returns -1 on Windows. */
#include <stdarg.h>
long syscall(long nr, ...) { (void)nr; return -1; }
#endif

/* Raw 6-argument Linux syscall, no libc wrapper in between (unlike e.g.
   read()/write() which validate/translate errno) - callers get back
   exactly what the kernel returned, including negative -errno values on
   failure, same as writing the `syscall` instruction directly would give. */
rc_i64 rapidc_syscall6(rc_i64 nr, rc_i64 a1, rc_i64 a2, rc_i64 a3, rc_i64 a4, rc_i64 a5, rc_i64 a6) {
#ifdef _WIN32
    (void)nr; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    return -1; /* raw Linux syscalls do not exist on Windows */
#else
    return syscall((long)nr, a1, a2, a3, a4, a5, a6);
#endif
}

/* M16: io::in() - reads a single line from stdin and returns it as a fresh
   heap string (rapidc strings are just malloc'd char*, same as literals and
   rapidc_strcat's result, so no special-casing is needed elsewhere). The
   trailing '\n' (if any) is stripped, matching how io::out already appends
   its own '\n' on the way out. On EOF with nothing read, returns "". */
/* M16: io::format(fmt, args...) - prints `fmt` to stdout, replacing each
   "{}" placeholder in order with the corresponding argument, then a
   trailing '\n' (same convention as io::out). Each argument is tagged with
   a one-character kind code so this single varargs helper can print ints,
   bytes, and strings without the caller needing per-type overloads:
     'i' -> long          (printed as %ld)
     'c' -> long (0..255) (printed as %c)
     's' -> char*         (printed as %s)
   Codegen packs kinds/values into two parallel arrays and calls this once
   per io::format(...) call site. Unmatched "{}" beyond argc, or extra
   trailing args, are left/ignored respectively rather than erroring, to
   keep the runtime simple. */
void rapidc_format(const char *fmt, const char *kinds, rc_i64 *vals, rc_i64 argc) {
    rc_i64 ai = 0;
    for (const char *p = fmt; *p; p++) {
        if (p[0] == '{' && p[1] == '}' && ai < argc) {
            switch (kinds[ai]) {
                case 's': {
                    /* M37: null string "(null)" basar (tek-arguman io::out(s)
                       yolu printf("%s") kullanir ve glibc de NULL icin ayni
                       metni basar; iki yol tutarli kalsin). */
                    const char *sv = (const char *)(rc_i64)vals[ai];
                    fputs(sv ? sv : "(null)", stdout);
                    break;
                }
                case 'c':
                    fputc((int)vals[ai], stdout);
                    break;
                case 'd': {
                    /* double bitleri 8 baytlik deger yuvasinda tasinir */
                    double d;
                    memcpy(&d, &vals[ai], sizeof(d));
                    char dbuf[32];
                    snprintf(dbuf, sizeof(dbuf), "%.15g", d);
                    if (strtod(dbuf, NULL) != d) snprintf(dbuf, sizeof(dbuf), "%.17g", d);
                    fputs(dbuf, stdout);
                    break;
                }
                default:
                    printf("%lld", (long long)vals[ai]);
                    break;
            }
            ai++;
            p++; /* skip the '}' too */
        } else {
            fputc(*p, stdout);
        }
    }
    fputc('\n', stdout);
}

/* M20: toInt(str) / toString(int) - string<->int conversion builtins.
   Wrap libc atol/sprintf so no other part of the language needs to reason
   about number<->text conversion by hand (e.g. after io::in()). */
rc_i64 rapidc_str_to_int(const char *s) {
    if (!s) return 0; /* M37: null string -> 0 */
    return (rc_i64)strtoll(s, NULL, 10);
}

char *rapidc_int_to_str(rc_i64 n) {
    /* 64-bit int: sign + up to 20 digits + NUL fits comfortably in 24. */
    char *buf = rc_alloc(24);
    snprintf(buf, 24, "%lld", (long long)n);
    return buf;
}

/* M40: toString(float/double). %.17g gidis-donus icin yeterli; ama 2.5 gibi
   degerlerin "2.5" cikmasi icin once %.15g denenir, geri okununca ayni
   degilse %.17g'ye cikilir. */
char *rapidc_double_to_str(double d) {
    char *buf = rc_alloc(32);
    snprintf(buf, 32, "%.15g", d);
    if (strtod(buf, NULL) != d) snprintf(buf, 32, "%.17g", d);
    return buf;
}

/* M20: len(string) - byte length of a string, for the same reason
   len(list)/len(array) exist: lets code iterate `s[i]` for i in
   0..len(s) instead of guessing a size. Thin wrapper over libc strlen. */
rc_i64 rapidc_strlen(const char *s) {
    if (!s) return 0; /* M37: len(null string) == 0 */
    return (rc_i64)strlen(s);
}

/* Integer power (a**b). QBE has no exponentiation instruction, so `**`
   lowers to a call here for the int case (float case below uses libm's
   pow, which already handles fractional/negative exponents correctly —
   repeated multiplication does not). Negative b returns 0 (integer power
   with a negative exponent has no integer result); b == 0 is 1 for any a,
   matching normal exponentiation convention. */
rc_i64 rapidc_ipow(rc_i64 a, rc_i64 b) {
    if (b < 0) return 0;
    rc_i64 result = 1;
    while (b > 0) {
        if (b & 1) result *= a;
        a *= a;
        b >>= 1;
    }
    return result;
}

double rapidc_fpow(double a, double b) {
    return pow(a, b);
}

float rapidc_fpow_s(float a, float b) {
    return powf(a, b);
}

char *rapidc_readline(void) {
    size_t cap = 128;
    size_t len = 0;
    char *buf = rc_alloc(cap);
    int c;
    while ((c = fgetc(stdin)) != EOF && c != '\n') {
        if (len + 1 >= cap) {
            cap *= 2;
            buf = rc_realloc(buf, cap);
        }
        buf[len++] = (char)c;
    }
    buf[len] = '\0';
    return buf;
}

/* M41: std/std.rapid'in kullandigi sayisal donusum yardimcilari. Eskiden bunlar
   codegen'de QBE komutlariydi (dtosi/stosi/sltof/ultof/exts/truncd); artik
   toInt/toFloat/toDouble tipe gore secilen normal Rapid fonksiyonlari ve
   gercek isi bu kucuk C fonksiyonlari yapiyor. Aralik disi / NaN -> LONG_MIN,
   yani eski dtosi'nin (x86 cvttsd2si) davranisi korunur. */
#include <limits.h>
rc_i64 rapidc_d_to_int(double d) {
    if (d != d || d >= 9223372036854775808.0 || d < -9223372036854775808.0) return INT64_MIN;
    return (rc_i64)d;
}
rc_i64 rapidc_f_to_int(float f) { return rapidc_d_to_int((double)f); }
double rapidc_int_to_d(rc_i64 n) { return (double)n; }
float rapidc_int_to_f(rc_i64 n) { return (float)n; }
double rapidc_uint_to_d(rc_u64 n) { return (double)n; }
float rapidc_uint_to_f(rc_u64 n) { return (float)n; }
double rapidc_f_to_d(float f) { return (double)f; }
float rapidc_d_to_f(double d) { return (float)d; }

/* ---- M43: hata yonetimi ------------------------------------------------
   Hata donebilen (`: !T`) fonksiyonlar normal degerlerini normal sekilde
   dondurur; hata durumunda rapid_err'i sifirdan farkli bir kodla set edip
   bos deger dondurur. Cagiran taraf `try` (yukari yay) veya `catch`
   (temizle + varsayilan) ile bunu denetler; derleyici bu ikisi disinda
   hata donebilen bir cagriya izin vermez, yani rapid_err normal kodda
   her zaman 0'dir. Tek thread'li dil icin global yeterlidir. */
rc_i64 rapid_err = 0;
rc_i64 rapid_last = 0;
/* Tabloyu codegen uretir; weak: tabloyu uretmeyen eski bir derleyiciyle de baglanabilsin. */
extern rc_i64 rapid_errcount __attribute__((weak));
extern const char *rapid_errnames[] __attribute__((weak));

void rapidc_fail(rc_i64 code) { rapid_err = code ? code : 1; /* 0 = basari: Unknown'a (1) cevir */ }
rc_i64 rapidc_lasterr(void) { return rapid_last; }
const char *rapidc_errname(rc_i64 code) {
    if (!&rapid_errcount || !rapid_errnames || code < 1 || code > rapid_errcount) return "Unknown";
    return rapid_errnames[code];
}

/* ---- sayi <-> string donusumleri (std/std.rapid'de sarmalanir) ----------- */
double rapidc_str_to_double(const char *s) {
    if (!s) return 0.0;
    return strtod(s, NULL);
}

static char *rapidc_radix_out(rc_u64 m, int neg, rc_i64 base) {
    static const char dg[] = "0123456789abcdefghijklmnopqrstuvwxyz";
    char tmp[80];
    int pos = 79;
    tmp[pos] = '\0';
    do { tmp[--pos] = dg[m % (rc_u64)base]; m /= (rc_u64)base; } while (m);
    if (neg) tmp[--pos] = '-';
    char *out = rc_alloc((size_t)(80 - pos));
    memcpy(out, tmp + pos, 80 - pos);
    return out;
}

char *rapidc_int_to_radix(rc_i64 n, rc_i64 base) {
    if (base < 2 || base > 36) return rc_strdup("");
    int neg = n < 0;
    rc_u64 m = neg ? 0ULL - (rc_u64)n : (rc_u64)n;
    return rapidc_radix_out(m, neg, base);
}

char *rapidc_uint_to_str(rc_u64 n) {
    return rapidc_radix_out(n, 0, 10);
}

rc_i64 rapidc_str_to_radix(const char *s, rc_i64 base) {
    if (!s || base < 2 || base > 36) return 0;
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
    int neg = 0;
    if (*s == '-' || *s == '+') { neg = (*s == '-'); s++; }
    rc_u64 v = 0;
    for (;; s++) {
        int d;
        if (*s >= '0' && *s <= '9') d = *s - '0';
        else if (*s >= 'a' && *s <= 'z') d = *s - 'a' + 10;
        else if (*s >= 'A' && *s <= 'Z') d = *s - 'A' + 10;
        else break;
        if (d >= base) break;
        v = v * (rc_u64)base + (rc_u64)d;
    }
    return neg ? (rc_i64)(0ULL - v) : (rc_i64)v;
}

/* ---- M53: liste yardimcilari, char->string, sort ------------------------ */
char *rapidc_char_to_str(rc_i64 b) {
    char *s = (char *)rc_alloc(2);
    s[0] = (char)(b & 0xFF);
    s[1] = '\0';
    return s;
}

rc_i64 rapidc_list_pop(rc_i64 *hdr) {
    if (hdr[0] <= 0) { fprintf(stderr, "rapidc: runtime error: pop from empty list\n"); _exit(1); }
    hdr[0]--;
    return ((rc_i64 *)((char *)hdr + RAPIDC_LIST_HEADER_BYTES))[hdr[0]];
}

rc_i64 rapidc_blist_pop(char *hdr) {
    rc_i64 len = ((rc_i64 *)hdr)[0];
    if (len <= 0) { fprintf(stderr, "rapidc: runtime error: pop from empty list\n"); _exit(1); }
    ((rc_i64 *)hdr)[0] = len - 1;
    return (rc_i64)(unsigned char)(hdr + RAPIDC_LIST_HEADER_BYTES)[len - 1];
}

void rapidc_list_clear(rc_i64 *hdr) { hdr[0] = 0; }
void rapidc_blist_clear(char *hdr) { ((rc_i64 *)hdr)[0] = 0; }

static void rapidc_sift_long(rc_i64 *a, rc_i64 start, rc_i64 end) {
    rc_i64 root = start;
    while (2 * root + 1 <= end) {
        rc_i64 child = 2 * root + 1, sw = root;
        if (a[sw] < a[child]) sw = child;
        if (child + 1 <= end && a[sw] < a[child + 1]) sw = child + 1;
        if (sw == root) return;
        rc_i64 t = a[root]; a[root] = a[sw]; a[sw] = t;
        root = sw;
    }
}

void rapidc_list_sort(rc_i64 *hdr) {
    rc_i64 n = hdr[0];
    rc_i64 *a = (rc_i64 *)((char *)hdr + RAPIDC_LIST_HEADER_BYTES);
    if (n < 2) return;
    for (rc_i64 s = (n - 2) / 2; s >= 0; s--) rapidc_sift_long(a, s, n - 1);
    for (rc_i64 end = n - 1; end > 0; end--) {
        rc_i64 t = a[0]; a[0] = a[end]; a[end] = t;
        rapidc_sift_long(a, 0, end - 1);
    }
}

void rapidc_blist_sort(char *hdr) {
    /* byte listesi: sayma sirasi (256 kova) */
    rc_i64 n = ((rc_i64 *)hdr)[0];
    unsigned char *d = (unsigned char *)(hdr + RAPIDC_LIST_HEADER_BYTES);
    rc_i64 cnt[256];
    for (int i = 0; i < 256; i++) cnt[i] = 0;
    for (rc_i64 i = 0; i < n; i++) cnt[d[i]]++;
    rc_i64 k = 0;
    for (int v = 0; v < 256; v++)
        for (rc_i64 c = 0; c < cnt[v]; c++) d[k++] = (unsigned char)v;
}

/* ---- M54: sistem yardimcilari (std/sys.rapid) ---------------------------- */
static int g_rapidc_argc = 0;
static char **g_rapidc_argv = NULL;

/* ---- threads: pthread-backed spawn/join ---------------------------------- */
#ifdef _WIN32
typedef HANDLE rc_thread_t;
#else
typedef pthread_t rc_thread_t;
#endif
typedef struct RcThreadJob {
    rc_i64 code;
    rc_i64 env;
    rc_i64 result;
    rc_thread_t tid;
} RcThreadJob;

static RcThreadJob **g_thread_jobs = NULL;
static size_t g_thread_n = 0, g_thread_cap = 0;
static volatile int g_thread_lk = 0;
static void th_lock(void) {
    while (__atomic_test_and_set(&g_thread_lk, __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(&g_thread_lk, __ATOMIC_RELAXED)) { }
    }
}
static void th_unlock(void) { __atomic_clear(&g_thread_lk, __ATOMIC_RELEASE); }

#ifdef _WIN32
static DWORD WINAPI rc_thread_entry(LPVOID arg) {
    RcThreadJob *j = (RcThreadJob *)arg;
    rc_i64 (*fn)(rc_i64) = (rc_i64 (*)(rc_i64))(void *)j->code;
    j->result = fn(j->env);
    return 0;
}
#else
static void *rc_thread_entry(void *arg) {
    RcThreadJob *j = (RcThreadJob *)arg;
    rc_i64 (*fn)(rc_i64) = (rc_i64 (*)(rc_i64))(void *)j->code;
    j->result = fn(j->env);
    return NULL;
}
#endif

rc_i64 rapidc_thread_spawn(rc_i64 clos) {
    if (!clos) rc_mem_error("thread::spawn requires a function value", NULL);
    rapidc_ptr_check_addr(clos, 16, "thread::spawn");
    RcThreadJob *j = (RcThreadJob *)calloc(1, sizeof(RcThreadJob));
    if (!j) rc_mem_error("out of memory", "thread::spawn");
    j->code = ((rc_i64 *)clos)[0];
    j->env = ((rc_i64 *)clos)[1];
    if (!j->code) { free(j); rc_mem_error("thread::spawn got an invalid function", NULL); }
#ifdef _WIN32
    j->tid = CreateThread(NULL, 0, rc_thread_entry, j, 0, NULL);
    if (!j->tid) {
        free(j);
        rc_mem_error("cannot create thread", "thread::spawn");
    }
#else
    if (pthread_create(&j->tid, NULL, rc_thread_entry, j) != 0) {
        free(j);
        rc_mem_error("cannot create thread", "thread::spawn");
    }
#endif
    th_lock();
    if (g_thread_n == g_thread_cap) {
        size_t nc = g_thread_cap ? g_thread_cap * 2 : 16;
        RcThreadJob **nj = (RcThreadJob **)realloc(g_thread_jobs, nc * sizeof(RcThreadJob *));
        if (!nj) { th_unlock(); free(j); rc_mem_error("out of memory", "thread::spawn"); }
        g_thread_jobs = nj; g_thread_cap = nc;
    }
    g_thread_jobs[g_thread_n++] = j;
    th_unlock();
    return (rc_i64)(size_t)j;
}

rc_i64 rapidc_thread_join(rc_i64 handle) {
    if (!handle) rc_mem_error("thread::join got an invalid handle", NULL);
    th_lock();
    size_t idx = (size_t)-1;
    for (size_t i = 0; i < g_thread_n; i++)
        if ((rc_i64)(size_t)g_thread_jobs[i] == handle) { idx = i; break; }
    if (idx == (size_t)-1) { th_unlock(); rc_mem_error("thread::join got an invalid handle", NULL); }
    RcThreadJob *j = g_thread_jobs[idx];
    g_thread_jobs[idx] = g_thread_jobs[--g_thread_n];
    th_unlock();
#ifdef _WIN32
    WaitForSingleObject(j->tid, INFINITE);
    CloseHandle(j->tid);
#else
    pthread_join(j->tid, NULL);
#endif
    rc_i64 r = j->result;
    free(j);
    return r;
}

void rapidc_set_args(int argc, char **argv) {
    g_rapidc_argc = argc;
    g_rapidc_argv = argv;
}

rc_i64 rapidc_argc(void) { return (rc_i64)g_rapidc_argc; }

char *rapidc_argv(rc_i64 i) {
    if (i < 0 || i >= g_rapidc_argc || !g_rapidc_argv) return rc_strdup("");
    return rc_strdup(g_rapidc_argv[i]);
}

char *rapidc_getenv(const char *name) {
    const char *v = name ? getenv(name) : NULL;
    return v ? rc_strdup(v) : NULL;
}

void rapidc_exit(rc_i64 code) {
    fflush(stdout);
    exit((int)code);
}

rc_i64 rapidc_time(void) { return (rc_i64)time(NULL); }

void rapidc_sleep_ms(rc_i64 ms) {
    if (ms <= 0) return;
    plat_sleep_ms(ms);
}

char *rapidc_read_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    rc_i64 cap = 4096, len = 0;
    char *buf = rc_alloc((size_t)(cap + 1));
    size_t n;
    while ((n = fread(buf + len, 1, (size_t)(cap - len), f)) > 0) {
        len += (rc_i64)n;
        if (len == cap) { cap *= 2; buf = rc_realloc(buf, (size_t)(cap + 1)); }
    }
    fclose(f);
    buf[len] = '\0';
    return buf;
}

rc_i64 rapidc_write_file(const char *path, const char *s) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    size_t n = strlen(s ? s : "");
    size_t w = fwrite(s ? s : "", 1, n, f);
    fclose(f);
    return w == n ? 0 : -1;
}

rc_i64 rapidc_append_file(const char *path, const char *s) {
    FILE *f = fopen(path, "ab");
    if (!f) return -1;
    size_t n = strlen(s ? s : "");
    size_t w = fwrite(s ? s : "", 1, n, f);
    fclose(f);
    return w == n ? 0 : -1;
}

rc_i64 rapidc_file_exists(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    fclose(f);
    return 1;
}

rc_i64 rapidc_remove_file(const char *path) {
    return remove(path) == 0 ? 0 : -1;
}

char *rapidc_cwd(void) {
    char buf[4096];
    if (!plat_getcwd(buf, sizeof buf)) return rc_strdup("");
    return rc_strdup(buf);
}

rc_i64 rapidc_mkdir(const char *path) {
    return plat_mkdir(path) == 0 ? 0 : -1;
}

char *rapidc_read_line(void) {
    rc_i64 cap = 128, len = 0;
    char *buf = rc_alloc((size_t)(cap + 1));
    int c, any = 0;
    while ((c = getchar()) != EOF) {
        any = 1;
        if (c == '\n') break;
        if (len == cap) { cap *= 2; buf = rc_realloc(buf, (size_t)(cap + 1)); }
        buf[len++] = (char)c;
    }
    if (!any) { rc_release(buf); return NULL; }
    if (len > 0 && buf[len - 1] == '\r') len--;
    buf[len] = '\0';
    return buf;
}

/* PRNG: xorshift64* (tohum ile deterministik; her iki runtime'da ayni dizi). */
static rc_u64 g_rapidc_rng = 88172645463325252ULL;
void rapidc_seed(rc_i64 s) {
    g_rapidc_rng = (rc_u64)s ? (rc_u64)s : 88172645463325252ULL;
}
rc_i64 rapidc_rand(void) {
    rc_u64 x = g_rapidc_rng;
    x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    g_rapidc_rng = x;
    return (rc_i64)((x * 2685821657736338717ULL) >> 1); /* pozitif 63-bit */
}

/* sabit sifira bolme: QBE "null divisor" reddettigi icin codegen buraya yonlendirir */
double rapidc_fdiv_d(double a, double b) { return a / b; }
float rapidc_fdiv_s(float a, float b) { return a / b; }


#include "simd_runtime.inc"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

static char *hex_encode(const unsigned char *d, size_t n) {
    static const char *H = "0123456789abcdef";
    char *out = (char *)rc_alloc(n * 2 + 1);
    if (!out) return NULL;
    for (size_t i = 0; i < n; i++) {
        out[i*2] = H[d[i] >> 4];
        out[i*2+1] = H[d[i] & 0x0f];
    }
    out[n*2] = '\0';
    return out;
}

/* MD5 */
typedef struct { unsigned int state[4]; unsigned int count[2]; unsigned char buffer[64]; } MD5_CTX;
static void MD5_Init(MD5_CTX *c){ c->count[0]=c->count[1]=0; c->state[0]=0x67452301; c->state[1]=0xefcdab89; c->state[2]=0x98badcfe; c->state[3]=0x10325476; }
#define F(x,y,z) ((x&y)|(~x&z))
#define G(x,y,z) ((x&z)|(y&~z))
#define Hf(x,y,z) (x^y^z)
#define If(x,y,z) (y^(x|~z))
#define ROL(x,n) (((x)<<(n))|((x)>>(32-(n))))
#define FF(a,b,c,d,x,s,ac) { a+=F(b,c,d)+x+ac; a=ROL(a,s); a+=b; }
#define GG(a,b,c,d,x,s,ac) { a+=G(b,c,d)+x+ac; a=ROL(a,s); a+=b; }
#define HH(a,b,c,d,x,s,ac) { a+=Hf(b,c,d)+x+ac; a=ROL(a,s); a+=b; }
#define II(a,b,c,d,x,s,ac) { a+=If(b,c,d)+x+ac; a=ROL(a,s); a+=b; }
static void MD5_Transform(unsigned int state[4], const unsigned char block[64]) {
    unsigned int a=state[0],b=state[1],c=state[2],d=state[3],x[16];
    for (int i=0,j=0;i<16;i++,j+=4) x[i]=(unsigned int)block[j]|((unsigned int)block[j+1]<<8)|((unsigned int)block[j+2]<<16)|((unsigned int)block[j+3]<<24);
    FF(a,b,c,d,x[0],7,0xd76aa478); FF(d,a,b,c,x[1],12,0xe8c7b756); FF(c,d,a,b,x[2],17,0x242070db); FF(b,c,d,a,x[3],22,0xc1bdceee);
    FF(a,b,c,d,x[4],7,0xf57c0faf); FF(d,a,b,c,x[5],12,0x4787c62a); FF(c,d,a,b,x[6],17,0xa8304613); FF(b,c,d,a,x[7],22,0xfd469501);
    FF(a,b,c,d,x[8],7,0x698098d8); FF(d,a,b,c,x[9],12,0x8b44f7af); FF(c,d,a,b,x[10],17,0xffff5bb1); FF(b,c,d,a,x[11],22,0x895cd7be);
    FF(a,b,c,d,x[12],7,0x6b901122); FF(d,a,b,c,x[13],12,0xfd987193); FF(c,d,a,b,x[14],17,0xa679438e); FF(b,c,d,a,x[15],22,0x49b40821);
    GG(a,b,c,d,x[1],5,0xf61e2562); GG(d,a,b,c,x[6],9,0xc040b340); GG(c,d,a,b,x[11],14,0x265e5a51); GG(b,c,d,a,x[0],20,0xe9b6c7aa);
    GG(a,b,c,d,x[5],5,0xd62f105d); GG(d,a,b,c,x[10],9,0x02441453); GG(c,d,a,b,x[15],14,0xd8a1e681); GG(b,c,d,a,x[4],20,0xe7d3fbc8);
    GG(a,b,c,d,x[9],5,0x21e1cde6); GG(d,a,b,c,x[14],9,0xc33707d6); GG(c,d,a,b,x[3],14,0xf4d50d87); GG(b,c,d,a,x[8],20,0x455a14ed);
    GG(a,b,c,d,x[13],5,0xa9e3e905); GG(d,a,b,c,x[2],9,0xfcefa3f8); GG(c,d,a,b,x[7],14,0x676f02d9); GG(b,c,d,a,x[12],20,0x8d2a4c8a);
    HH(a,b,c,d,x[5],4,0xfffa3942); HH(d,a,b,c,x[8],11,0x8771f681); HH(c,d,a,b,x[11],16,0x6d9d6122); HH(b,c,d,a,x[14],23,0xfde5380c);
    HH(a,b,c,d,x[1],4,0xa4beea44); HH(d,a,b,c,x[4],11,0x4bdecfa9); HH(c,d,a,b,x[7],16,0xf6bb4b60); HH(b,c,d,a,x[10],23,0xbebfbc70);
    HH(a,b,c,d,x[13],4,0x289b7ec6); HH(d,a,b,c,x[0],11,0xeaa127fa); HH(c,d,a,b,x[3],16,0xd4ef3085); HH(b,c,d,a,x[6],23,0x04881d05);
    HH(a,b,c,d,x[9],4,0xd9d4d039); HH(d,a,b,c,x[12],11,0xe6db99e5); HH(c,d,a,b,x[15],16,0x1fa27cf8); HH(b,c,d,a,x[2],23,0xc4ac5665);
    II(a,b,c,d,x[0],6,0xf4292244); II(d,a,b,c,x[7],10,0x432aff97); II(c,d,a,b,x[14],15,0xab9423a7); II(b,c,d,a,x[5],21,0xfc93a039);
    II(a,b,c,d,x[12],6,0x655b59c3); II(d,a,b,c,x[3],10,0x8f0ccc92); II(c,d,a,b,x[10],15,0xffeff47d); II(b,c,d,a,x[1],21,0x85845dd1);
    II(a,b,c,d,x[8],6,0x6fa87e4f); II(d,a,b,c,x[15],10,0xfe2ce6e0); II(c,d,a,b,x[6],15,0xa3014314); II(b,c,d,a,x[13],21,0x4e0811a1);
    II(a,b,c,d,x[4],6,0xf7537e82); II(d,a,b,c,x[11],10,0xbd3af235); II(c,d,a,b,x[2],15,0x2ad7d2bb); II(b,c,d,a,x[9],21,0xeb86d391);
    state[0]+=a; state[1]+=b; state[2]+=c; state[3]+=d;
}
static void MD5_Update(MD5_CTX *c, const unsigned char *buf, size_t len) {
    size_t i, idx, partLen;
    idx = (c->count[0] >> 3) & 0x3F;
    c->count[0] += (unsigned int)len << 3;
    if (c->count[0] < ((unsigned int)len << 3)) c->count[1]++;
    c->count[1] += (unsigned int)(len >> 29);
    partLen = 64 - idx;
    if (len >= partLen) {
        memcpy(&c->buffer[idx], buf, partLen);
        MD5_Transform(c->state, c->buffer);
        for (i = partLen; i + 63 < len; i += 64) MD5_Transform(c->state, &buf[i]);
        idx = 0;
    } else i = 0;
    memcpy(&c->buffer[idx], &buf[i], len - i);
}
static void MD5_Final(unsigned char digest[16], MD5_CTX *c) {
    unsigned char bits[8];
    unsigned int idx, padLen;
    for (int i=0;i<4;i++){ bits[i]=(unsigned char)(c->count[0]>>(i*8)); bits[i+4]=(unsigned char)(c->count[1]>>(i*8)); }
    idx = (c->count[0] >> 3) & 0x3f;
    padLen = (idx < 56) ? (56 - idx) : (120 - idx);
    unsigned char P[64]; P[0]=0x80; for (int i=1;i<64;i++) P[i]=0;
    MD5_Update(c, P, padLen);
    MD5_Update(c, bits, 8);
    for (int i=0;i<4;i++) for (int j=0;j<4;j++) digest[i*4+j]=(unsigned char)(c->state[i]>>(j*8));
}

/* SHA-256 */
typedef struct { unsigned int state[8]; unsigned int count[2]; unsigned char buffer[64]; } SHA256_CTX;
static const unsigned int K256[64]={
0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};
static void SHA256_Init(SHA256_CTX *c){ c->count[0]=c->count[1]=0; c->state[0]=0x6a09e667; c->state[1]=0xbb67ae85; c->state[2]=0x3c6ef372; c->state[3]=0xa54ff53a; c->state[4]=0x510e527f; c->state[5]=0x9b05688c; c->state[6]=0x1f83d9ab; c->state[7]=0x5be0cd19; }
#define RTR(x,n) (((x)>>(n))|((x)<<(32-(n))))
#define CH(x,y,z) ((x&y)^(~x&z))
#define MAJ(x,y,z) ((x&y)^(x&z)^(y&z))
#define EP0(x) (RTR(x,2)^RTR(x,13)^RTR(x,22))
#define EP1(x) (RTR(x,6)^RTR(x,11)^RTR(x,25))
#define SIG0(x) (RTR(x,7)^RTR(x,18)^((x)>>3))
#define SIG1(x) (RTR(x,17)^RTR(x,19)^((x)>>10))
static void SHA256_Transform(unsigned int state[8], const unsigned char block[64]) {
    unsigned int a,b,c,d,e,f,g,h,t1,t2,m[64];
    for (int i=0;i<16;i++) m[i]=(unsigned int)block[i*4]<<24|(unsigned int)block[i*4+1]<<16|(unsigned int)block[i*4+2]<<8|(unsigned int)block[i*4+3];
    for (int i=16;i<64;i++) m[i]=SIG1(m[i-2])+m[i-7]+SIG0(m[i-15])+m[i-16];
    a=state[0];b=state[1];c=state[2];d=state[3];e=state[4];f=state[5];g=state[6];h=state[7];
    for (int i=0;i<64;i++){
        t1=h+EP1(e)+CH(e,f,g)+K256[i]+m[i];
        t2=EP0(a)+MAJ(a,b,c);
        h=g;g=f;f=e;e=d+t1;d=c;c=b;b=a;a=t1+t2;
    }
    state[0]+=a;state[1]+=b;state[2]+=c;state[3]+=d;state[4]+=e;state[5]+=f;state[6]+=g;state[7]+=h;
}
static void SHA256_Update(SHA256_CTX *c, const unsigned char *buf, size_t len) {
    size_t i, idx, partLen;
    idx=(c->count[0]>>3)&0x3F;
    c->count[0]+=(unsigned int)len<<3;
    if (c->count[0]<((unsigned int)len<<3)) c->count[1]++;
    c->count[1]+=(unsigned int)(len>>29);
    partLen=64-idx;
    if (len>=partLen){ memcpy(&c->buffer[idx],buf,partLen); SHA256_Transform(c->state,c->buffer); for(i=partLen;i+63<len;i+=64) SHA256_Transform(c->state,&buf[i]); idx=0; } else i=0;
    memcpy(&c->buffer[idx],&buf[i],len-i);
}
static void SHA256_Final(unsigned char digest[32], SHA256_CTX *c) {
    unsigned char bits[8]; unsigned int idx,padLen;
    for (int i=0;i<4;i++){ bits[i]=(unsigned char)(c->count[1]>>(24-i*8)); bits[i+4]=(unsigned char)(c->count[0]>>(24-i*8)); }
    idx=(c->count[0]>>3)&0x3f;
    padLen=(idx<56)?(56-idx):(120-idx);
    unsigned char P[64]; P[0]=0x80; for(int i=1;i<64;i++) P[i]=0;
    SHA256_Update(c,P,padLen); SHA256_Update(c,bits,8);
    for (int i=0;i<8;i++) for (int j=0;j<4;j++) digest[i*4+j]=(unsigned char)(c->state[i]>>(24-j*8));
}

/* Public API */
char *rapidc_hash_md5(const char *s) {
    MD5_CTX c; MD5_Init(&c);
    if (s) MD5_Update(&c,(const unsigned char*)s,strlen(s));
    unsigned char d[16]; MD5_Final(d,&c);
    return hex_encode(d,16);
}
char *rapidc_hash_md5_bytes(void *hdr) {
    MD5_CTX c; MD5_Init(&c);
    if (hdr) {
        size_t n=*(size_t*)hdr;
        const unsigned char *data=(const unsigned char*)((char*)hdr+16);
        if (n && data) MD5_Update(&c,data,n);
    }
    unsigned char d[16]; MD5_Final(d,&c);
    return hex_encode(d,16);
}
char *rapidc_hash_sha256(const char *s) {
    SHA256_CTX c; SHA256_Init(&c);
    if (s) SHA256_Update(&c,(const unsigned char*)s,strlen(s));
    unsigned char d[32]; SHA256_Final(d,&c);
    return hex_encode(d,32);
}
char *rapidc_hash_sha256_bytes(void *hdr) {
    SHA256_CTX c; SHA256_Init(&c);
    if (hdr) {
        size_t n=*(size_t*)hdr;
        const unsigned char *data=(const unsigned char*)((char*)hdr+16);
        if (n && data) SHA256_Update(&c,data,n);
    }
    unsigned char d[32]; SHA256_Final(d,&c);
    return hex_encode(d,32);
}
/* SHA-1 */
typedef struct { unsigned int state[5]; unsigned int count[2]; unsigned char buffer[64]; } SHA1_CTX2;
static void SHA1_Init2(SHA1_CTX2 *c){ c->count[0]=c->count[1]=0; c->state[0]=0x67452301; c->state[1]=0xEFCDAB89; c->state[2]=0x98BADCFE; c->state[3]=0x10325476; c->state[4]=0xC3D2E1F0; }
#define SHA1_ROL2(x,n) (((x)<<(n))|((x)>>(32-(n))))
static void SHA1_Transform2(unsigned int state[5], const unsigned char block[64]) {
    unsigned int a=state[0],b=state[1],c=state[2],d=state[3],e=state[4],w[80],t;
    for (int i=0;i<16;i++) w[i]=(unsigned int)block[i*4]<<24|(unsigned int)block[i*4+1]<<16|(unsigned int)block[i*4+2]<<8|(unsigned int)block[i*4+3];
    for (int i=16;i<80;i++) w[i]=SHA1_ROL2(w[i-3]^w[i-8]^w[i-14]^w[i-16],1);
    for (int i=0;i<80;i++){
        if (i<20) t=SHA1_ROL2(a,5)+((b&c)|(~b&d))+e+w[i]+0x5A827999;
        else if (i<40) t=SHA1_ROL2(a,5)+(b^c^d)+e+w[i]+0x6ED9EBA1;
        else if (i<60) t=SHA1_ROL2(a,5)+((b&c)|(b&d)|(c&d))+e+w[i]+0x8F1BBCDC;
        else t=SHA1_ROL2(a,5)+(b^c^d)+e+w[i]+0xCA62C1D6;
        e=d; d=c; c=SHA1_ROL2(b,30); b=a; a=t;
    }
    state[0]+=a; state[1]+=b; state[2]+=c; state[3]+=d; state[4]+=e;
}
static void SHA1_Update2(SHA1_CTX2 *c, const unsigned char *buf, size_t len) {
    size_t i, idx, partLen;
    idx=(c->count[0]>>3)&0x3F;
    c->count[0]+=(unsigned int)len<<3;
    if (c->count[0]<((unsigned int)len<<3)) c->count[1]++;
    c->count[1]+=(unsigned int)(len>>29);
    partLen=64-idx;
    if (len>=partLen){ memcpy(&c->buffer[idx],buf,partLen); SHA1_Transform2(c->state,c->buffer); for(i=partLen;i+63<len;i+=64) SHA1_Transform2(c->state,&buf[i]); idx=0; } else i=0;
    memcpy(&c->buffer[idx],&buf[i],len-i);
}
static void SHA1_Final2(unsigned char digest[20], SHA1_CTX2 *c) {
    unsigned char bits[8]; unsigned int idx,padLen;
    for (int i=0;i<4;i++){ bits[i]=(unsigned char)(c->count[1]>>(24-i*8)); bits[i+4]=(unsigned char)(c->count[0]>>(24-i*8)); }
    idx=(c->count[0]>>3)&0x3f;
    padLen=(idx<56)?(56-idx):(120-idx);
    unsigned char P[64]; P[0]=0x80; for(int i=1;i<64;i++) P[i]=0;
    SHA1_Update2(c,P,padLen); SHA1_Update2(c,bits,8);
    for (int i=0;i<5;i++) for (int j=0;j<4;j++) digest[i*4+j]=(unsigned char)(c->state[i]>>(24-j*8));
}
char *rapidc_hash_sha1(const char *s) {
    SHA1_CTX2 c; SHA1_Init2(&c);
    if (s) SHA1_Update2(&c,(const unsigned char*)s,strlen(s));
    unsigned char d[20]; SHA1_Final2(d,&c);
    /* hex */
    static const char *H="0123456789abcdef";
    char *out=(char*)rc_alloc(41);
    for (int i=0;i<20;i++){ out[i*2]=H[d[i]>>4]; out[i*2+1]=H[d[i]&0x0f]; }
    out[40]='\0';
    return out;
}
char *rapidc_hash_sha1_bytes(void *hdr) {
    SHA1_CTX2 c; SHA1_Init2(&c);
    if (hdr) {
        size_t n=*(size_t*)hdr;
        const unsigned char *data=(const unsigned char*)((char*)hdr+16);
        if (n && data) SHA1_Update2(&c,data,n);
    }
    unsigned char d[20]; SHA1_Final2(d,&c);
    static const char *H="0123456789abcdef";
    char *out=(char*)rc_alloc(41);
    for (int i=0;i<20;i++){ out[i*2]=H[d[i]>>4]; out[i*2+1]=H[d[i]&0x0f]; }
    out[40]='\0';
    return out;
}

/* SHA-512 */
static const unsigned long long K512d[80] = {
    0x428a2f98d728ae22ULL,0x7137449123ef65cdULL,0xb5c0fbcfec4d3b2fULL,0xe9b5dba58189dbbcULL,
    0x3956c25bf348b538ULL,0x59f111f1b605d019ULL,0x923f82a4af194f9bULL,0xab1c5ed5da6d8118ULL,
    0xd807aa98a3030242ULL,0x12835b0145706fbeULL,0x243185be4ee4b28cULL,0x550c7dc3d5ffb4e2ULL,
    0x72be5d74f27b896fULL,0x80deb1fe3b1696b1ULL,0x9bdc06a725c71235ULL,0xc19bf174cf692694ULL,
    0xe49b69c19ef14ad2ULL,0xefbe4786384f25e3ULL,0x0fc19dc68b8cd5b5ULL,0x240ca1cc77ac9c65ULL,
    0x2de92c6f592b0275ULL,0x4a7484aa6ea6e483ULL,0x5cb0a9dcbd41fbd4ULL,0x76f988da831153b5ULL,
    0x983e5152ee66dfabULL,0xa831c66d2db43210ULL,0xb00327c898fb213fULL,0xbf597fc7beef0ee4ULL,
    0xc6e00bf33da88fc2ULL,0xd5a79147930aa725ULL,0x06ca6351e003826fULL,0x142929670a0e6e70ULL,
    0x27b70a8546d22ffcULL,0x2e1b21385c26c926ULL,0x4d2c6dfc5ac42aedULL,0x53380d139d95b3dfULL,
    0x650a73548baf63deULL,0x766a0abb3c77b2a8ULL,0x81c2c92e47edaee6ULL,0x92722c851482353bULL,
    0xa2bfe8a14cf10364ULL,0xa81a664bbc423001ULL,0xc24b8b70d0f89791ULL,0xc76c51a30654be30ULL,
    0xd192e819d6ef5218ULL,0xd69906245565a910ULL,0xf40e35855771202aULL,0x106aa07032bbd1b8ULL,
    0x19a4c116b8d2d0c8ULL,0x1e376c085141ab53ULL,0x2748774cdf8eeb99ULL,0x34b0bcb5e19b48a8ULL,
    0x391c0cb3c5c95a63ULL,0x4ed8aa4ae3418acbULL,0x5b9cca4f7763e373ULL,0x682e6ff3d6b2b8a3ULL,
    0x748f82ee5defb2fcULL,0x78a5636f43172f60ULL,0x84c87814a1f0ab72ULL,0x8cc702081a6439ecULL,
    0x90befffa23631e28ULL,0xa4506cebde82bde9ULL,0xbef9a3f7b2c67915ULL,0xc67178f2e372532bULL,
    0xca273eceea26619cULL,0xd186b8c721c0c207ULL,0xeada7dd6cde0eb1eULL,0xf57d4f7fee6ed178ULL,
    0x06f067aa72176fbaULL,0x0a637dc5a2c898a6ULL,0x113f9804bef90daeULL,0x1b710b35131c471bULL,
    0x28db77f523047d84ULL,0x32caab7b40c72493ULL,0x3c9ebe0a15c9bebcULL,0x431d67c49c100d4cULL,
    0x4cc5d4becb3e42b6ULL,0x597f299cfc657e2aULL,0x5fcb6fab3ad6faecULL,0x6c44198c4a475817ULL,
};

typedef struct { unsigned long long state[8]; unsigned long long count[2]; unsigned char buffer[128]; } SHA512_CTXD;
static void SHA512_InitD(SHA512_CTXD *c){ c->count[0]=c->count[1]=0;
    c->state[0]=0x6a09e667f3bcc908ULL; c->state[1]=0xbb67ae8584caa73bULL;
    c->state[2]=0x3c6ef372fe94f82bULL; c->state[3]=0xa54ff53a5f1d36f1ULL;
    c->state[4]=0x510e527fade682d1ULL; c->state[5]=0x9b05688c2b3e6c1fULL;
    c->state[6]=0x1f83d9abfb41bd6bULL; c->state[7]=0x5be0cd19137e2179ULL; }
static void SHA512_TransformD(unsigned long long state[8], const unsigned char block[128]){
    unsigned long long W[80];
    for (int i=0;i<16;i++){ unsigned long long v=0; for (int j=0;j<8;j++) v=(v<<8)|block[i*8+j]; W[i]=v; }
    for (int i=16;i<80;i++){
        unsigned long long x=W[i-15];
        unsigned long long s0 = ((x>>1)|(x<<63)) ^ ((x>>8)|(x<<56)) ^ (x>>7);
        x=W[i-2];
        unsigned long long s1 = ((x>>19)|(x<<45)) ^ ((x>>61)|(x<<3)) ^ (x>>6);
        W[i]=s1 + W[i-7] + s0 + W[i-16];
    }
    unsigned long long a=state[0],b=state[1],c=state[2],d=state[3],e=state[4],f=state[5],g=state[6],h=state[7];
    for (int i=0;i<80;i++){
        unsigned long long S1 = ((e>>14)|(e<<50)) ^ ((e>>18)|(e<<46)) ^ ((e>>41)|(e<<23));
        unsigned long long ch = (e&f)^((~e)&g);
        unsigned long long T1 = h + S1 + ch + K512d[i] + W[i];
        unsigned long long S0 = ((a>>28)|(a<<36)) ^ ((a>>34)|(a<<30)) ^ ((a>>39)|(a<<25));
        unsigned long long maj = (a&b)^(a&c)^(b&c);
        unsigned long long T2 = S0 + maj;
        unsigned long long tmp=h; (void)tmp;
        h=g; g=f; f=e; e=d+T1; d=c; c=b; b=a; a=T1+T2;
    }
    state[0]+=a; state[1]+=b; state[2]+=c; state[3]+=d;
    state[4]+=e; state[5]+=f; state[6]+=g; state[7]+=h;
}
static void SHA512_UpdateD(SHA512_CTXD *c, const unsigned char *buf, size_t len){
    size_t idx=(size_t)((c->count[0]>>3)&0x7F);
    c->count[0]+= (unsigned long long)len << 3;
    if (c->count[0] < ((unsigned long long)len<<3)) c->count[1]++;
    c->count[1]+= (unsigned long long)(len>>61);
    size_t partLen=128-idx;
    size_t i;
    if (len>=partLen){ memcpy(&c->buffer[idx],buf,partLen); SHA512_TransformD(c->state,c->buffer); for(i=partLen;i+127<len;i+=128) SHA512_TransformD(c->state,&buf[i]); idx=0; } else i=0;
    memcpy(&c->buffer[idx],&buf[i],len-i);
}
static void SHA512_FinalD(unsigned char digest[64], SHA512_CTXD *c){
    unsigned char bits[16]; size_t idx,padLen; int i;
    for (i=0;i<8;i++){ bits[i]=(unsigned char)(c->count[1]>>(56-i*8)); bits[i+8]=(unsigned char)(c->count[0]>>(56-i*8)); }
    idx=(size_t)((c->count[0]>>3)&0x7f);
    padLen=(idx<112)?(112-idx):(240-idx);
    unsigned char P[128]; P[0]=0x80; for(i=1;i<128;i++) P[i]=0;
    SHA512_UpdateD(c,P,padLen); SHA512_UpdateD(c,bits,16);
    for (i=0;i<8;i++) for (int j=0;j<8;j++) digest[i*8+j]=(unsigned char)(c->state[i]>>(56-j*8));
}
char *rapidc_hash_sha512(const char *s){
    SHA512_CTXD c; SHA512_InitD(&c);
    if (s) SHA512_UpdateD(&c,(const unsigned char*)s,strlen(s));
    unsigned char d[64]; SHA512_FinalD(d,&c);
    static const char *H="0123456789abcdef";
    char *out=(char*)rc_alloc(129);
    for (int i=0;i<64;i++){ out[i*2]=H[d[i]>>4]; out[i*2+1]=H[d[i]&0x0f]; }
    out[128]='\0';
    return out;
}
char *rapidc_hash_sha512_bytes(void *hdr){
    SHA512_CTXD c; SHA512_InitD(&c);
    if (hdr){
        size_t n=*(size_t*)hdr;
        const unsigned char *data=(const unsigned char*)((char*)hdr+16);
        if (n && data) SHA512_UpdateD(&c,data,n);
    }
    unsigned char d[64]; SHA512_FinalD(d,&c);
    static const char *H="0123456789abcdef";
    char *out=(char*)rc_alloc(129);
    for (int i=0;i<64;i++){ out[i*2]=H[d[i]>>4]; out[i*2+1]=H[d[i]&0x0f]; }
    out[128]='\0';
    return out;
}
