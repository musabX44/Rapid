/* diag.h — rapidc icin Rust-tarzi ayrintili tani (diagnostic) yazdirici.
   ---------------------------------------------------------------------
   TEK DOSYALIK, header-only bir yardimci: hicbir .c dosyasina eklenmez,
   sadece ihtiyaç duyan yerde #include "diag.h" ile dahil edilir ve
   compiler zaten var olan `file:line` + mesaj bilgisinden, Rust/clang
   tarzi bir hata bloğu üretir:

       test.rapid:4:9
         |
       4 |     var x: int = y;
         |         ^ undefined identifier: y
         |
         = help: 'y' tanimli degil; bir 'var'/'const' ile bildirildi mi
                 kontrol edin, yoksa yazim hatasi olabilir

   Neden bu şekilde: rapidc'nin TÜM semantic hatalari zaten tek bir
   fonksiyondan (semantic.c: sem_error) ve tüm parse hatalari zaten tek
   bir fonksiyondan (parser.y: yyerror) geçiyor. Bu iki fonksiyonun
   gövdesini bu header'daki tek bir çağrıya yönlendirmek, derleyicinin
   geri kalanina (lexer, parser grameri, semantic kurallari, codegen)
   HİÇ dokunmadan tüm hata çıktısını zenginleştirir.

   Kaynak dosyayı ikinci kez (hata anında) açıp ilgili satırı okur --
   derleyicinin normal akışını etkilemez, sadece tani yazdirilirken bir
   kez calisir. Dosya okunamazsa (ör. uretilmis/gecici kaynak) sessizce
   eski "duz" formata geriler.

   Konum: lexer her token için satır ve 1-indexed sütun izler (bison'un
   yylloc'u); ifade ve deyim düğümleri ilk tokenlarının sütununu taşır.
   Semantic hatalar bu sütunu, sözdizimi hataları ise hatalı tokenın
   sütununu ve uzunluğunu kullanır. Adı içeren hatalarda işaretçi, sütuna en
   yakın bu adın üstüne oturur (aynı ad satırda birden fazla geçse bile).
   Sekmeler işaretçi satırında sekme olarak korunur, böylece hizalama kaynakla
   aynı kalır. Tanımsız ad hatalarında yakın bir gerçek ad varsa "bunu mu
   demek istediniz" önerilir (OSA mesafesi; 3 karakterden kısa adlara öneri
   yapılmaz).
*/
#ifndef RAPIDC_DIAG_H
#define RAPIDC_DIAG_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#include <io.h>
#else
#include <unistd.h>
#endif
#include <ctype.h>

/* Terminal renkli çıktıyı destekliyor mu? stderr bir TTY ise ve
   NO_COLOR ortam değişkeni set değilse renk kullanılır (bkz.
   https://no-color.org) -- bir CI/log dosyasına yönlendirilen çıktı
   kaçış kodlarıyla kirlenmez. */
static inline int diag__use_color(void) {
    static int cached = -1;
    if (cached == -1) {
#if defined(_WIN32)
        cached = _isatty(_fileno(stderr)) && !getenv("NO_COLOR");
#else
        cached = isatty(fileno(stderr)) && !getenv("NO_COLOR");
#endif
    }
    return cached;
}

#define DIAG_C_RESET  (diag__use_color() ? "\x1b[0m"  : "")
#define DIAG_C_BOLD   (diag__use_color() ? "\x1b[1m"  : "")
#define DIAG_C_RED    (diag__use_color() ? "\x1b[1;31m" : "")
#define DIAG_C_BLUE   (diag__use_color() ? "\x1b[1;34m" : "")
#define DIAG_C_YELLOW (diag__use_color() ? "\x1b[1;33m" : "")

/* Kaynak dosyadan `line_no` numarali satiri okur (1-indexed). Bulunursa
   1, bulunamazsa 0 döner; `out`a en fazla outsz-1 karakter yazar, sondaki
   '\n'i kirpar.

   NOT: fgets() bir satiri BUFF boyutu sinirinda, '\n' gormeden de
   kesebilir. Bunu "bir sonraki satira gectik" sanip 'cur'u erken
   artirmak, buffer'dan uzun herhangi bir satirdan SONRAKI tum satir
   numaralarini kaydirirdi -- sessiz, takibi zor bir hata. Bu yuzden her
   fgets parcasi gercek '\n'i gorene (ya da dosya bitene) kadar 'cur'
   artirilmaz; hedef satir buffer'dan uzunsa, cikan metin gorunur bir
   "..." ile isaretlenerek kirpilir (sessiz kirpma yerine). */
static inline int diag__read_line(const char *path, int line_no, char *out, size_t outsz) {
    if (!path || line_no <= 0) return 0;
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char buf[4096];
    int cur = 1;
    int found = 0;
    int out_len = 0;       /* kac karakter out'a yazildi, hedef satirdayken */
    int out_truncated = 0; /* hedef satir buffer sinirini asti mi */
    for (;;) {
        if (!fgets(buf, sizeof(buf), f)) break;
        size_t blen = strlen(buf);
        int chunk_has_newline = (blen > 0 && buf[blen - 1] == '\n');
        if (chunk_has_newline) {
            blen--;
            if (blen > 0 && buf[blen - 1] == '\r') blen--;
        }

        if (cur == line_no) {
            found = 1;
            if ((size_t)out_len < outsz - 1) {
                size_t room = outsz - 1 - (size_t)out_len;
                size_t take = (blen < room) ? blen : room;
                memcpy(out + out_len, buf, take);
                out_len += (int)take;
                if (take < blen) out_truncated = 1;
            } else {
                out_truncated = 1;
            }
            out[out_len] = '\0';
            if (chunk_has_newline) break; /* satirin gercek sonuna ulasildi */
            /* Bu fgets parcasi satiri bitirmedi (buffer sinirina
               takildi) -- ayni satirin devamini okumaya devam et,
               'cur'u henuz artirma. */
            continue;
        }

        if (chunk_has_newline) cur++;
        /* chunk_has_newline false ve cur != line_no ise: ilgilenmedigimiz
           cok uzun bir satirin ortasindayiz, sadece atlamaya devam. */
    }
    fclose(f);

    if (found && out_truncated) {
        /* Sessiz kirpma yerine gorunur bir isaret: kullanici satirin tam
           olmadigini anlasin. "..." icin yer ac (gerekirse mevcut sonu
           biraz geri al), outsz en az birkac karakterse sigdirilabilir;
           asiri kucuk bir outsz (pratikte olmaz, 4096 cagriliyor) icin
           bile tasma yapmaz. */
        const char *mark = "...";
        size_t marklen = strlen(mark);
        size_t cap = outsz - 1;
        size_t keep = (out_len >= 0 && (size_t)out_len + marklen <= cap)
                          ? (size_t)out_len
                          : (cap > marklen ? cap - marklen : 0);
        memcpy(out + keep, mark, (marklen <= cap - keep) ? marklen : (cap - keep));
        out[keep + ((marklen <= cap - keep) ? marklen : (cap - keep))] = '\0';
    }

    return found;
}

/* İlk boşluk-olmayan karakterin 0-indexed konumu (gerçek sütun yoksa bu,
   işaretçiyi en azından "kod başladığı yere" koyar, satırın en başına
   değil). Satır tamamen boşsa 0 döner. */
static inline int diag__first_nonspace(const char *s) {
    int i = 0;
    while (s[i] == ' ' || s[i] == '\t') i++;
    return s[i] ? i : 0;
}

/* Ara: `needle`i `from` konumundan itibaren BUTUN KELIME olarak arar. */
static inline int diag__find_word_from(const char *line, const char *needle, int from) {
    if (!needle || !*needle) return -1;
    size_t nlen = strlen(needle);
    int len = (int)strlen(line);
    if (from < 0) from = 0;
    if (from > len) return -1;
    const char *p = line + from;
    while ((p = strstr(p, needle)) != NULL) {
        int before_ok = (p == line) || !(isalnum((unsigned char)p[-1]) || p[-1] == '_');
        char after = p[nlen];
        int after_ok = !(isalnum((unsigned char)after) || after == '_');
        if (before_ok && after_ok) return (int)(p - line);
        p += 1;
    }
    return -1;
}

/* Iki dize arasindaki OSA mesafesi (Levenshtein + bitisik harf degisimi).
   "cuont" -> "count" 1 duzenleme sayilir, Levenshtein'de 2 olurdu. Kucuk
   girdiler icin yeterli: O(n*m) bellek. */
static inline int diag__lev(const char *a, const char *b) {
    size_t n = strlen(a), m = strlen(b);
    int *d = malloc((n + 1) * (m + 1) * sizeof(int));
    if (!d) return 1 << 20;
#define DLEV(i, j) d[(i) * (m + 1) + (j)]
    for (size_t i = 0; i <= n; i++) DLEV(i, 0) = (int)i;
    for (size_t j = 0; j <= m; j++) DLEV(0, j) = (int)j;
    for (size_t i = 1; i <= n; i++) {
        for (size_t j = 1; j <= m; j++) {
            int cost = (a[i - 1] == b[j - 1]) ? 0 : 1;
            int best = DLEV(i - 1, j) + 1;
            if (DLEV(i, j - 1) + 1 < best) best = DLEV(i, j - 1) + 1;
            if (DLEV(i - 1, j - 1) + cost < best) best = DLEV(i - 1, j - 1) + cost;
            if (i > 1 && j > 1 && a[i - 1] == b[j - 2] && a[i - 2] == b[j - 1]
                && DLEV(i - 2, j - 2) + 1 < best)
                best = DLEV(i - 2, j - 2) + 1;
            DLEV(i, j) = best;
        }
    }
#undef DLEV
    int res = d[n * (m + 1) + m];
    free(d);
    return res;
}

/* `name`e en yakin aday (cands) -- yazim hatasi/bilinen bir ad icin. Esik:
   mesafe <= max(1, uzunluk/3). Esit ada ya da bos adaylara bakmaz. Bulunamazsa
   NULL. Ornek: 'cuont' -> 'count'. */
static inline const char *diag_suggest(const char *name, const char **cands, int n) {
    if (!name || !*name || !cands) return NULL;
    size_t nl = strlen(name);
    /* Kisa adlarda (x, q, i ...) herhangi bir tek harfli degisiklik "benzer"
       sayilir ve yaniltici oneri uretir; bu yuzden 3 karakterden kisa adlara
       oneri yapilmaz. */
    if (nl < 3) return NULL;
    int limit = (int)(nl / 3);
    if (limit < 1) limit = 1;
    int best_d = 1 << 20;
    const char *best = NULL;
    for (int i = 0; i < n; i++) {
        if (!cands[i] || !*cands[i] || strcmp(cands[i], name) == 0) continue;
        int d = diag__lev(name, cands[i]);
        if (d <= limit && d < best_d) { best_d = d; best = cands[i]; }
    }
    return best;
}

/* Ana tani yazdirici (konumlu surum). `col` 1-indexed sutun (0 = bilinmiyor),
   `width` isaretcinin uzunlugu (0 = bilinmiyor, 1 kabul edilir). `focus_word`
   verilirse ve satirda gecerse, isaretci col'a EN YAKIN o kelimenin uzerine
   oturur (ayni ad birden fazla kez gecse bile dogru olan). Sekmeler isaret
   satirinda sekme olarak korunur, boylece caret kaynakla hizali kalir. */
static inline void diag_emit_at(const char *kind, const char *file, int line, int col, int width,
                         const char *headline, const char *focus_word, const char *help) {
    FILE *e = stderr;
    const char *kind_color = (strstr(kind, "error") != NULL) ? DIAG_C_RED : DIAG_C_YELLOW;

    /* Baslik satiri: eski "file:line: kind: msg" formatiyla BIREBIR ayni
       metin (run_tests.sh ve EXPECT-ERROR testleri bunu grep'ler). */
    if (line > 0)
        fprintf(e, "%s%s%s%s:%d: %s: %s%s\n",
                DIAG_C_BOLD, kind_color, file ? file : "<input>", DIAG_C_RESET,
                line, kind, DIAG_C_BOLD, headline);
    else
        fprintf(e, "%s%s%s: %s%s\n", DIAG_C_BOLD, kind_color, kind, DIAG_C_BOLD, headline);
    fprintf(e, "%s", DIAG_C_RESET);

    if (line <= 0) {
        if (help) fprintf(e, "  %s=%s help: %s\n", DIAG_C_BLUE, DIAG_C_RESET, help);
        return;
    }

    char line_text[4096];
    int have_line = diag__read_line(file, line, line_text, sizeof(line_text));

    if (!have_line) {
        char loc[600];
        if (col > 0) snprintf(loc, sizeof(loc), "%s:%d:%d", file ? file : "<input>", line, col);
        else         snprintf(loc, sizeof(loc), "%s:%d", file ? file : "<input>", line);
        fprintf(e, " %s-->%s %s\n", DIAG_C_BLUE, DIAG_C_RESET, loc);
        if (help) fprintf(e, "  %s=%s help: %s\n", DIAG_C_BLUE, DIAG_C_RESET, help);
        return;
    }

    int len = (int)strlen(line_text);
    int w = width > 0 ? width : 1;
    int start = -1;

    if (focus_word && *focus_word) {
        int pos = -1;
        if (col > 0) pos = diag__find_word_from(line_text, focus_word, col - 1);
        if (pos < 0) pos = diag__find_word_from(line_text, focus_word, 0);
        if (pos >= 0) { start = pos; w = (int)strlen(focus_word); }
    }
    if (start < 0) {
        start = (col > 0) ? col - 1 : diag__first_nonspace(line_text);
    }
    if (start < 0) start = 0;
    if (start > len) start = len;
    if (start + w > len) w = (len - start) > 0 ? (len - start) : 1;
    if (w < 1) w = 1;

    /* --> satiri: sutun, isaretcinin gercekten durdugu yer (1-indexed). */
    {
        char loc[600];
        snprintf(loc, sizeof(loc), "%s:%d:%d", file ? file : "<input>", line, start + 1);
        fprintf(e, " %s-->%s %s\n", DIAG_C_BLUE, DIAG_C_RESET, loc);
    }

    char linenum[16];
    snprintf(linenum, sizeof(linenum), "%d", line);
    int gutter = (int)strlen(linenum);
    if (gutter < 3) gutter = 3;

    fprintf(e, " %*s %s|%s\n", gutter, "", DIAG_C_BLUE, DIAG_C_RESET);
    fprintf(e, " %s%*d%s %s|%s %s\n", DIAG_C_BOLD, gutter, line, DIAG_C_RESET,
            DIAG_C_BLUE, DIAG_C_RESET, line_text);
    fprintf(e, " %*s %s|%s ", gutter, "", DIAG_C_BLUE, DIAG_C_RESET);
    /* Caret oncesi: kaynaktaki sekmeleri koru, digerlerini bosluk yap. */
    for (int i = 0; i < start; i++) fputc(line_text[i] == '\t' ? '\t' : ' ', e);
    fprintf(e, "%s", kind_color);
    for (int i = 0; i < w; i++) fputc('^', e);
    fprintf(e, "%s\n", DIAG_C_RESET);

    if (help) {
        fprintf(e, " %*s %s=%s help: %s\n", gutter, "", DIAG_C_BLUE, DIAG_C_RESET, help);
    }
    fputc('\n', e);
}

/* ---------------------------------------------------------------------
   Help-metni eşleştirme tablosu: sem_error/yyerror'a geçirilen mesaj
   metninde (alt dize olarak) bir anahtar geçiyorsa, kullanıcıya kısa bir
   "bir sonraki adım" önerisi eklenir (Rust'ın `= help: ...` satırı gibi).
   Derleyicinin ~90 farklı mesajının HER biri için ayrı ayrı yer
   değiştirmek yerine (ki bu da "tek dosyaya dokun" hedefini bozardı),
   mesajların kendisi hiç değişmeden burada tek bir yerde yakalanıyor.
   Eşleşme yoksa help NULL kalır, sadece çerçeveli konum gösterilir --
   hiçbir hata "eksik" görünmez, sadece bir kısmı ekstra ipucu alır. */
typedef struct { const char *needle; const char *help; } DiagHelp;

static const DiagHelp DIAG_HELP_TABLE[] = {
    /* --- Ozgul eslesmeler: genel olanlardan ONCE gelmeli (ilk eslesme kazanir) --- */
    { "struct/enum type mismatch in declaration",
      "struct/enum tipli degiskene ayni tipte bir deger atanmali; degerin tipini kontrol edin" },
    { "struct/enum type mismatch in assignment",
      "atanan struct/enum degeri degiskenin tipiyle ayni olmali" },
    { "struct/enum type mismatch in argument",
      "argumanin struct/enum tipi, parametrenin tipiyle ayni olmali" },
    { "struct/enum type mismatch in return",
      "return edilen struct/enum, fonksiyonun donus tipiyle ayni olmali" },
    { "struct/enum type mismatch in struct literal field",
      "struct literal alanina, alanin struct/enum tipiyle ayni bir deger verin" },
    { "struct literal type mismatch in declaration",
      "struct literal'in tipi, bildirilen degiskenin tipiyle ayni olmali" },
    { "type mismatch in struct literal field",
      "struct literal alaninin degeri, alanin bildirilen tipiyle uyusmali" },
    { "type mismatch in field assignment",
      "alana atanan deger, alanin bildirilen tipiyle uyusmali" },
    { "type mismatch in dereference assignment",
      "'*p = v': v'nin tipi, p'nin isaret ettigi tiple ayni olmali" },
    { "type mismatch in indexed assignment",
      "dizi/liste elemanina atanan deger, eleman tipiyle uyusmali" },
    { "pointer type mismatch in declaration",
      "isaretci tipleri ayni pointee tipine sahip olmali (ornek: int* ile byte* uyusmaz)" },
    { "pointer type mismatch in assignment",
      "isaretci tipleri ayni pointee tipine sahip olmali (ornek: int* ile byte* uyusmaz)" },
    { "pointer type mismatch in indexed assignment",
      "isaretci tipleri ayni pointee tipine sahip olmali (ornek: int* ile byte* uyusmaz)" },
    { "pointer type mismatch (pointee types differ)",
      "isaretci tipleri ayni pointee tipine sahip olmali (ornek: int* ile byte* uyusmaz)" },
    { "pointer return type mismatch",
      "return edilen isaretcinin pointee tipi, fonksiyonun donus tipiyle ayni olmali" },
    { "argument pointer type mismatch",
      "argumandaki isaretcinin pointee tipi, parametreyle ayni olmali" },
    { "function signature mismatch",
      "fonksiyon degeri atanirken parametre ve donus tipleri birebir ayni olmali" },
    { "conflicting types inferred for type parameter",
      "jenerik tip parametresi ayni cagrida iki farkli tipe baglanamaz; argumanlarin tiplerini esitleyin" },
    { "cannot infer type parameter",
      "jenerik tip parametresi argumanlardan cikarilamadi; onu kullanan bir parametre ekleyin" },
    { "cannot infer a type parameter from a pointer to a struct",
      "struct'a isaretci argumanindan tip cikarilamiyor; degeri (ornek: *p) gecirin" },
    { "expected a pointer argument for a T*",
      "T* parametresine bir isaretci (alloc donusu ya da bir T* degiskeni) gecirilmeli" },
    { "wrong number of arguments in call to generic function",
      "jenerik fonksiyonun parametre sayisi kadar argument verin" },
    { "too many type parameters",
      "bir fonksiyonda en fazla 8 tip parametresi kullanilabilir" },
    { "too many generic instances",
      "programda uretilebilen jenerik kopya sayisi siniri asildi; jenerik kullanimlarini azaltin" },
    { "generic instance name too long",
      "tip adlari cok uzun; daha kisa struct/enum adlari kullanin" },
    { "cannot determine struct type of expression",
      "bu ifadenin struct tipi bilinmiyor; once bir degiskene atayip o degiskenle devam edin" },
    { "array literal cannot mix integer and float elements",
      "dizi/liste sabiti ya tamamen int ya tamamen float elemanlardan olusmali (ornek: 1.0)" },
    { "array literal elements must be integers or floats",
      "dizi sabiti yalnizca int veya float elemanlar icerebilir" },
    { "undefined struct in sizeof",
      "sizeof(T) icin T, tanimli bir struct olmali" },
    { "sizeof(void) is not allowed",
      "void'in boyutu yoktur; sizeof icin somut bir tip verin" },
    { "no such field in struct literal",
      "struct literal'de yalnizca struct tanimindaki alan adlari kullanilabilir" },
    { "duplicate field in struct literal",
      "ayni alan struct literal icinde iki kez verilemez" },
    { "only comparison operators are allowed on enum values",
      "enum degerleriyle yalnizca karsilastirma yapilabilir; sayisal islem icin toInt(x) kullanin" },
    { "cannot compare values of different enum types",
      "farkli enum tipleri birbiriyle karsilastirilamaz" },
    { "relational comparison requires",
      "<, >, <=, >= yalnizca int, float, string veya pointer operandlarla kullanilabilir" },
    { "equality comparison requires",
      "==, != yalnizca int, float, string, bool veya pointer operandlarla kullanilabilir" },
    { "arithmetic operator requires",
      "aritmetik operatorler (+ - * /) int veya float operandlarla calisir" },
    { "'+' requires an integer, float, or string operand",
      "'+' int, float veya string (birlestirme) operandlariyla kullanilabilir" },
    { "'%' requires an integer operand",
      "'%' yalnizca int operandlarla kullanilabilir" },
    { "'**' requires an integer or float operand",
      "'**' (us) int veya float operandlarla kullanilabilir" },
    { "bitwise/shift operator requires an integer operand",
      "&, |, ^, <<, >> yalnizca int operandlarla kullanilabilir" },
    { "unary '-' requires an integer or float operand",
      "tek '-' yalnizca int veya float'a uygulanabilir" },
    { "'!' requires a bool operand",
      "'!' yalnizca bool uzerinde kullanilabilir; bir karsilastirma sonucu ile kullanin" },
    { "only + and - are allowed for pointer arithmetic",
      "isaretcilerle yalnizca p + n ve p - n islemleri yapilabilir" },
    { "only comparison or subtraction allowed between two pointers",
      "iki isaretci arasinda yalnizca karsilastirma veya fark (p - q) yapilabilir" },
    { "++/-- requires an integer or pointer type",
      "++ ve -- yalnizca int veya isaretci degiskenlere uygulanabilir" },
    { "array index must be int",
      "dizi indeksi 'int' tipinde olmali; gerekirse toInt(x) kullanin" },
    { "string/byte-list index assignment requires a byte value",
      "string/liste elemanina atanan deger byte olmali" },
    { "indexed assignment requires a list, string, or pointer",
      "'x[i] = v' yalnizca list, string veya pointer uzerinde calisir; sabit dizi yoktur, std/vec.rapid (vec::Int) kullanin" },
    { "for-in requires a list",
      "'for x in' yalnizca list uzerinde calisir; sayacli dongu veya vec::Int::Len/vec::Int::Get kullanin" },
    { "field access requires a struct variable",
      "'x.alan' yalnizca bir struct degiskeni uzerinde kullanilabilir; isaretcide once (*p) ile degere ulasin" },
    { "field assignment requires a struct variable",
      "'x.alan = v' yalnizca bir struct degiskeni uzerinde kullanilabilir" },
    { "fallible functions cannot return a struct by value yet",
      "': !T' fonksiyonlari henuz struct donduremez; struct'i isaretci ya da cikis parametresiyle dondurun" },
    { "cannot take a reference to a fallible function",
      "': !T' fonksiyonu fonksiyon degeri olarak alinamaz" },
    { "free() of a string literal",
      "free yalnizca alloc ile alinmis bellege uygulanir; metin sabitine uygulanamaz" },
    { "free takes exactly 1 argument",
      "free(ptr): tek argument alir" },
    { "alloc takes exactly 1 argument",
      "alloc(boyut_bayt): tek argument alir" },
    { "push takes exactly 2 arguments",
      "push(liste, deger): iki argument alir" },
    { "push's first argument must be a list variable",
      "push ilk argumani olarak bir list degiskeni almali" },
    { "push's first argument must be a list<int> or list<byte>",
      "push yalnizca list<int> ve list<byte> uzerinde calisir" },
    { "push's second argument must be an int",
      "list<int> icin eklenen deger int olmali" },
    { "push's second argument must be a byte",
      "list<byte> icin eklenen deger byte (veya int) olmali" },
    { "io::out format string must be a string",
      "io::out'un ilk argumani string olmali; tek argumanla io::out(x) da kullanilabilir" },
    { "io::out arguments must be int, byte, or string",
      "io::out yalnizca int, byte veya string argumanlari basar" },
    { "io::open takes exactly 3 arguments",
      "io::open(path, flags, mode): uc argument alir" },
    { "io::open's path argument must be a string",
      "io::open'in ilk argumani (yol) string olmali" },
    { "io::open's flags and mode arguments must be int",
      "io::open'in flags ve mode argumanlari int olmali" },
    { "io::read/io::write take exactly 3 arguments",
      "io::read/io::write(fd, buf, count): uc argument alir" },
    { "io::read/io::write's fd argument must be int",
      "fd argumani int olmali" },
    { "io::read/io::write's count argument must be int",
      "count argumani int olmali" },
    { "io::read/io::write's buf argument must be a pointer or a string",
      "buf argumani bir pointer veya string olmali" },
    { "io::close takes exactly 1 argument",
      "io::close(fd): tek argument alir" },
    { "io::close's fd argument must be int",
      "io::close'un fd argumani int olmali" },
    { "io::errno takes no arguments",
      "io::errno() argument almaz" },
    { "catch default value type does not match",
      "catch varsayilani, cagrinin donus tipiyle ayni olmali" },
    { "catch applied to a call that cannot fail",
      "catch yalnizca ': !T' donduren fonksiyon cagrilarinda kullanilir" },
    { "try applied to a call that cannot fail",
      "try yalnizca ': !T' donduren fonksiyon cagrilarinda kullanilir" },
    { "case value type must match switch subject",
      "case degerinin tipi, switch ifadesinin tipiyle ayni olmali" },
    { "multiple default clauses in switch",
      "bir switch icinde yalnizca bir 'default' olabilir" },
    { "cannot redefine builtin function",
      "yerlesik fonksiyon adi (alloc, free, io::out, ...) yeniden tanimlanamaz; farkli bir ad secin" },
    { "declaration requires an initializer",
      "'var x: T = deger;' bicimde bir baslangic degeri verin" },
    { "dereference assignment requires a pointer",
      "'*p = v' icin p bir isaretci (T*) olmali" },
    { "undefined identifier",
      "bu isim bu kapsamda bilinmiyor; bir 'var'/'const' ile bildirdiniz mi, yoksa yazim hatasi mi kontrol edin" },
    { "undefined struct",
      "bu struct hic tanimlanmamis; adini kontrol edin veya onu tanimlayan dosyayi 'use' ile dahil edin" },
    { "undefined enum",
      "bu enum hic tanimlanmamis; adini kontrol edin veya onu tanimlayan dosyayi 'use' ile dahil edin" },
    { "call to undefined function",
      "bu fonksiyon bu kapsamda bilinmiyor; adini, parametre sayisini, veya gerekli bir 'use' direktifini kontrol edin" },
    { "redeclaration of variable",
      "ayni isim bu kapsamda zaten bildirilmis; farkli bir isim secin veya mevcut bildirimi kaldirin" },
    { "redeclaration of function",
      "ayni imzayla bir fonksiyon zaten var; overload icin parametre tiplerini degistirin" },
    { "cannot assign to const",
      "bu degisken 'const' ile bildirilmis; degistirmek icin 'var' kullanin" },
    { "cannot modify const",
      "bu degisken 'const' ile bildirilmis; degistirmek icin 'var' kullanin" },
    { "type mismatch in declaration",
      "bildirilen tip ile baslangic degerinin tipi uyusmuyor; aciklamayi degistirin veya degeri donusturun (ornek: toInt(x), toFloat(x))" },
    { "type mismatch in assignment",
      "atanan degerin tipi degiskenin tipiyle uyusmuyor; bir donusum fonksiyonu gerekebilir (toInt/toFloat/toDouble/toString)" },
    { "type mismatch in binary expression",
      "ikili islemin iki tarafi da ayni tipte (veya uyumlu sayisal tipte) olmali" },
    { "return type mismatch",
      "return edilen degerin tipi fonksiyonun bildirilen donus tipiyle uyusmuyor" },
    { "missing return value for non-void function",
      "bu fonksiyon bir deger donduruyor; 'return <deger>;' kullanin, tek basina 'return;' yetmez" },
    { "wrong number of arguments",
      "cagrida verilen argument sayisi fonksiyonun bildirimindeki parametre sayisiyla uyusmuyor" },
    { "argument type mismatch",
      "cagridaki bir argumanin tipi, fonksiyonun o parametresi icin bildirilen tiple uyusmuyor" },
    { "if condition must be bool",
      "'if' kosulu bir 'bool' ifadesi olmali; bir karsilastirma kullanin (ornek: x > 0)" },
    { "while condition must be bool",
      "'while' kosulu bir 'bool' ifadesi olmali; bir karsilastirma kullanin (ornek: x > 0)" },
    { "for condition must be bool",
      "'for' dongusunun orta kosulu bir 'bool' ifadesi olmali" },
    { "do-while condition must be bool",
      "'do-while' kosulu bir 'bool' ifadesi olmali" },
    { "break outside of loop",
      "'break' yalnizca bir 'while'/'for'/'do-while' govdesinin icinde kullanilabilir" },
    { "continue outside of loop",
      "'continue' yalnizca bir 'while'/'for'/'do-while' govdesinin icinde kullanilabilir" },
    { "no such field in struct",
      "bu alan adi struct tanimida yok; struct tanimindaki alan adlarini kontrol edin" },
    { "no such member in enum",
      "bu uye adi enum tanimida yok; enum tanimindaki uye adlarini kontrol edin" },
    { "dereference requires a pointer",
      "'*x' yalnizca x bir pointer (T*) oldugunda kullanilabilir" },
    { "address-of operator requires an addressable lvalue",
      "'&x' yalnizca x bir degiskense (bir gecici/ifade degil) uygulanabilir" },
    { "indexing requires a list, string, or pointer",
      "'xs[i]' yalnizca list<T>, string, veya bir pointer (T*) uzerinde calisir" },
    { "index must be int",
      "indeks ifadesi 'int' tipinde olmali; bir donusum gerekebilir (toInt(x))" },
    { "call to fallible function must be wrapped in try or catch",
      "': !T' donduren bir fonksiyonun sonucu asla dogrudan kullanilamaz; 'try cagri' ya da 'cagri catch varsayilan' kullanin" },
    { "try used in a function that cannot fail",
      "'try' yalnizca kendisi de ': !T' ile bildirilmis bir fonksiyonun icinde kullanilabilir" },
    { "try requires a call to a fallible function",
      "'try' yalnizca ': !T' donduren bir fonksiyon cagrisina uygulanabilir, duz bir ifadeye degil" },
    { "fail used in a function that cannot fail",
      "'fail error::X;' yalnizca kendisi ': !T' ile bildirilmis bir fonksiyonun icinde kullanilabilir" },
    { "catch requires a call to a fallible function",
      "'catch' yalnizca ': !T' donduren bir fonksiyon cagrisinin saginda kullanilabilir" },
    { "too many variables",
      "bu fonksiyondaki yerel degisken sayisi derleyicinin milestone siniri olan 64'u asiyor; fonksiyonu kucuk parcalara bolun" },
    { "too many functions",
      "programdaki toplam fonksiyon sayisi derleyicinin MAX_FUNCS sinirini asiyor; src/semantic.c ve src/codegen.c'deki MAX_FUNCS'u (ikisi de AYNI olmali) yukseltip yeniden derleyin" },
    { "expression nested too deeply",
      "ifade MAX_EXPR_DEPTH (400) seviyeden fazla ic ice gecmis; ifadeyi ara degiskenlere bolerek sadelestirin" },
    { "no main function found",
      "her programda parametresiz, void donuslu tam olarak bir 'fn main()' olmalidir" },
    { "main must take no parameters",
      "'main' parametre almaz ve 'void' doner: 'fn main() { ... }'" },
    { "main cannot be declared fallible",
      "'main' ': !T' ile bildirilemez; olasi hatalari fonksiyon icinde 'catch' ile sonlandirin" },
    /* NOT: "C-yardimci \"..." ve "invalid library name" mesajlari BILEREK
       burada DEGIL -- onlar module.c/main.c'nin duz fprintf() cikisi,
       sem_error()/yyerror() uzerinden hic gecmiyor, yani diag_find_help()
       onlari asla goremez; buraya eklenseler olu veri olurlardi (nitekim
       bir zamanlar buradaydilar, diag_selfcheck_help_table() ile bu fark
       edildi). O iki hata zaten kendi fprintf'lerinde yeterince acik;
       Rust-tarzi cerceveye tasimak istenirse module.c/main.c'nin de
       diag_emit() cagirmasi gerekir -- bu, bu tablonun degil, o iki
       dosyanin degisikligidir. */
    { NULL, NULL }
};

/* Sozdizimi (parser) hatalari icin ayri tablo: bison'un verbose mesajlari
   (\"syntax error, unexpected X, expecting Y\") derleme zamaninda degil, calisma
   zamaninda uretilir; bu yuzden semantic.c'ye karsi selfcheck'te denetlenmezler. */
static const DiagHelp DIAG_PARSE_HELP_TABLE[] = {
    { "unknown type name",
      "tip adi, tanimli bir struct/enum veya yerlesik bir tip olmali" },
    { "unexpected end of file",
      "dosya bitti ama bir blok/parantez kapanmadi; '{', '(' veya '[' sayilarini kontrol edin" },
    { "expecting ';'",
      "ifade noktali virgulle bitmemis olabilir; bu satirin ya da bir onceki satirin sonuna ';' ekleyin" },
    { "syntax error",
      "bu noktada beklenmeyen bir token var; bir onceki satirdaki eksik ';', ')' veya '}' olabilir" },
    { NULL, NULL }
};

/* `msg` (ve varsa `name`) icinde DIAG_HELP_TABLE'daki anahtarlardan birini
   arar, ilk eslesmenin help metnini dondurur; hic eslesme yoksa NULL. */
static inline const char *diag_find_help(const char *msg) {
    if (!msg) return NULL;
    for (int i = 0; DIAG_HELP_TABLE[i].needle; i++) {
        if (strstr(msg, DIAG_HELP_TABLE[i].needle)) {
            const char *h = DIAG_HELP_TABLE[i].help;
            return (h && *h) ? h : NULL;
        }
    }
    /* Sozdizimi tablosu: bison'un "syntax error..." mesajlari icin. */
    for (int i = 0; DIAG_PARSE_HELP_TABLE[i].needle; i++) {
        if (strstr(msg, DIAG_PARSE_HELP_TABLE[i].needle)) {
            const char *h = DIAG_PARSE_HELP_TABLE[i].help;
            return (h && *h) ? h : NULL;
        }
    }
    return NULL;
}

/* DIAG_HELP_TABLE eslestirmesi kirilgandir: needle'lar semantic.c'deki
   sem_error() cagrilarinin ILK ARGUMANIYLA (hata mesaji metniyle) birebir
   alt-dize olarak eslesmesi GEREKIR, ama derleyici bunu denetlemez --
   semantic.c'de bir mesaj metni yeniden yazilirsa, bu tablodaki karsilik
   gelen needle sessizce artik hic eslesmez ve o hata bundan boyle help
   satirsiz kalir; ne derleme hatasi ne de calisma-zamani uyarisi olur.

   Bu, gelistirici o deginmeyi fark etsin diye opsiyonel bir runtime
   self-check: RAPIDC_DIAG_DEBUG ortam degiskeni set edildiginde process
   basinda cagrilip, her needle'in semantic.c kaynagi icinde gercekten
   gecip gecmedigini dogrular; kopan varsa stderr'e listeler. Normal bir
   kullanici calistirmasi bunu hic cagirmaz (main() sadece env degiskeni
   setse cagirir), yani normal kullanimda sifir maliyet. semantic.c
   kaynagi bulunamazsa (kurulmus bir binary, kaynaksiz) sessizce atlar --
   bu bir hata degil, sadece kontrolun yapilamadigi anlamina gelir. */
/* diag.h header-only oldugu icin parser.y/parser.tab.c'ye de dahil
   edilir, ama self-check'i yalnizca semantic.c cagirir (bkz.
   semantic_diag_selfcheck()) -- o diger derleme birimlerinde "tanimli
   ama kullanilmiyor" uyarisini bastirmak icin GCC/Clang'in __unused__
   attribute'u kullanilir; bu, fonksiyonu gercekten cagirmayan bir .c
   dosyasinda link hatasina yol acmadan (static oldugu icin zaten
   acmazdi, sadece -Wunused-function'i susturur). */
static inline void diag_selfcheck_help_table(const char *semantic_c_path) __attribute__((unused));
static inline void diag_selfcheck_help_table(const char *semantic_c_path) {
    if (!getenv("RAPIDC_DIAG_DEBUG")) return;

    FILE *f = fopen(semantic_c_path ? semantic_c_path : "src/semantic.c", "r");
    if (!f) {
        fprintf(stderr, "[diag_selfcheck] semantic.c kaynagi bulunamadi, atlaniyor\n");
        return;
    }

    /* Tum dosyayi tek bir buffer'a oku (semantic.c birkaç yuz KB, bu tek
       seferlik gelistirici-modu kontrolu icin sorun degil). */
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0) { fclose(f); return; }
    char *src = malloc((size_t)sz + 1);
    if (!src) { fclose(f); return; }
    size_t n = fread(src, 1, (size_t)sz, f);
    src[n] = '\0';
    fclose(f);

    int stale = 0;
    for (int i = 0; DIAG_HELP_TABLE[i].needle; i++) {
        if (!strstr(src, DIAG_HELP_TABLE[i].needle)) {
            fprintf(stderr,
                "[diag_selfcheck] STALE needle, semantic.c'de artik bulunamiyor: \"%s\"\n",
                DIAG_HELP_TABLE[i].needle);
            stale++;
        }
    }
    free(src);

    if (stale) {
        fprintf(stderr,
            "[diag_selfcheck] %d adet kopmus eslesme bulundu -- bu mesajlar "
            "icin help satiri artik sessizce gosterilmiyor. diag.h'deki "
            "DIAG_HELP_TABLE'i semantic.c'deki guncel mesaj metinleriyle "
            "senkronlayin.\n", stale);
    } else {
        fprintf(stderr, "[diag_selfcheck] tum needle'lar semantic.c ile uyumlu\n");
    }
}

#endif /* RAPIDC_DIAG_H */
