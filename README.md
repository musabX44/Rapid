# Rapid Dil Referansı

Bu belge `rapidc` derleyicisinin desteklediği **Rapid** dilinin baştan
sona, konuya göre organize edilmiş bir referansıdır (milestone kayıtları
için `README.md`, FFI detayları için `docs/FFI-MANUAL.md`'ye bakın — orada aynı
bilginin çoğu, geliştirme sırasına göre dağınık şekilde bulunur; bu belge
onun yerine dile göre gruplanmış tek bir kaynak olmayı amaçlar).

Rapid, statik tipli, derlenip native x86-64 ikili dosyası (Linux ELF ve
Windows PE) üreten küçük bir sistem programlama dilidir:

```
.rapid → Flex (lexer) → Bison (parser) → AST → Semantic Check → LLVM IR → clang → as/ld (cc üzerinden) → ELF64
```

Kod üretimi doğrudan LLVM IR'e yapılır ve `clang`/`llc` ile derlenir:
`.rapid → ... → codegen_llvm.c → llvmgen.c → LLVM IR → clang → cc → ELF64`
(ayrıntılar: `docs/LLVM.md`). QBE arka ucu kaldırıldı; `--llvm` bayrağı
geriye uyum için kabul edilir (etkisiz).

Diğer bayraklar: `-target musl`, `--freestanding`, `--baremetal`,
`--baremetal-x64`, `--emit-llvm`, `--reclaim`, `--release` ve `--llvm` (ikisi de geriye uyum
no-op'u), `-nostd`. `--release`: Rust seviyesi optimizasyon profili (-O3, LTO (Linux),
march=native, frame-pointer elision). Arka uç LLVM'dir; QBE kaldırıldı. `--baremetal` (AArch64)
artık desteklenmez. Tüm seçenekler önceki davranışlarını korur.

## İçindekiler

0. [API ve isim alanı (namespace) kuralı (ZORUNLU)](API_CONVENTION.md)
1. [Hızlı başlangıç](#1-hızlı-başlangıç)
2. [Sözdizimi temelleri](#2-sözdizimi-temelleri)
3. [Tipler](#3-tipler)
4. [Değişkenler ve sabitler](#4-değişkenler-ve-sabitler)
5. [Operatörler](#5-operatörler)
6. [Kontrol akışı](#6-kontrol-akışı)
7. [Fonksiyonlar](#7-fonksiyonlar)
8. [Diziler ve listeler](#8-diziler-ve-listeler)
9. [String'ler](#9-stringler)
10. [Struct'lar](#10-structlar)
11. [Enum'lar](#11-enumlar)
12. [İşaretçiler (pointer)](#12-işaretçiler-pointer)
13. [`io::` — girdi/çıktı](#13-io--girdiçıktı)
14. [Sistem programlama primitifleri](#14-sistem-programlama-primitifleri)
15. [Modüller (`use`)](#15-modüller-use)
16. [FFI — dış fonksiyonlar](#16-ffi--dış-fonksiyonlar)
17. [Hata mesajları](#17-hata-mesajları)
18. [Bilinen sınırlar](#18-bilinen-sınırlar)
19. [Standart çekirdek kütüphane](#19-standart-çekirdek-kütüphane-stdstdrapid-ve-overload-m41)
20. [Hata yönetimi](#20-hata-yönetimi-m43)

---

## 1. Hızlı başlangıç

**Gereksinimler:** flex, bison, clang (veya llc), cc/gcc, make.

```sh
apt-get install flex bison gcc clang make   # clang/llc LLVM arka ucu icin gerekli
make
./rapidc program.rapid -o program
./program
```

En küçük geçerli program:

```
fn main() {
    io::out("Merhaba, Rapid");
    return;
}
```

Her programda tam olarak bir `main` fonksiyonu olmalıdır (parametresiz,
`void`).

### Proje yapısı

```
rapidc/
├── src/        derleyici kaynakları (lexer.l, parser.y, *.c, *.h)
├── std/        standart kütüphane (std, sys, net, str, math, matrix, vec, ds, map, list, clib)
├── ffi/        FFI örnekleri (header + link)
├── examples/   çalıştırılabilir örnek programlar
├── tests/      test paketleri (tests/m27 ... tests/m72)
├── docs/       kılavuzlar (RAPID-MANUAL, FFI-MANUAL, LLVM, MUSL, FREESTANDING, BAREMETAL) ve tasarım (MEMORY-MODEL)
├── build/      ara derleme çıktıları (.o, üretilmiş parser/lexer); make clean siler
├── rapidc      derleyici ikilisi (kökte: std/ ve runtime'ı yanında arar)
└── runtime*.o  derleyicinin bağladığı çalışma zamanı nesneleri
```

`make clean` ikili dosyaları ve `build/` dizinini temizler.

---

## 2. Sözdizimi temelleri

- Yorumlar: yalnızca tek satır, `// ...`.
- Her statement `;` ile biter (blok gövdeleri `{ }` hariç).
- Blok scoping: `if`/`while`/`for`/`do-while` gövdesinde deklare edilen
  `var`/`const` bloktan çıkınca görünmez.
- Tanımlar (fonksiyon, struct, enum) yalnızca **üst düzeyde** yapılabilir;
  iç içe fonksiyon/struct/enum yoktur.
- Tanımlayıcılar (`IDENT`): `[a-zA-Z_][a-zA-Z0-9_]*`.
- Anahtar kelimeler (rezerve, tanımlayıcı olarak kullanılamaz):
  ```
  extern link header efn fn var const return void null true false
  int bool string byte char int8 int16 int32 int64
  uint8 uint16 uint32 uint64 float double
  struct enum list if else while do for in break continue
  switch case default use as private io
  ```
  Ayrıca derleyici tarafından reserve edilmiş (fonksiyon olarak yeniden
  tanımlanamaz) top-level isimler: `push`, `alloc`, `free`. (`len`, `listCopy`,
  `syscall`, `toInt`, `toString`, `toFloat`, `toDouble` M41'den itibaren
  `std/std.rapid` kütüphanesindedir; bkz. §19.)

---

## 3. Tipler

| Tip | Genişlik | Açıklama |
|---|---|---|
| `int` | 64-bit işaretli | varsayılan tamsayı tipi |
| `byte` | 8-bit işaretsiz | `char` bunun bir alias'ıdır |
| `int8`/`int16`/`int32`/`int64` | 8/16/32/64-bit işaretli | |
| `uint8`/`uint16`/`uint32`/`uint64` | 8/16/32/64-bit işaretsiz | |
| `float` | 32-bit IEEE-754 | |
| `double` | 64-bit IEEE-754 | ondalıklı literal (`3.14`) tek başına buna varsayılır |
| `bool` | — | `true` / `false` |
| `string` | — | heap'te ham `char*` |
| `void` | — | fonksiyon dönüş tipi; `void*` genel işaretçi |
| `T[]` (`int[]`, `byte[]`, `int32[]`, `float[]`, `double[]`, `Point[]`, …) | — | dilim (slice): heap'te `{uzunluk, veri, sahip}` başlığı + veri; değer semantiği; `T` skaler, `string` veya `struct` olabilir |
| `list<int>` / `list<byte>` | — | heap'te büyüyebilen dinamik dizi |
| `T*` | — | işaretçi (herhangi bir `base_type`'a; `void*` genel işaretçi) |
| `T**` | — | işaretçiye işaretçi |
| `T***` | — | üç seviye işaretçi |
| `fn(T1, T2, ...): Tret` | — | fonksiyon değeri / closure |
| `struct AdıX` / `enum AdıX` | — | kullanıcı tanımlı |

**Örtük dönüştürme kuralları:**
- Tamsayı aileleri (`int`/`byte`/`int8..64`/`uint8..64`) birbirleriyle
  aritmetik/karşılaştırma/atama/çağrı bağlamlarında örtük uyumludur (C'nin
  "usual arithmetic conversions"ına yakın: daha geniş kazanır, eşit
  genişlikte işaretsiz kazanır).
- `float`/`double` birbiriyle örtük uyumludur (`float op double` her zaman
  `double`'a genişler).
- **Tamsayı ↔ float/double arasında örtük dönüşüm YOKTUR** — `int + float`
  semantic error verir. Açık dönüşüm `toFloat`/`toDouble` (std) ya da sayısal
  cast (`T(ifade)`) ile yapılır.

---

## 4. Değişkenler ve sabitler

```
var isim: tip = ifade;      // başlatılmış
var isim: tip;               // başlatılmasız (struct/dizi/pointer için de geçerli)
const AD: tip = ifade;       // sabit — atama/++/-- ile değiştirilemez
```

Tip çıkarımı yoktur; `:` sonrası tip her zaman açıkça yazılır (`efn` hariç,
bkz. §7).

---

### Üst düzey (global) değişkenler

```
var sayac: int = 5;          // global, başlatılmış
var oran: double;            // başlatılmasız → 0
const LIMIT: int = -3;       // global sabit
var ad: string = "Rapid";    // global string
var nokta: Point;            // global struct (sıfır ile başlar)
var sayilar: list<int>;      // global liste (boş ile başlar)
var puanlar: int[] = [1, 2, 3];  // global dilim (main içinde kurulur)
var noktalar: Point[] = [Point{x: 1, y: 2}];  // global struct dilimi
private var gizli: int = 1;  // yalnızca bu dosyada görünür (modül)
```

- Desteklenen tipler: `int` ailesi, `byte`, `bool`, `float`, `double`,
  `string`, `struct`, `list<int>`, `list<byte>` ve dilimler `T[]` (skaler,
  `string` ya da `struct` öğeli).
- Başlatıcılar **sabit literal** olmak zorundadır: `5`, `-3`, `1.5`, `'A'`,
  `true`, `"metin"`, struct için `Point{x: 1, y: 2}`, liste/dilim için
  `[1, 2, 3]`. Başlatıcısız global sıfır / boş string / boş liste / sıfırlanmış
  struct ile başlar.
- Struct başlatıcısında alanlar skaler, iç içe struct, `string` veya liste
  olabilir (`Line{a: Point{x: 5, y: 6}, b: Point{x: 7, y: 8}}`). Liste ya da
  string alanı içeren struct'lar yalnızca yereldir; global olamaz.
- Dilim başlatıcıları da sabit literal olmalıdır; iç içe struct literal
  alanları da sabit sayılır (`Outer{p: Inner{a: 1, b: 2}, c: 3}`). Global
  dilimler `main` başında kurulur (veri bloğu + başlık). Global dilime atama
  eski değeri serbest bırakır ve yeni değerin derin kopyasını alır; `g = g;`
  etkisizdir.
- Her fonksiyon gövdesi globallere erişir, atayabilir, `push` ile liste
  büyütebilir ve `++`/`--` uygulayabilir (`const` olanlar hariç).
- Yerel bir değişken (struct dahil) globali gölgeleyebilir; blok bitince
  global tekrar görünür.
- Struct globalleri değer olarak kopyalanır (`var c: Point = nokta;` bağımsız
  bir kopya üretir) ve parametre olarak geçirilebilir.
- `&global` ile bir globalin adresi alınabilir.
- String ve liste globalleri programın başında kendi heap kopyalarını alır;
  atamada eski değer serbest bırakılır.
- `use` ile içe alınan dosyanın globalleri paylaşılır. `private` globaller
  diğer dosyalardan izole edilir (aynı adlı iki private global çakışmaz).
- Sınır: alan olarak liste ya da string içeren struct'lar global olarak
  tanımlanamaz (yerel olarak kullanılabilir).

## 5. Operatörler

**Aritmetik:** `+ - * / %` — `%` yalnızca tamsayı tipleri üzerinde
(`float`/`double` desteklenmez). `+` ayrıca `string` birleştirme için
overload edilmiştir.

**Kuvvet:** `^^` (C'deki `**` değil — `**pp` çift-dereference ile
çakışmasın diye kasıtlı olarak farklı sembol seçildi).

**Karşılaştırma:** `== != < <= > >=` — tamsayı, float/double, `bool`,
`string`, pointer üzerinde çalışır (relational `< <= > >=` pointer için de
geçerlidir). `string` karşılaştırması runtime'da `strcmp` ile yapılır
(sözlük sırası); `==`/`!=` doğrudan içerik eşitliği, `< <= > >=` `strcmp`
sonucunun işaretine göre.

**Mantıksal:** `&& || !` — yalnızca `bool` operand.

**Bit düzeyi:** `& | ^ << >>` — yalnızca tamsayı.

**Atama:** `=` ve bileşik atamalar `+= -= *= /= %= &= |= ^= <<= >>= ^^=`
(hepsi `x OP= e` → `x = x OP e` şeklinde desugar edilir; hedef `IDENT`,
`IDENT[expr]` veya `expr.IDENT` olabilir).

**Artırma/azaltma:** `++` / `--` — yalnızca postfix statement biçiminde
(`x++;`), yalnızca `int` ailesi üzerinde, `const` üzerinde yasak.

**Birli:** `-x` (negatif), `!x` (mantıksal değil), `&x` (adres al), `*x`
(dereference).

**Operatör önceliği** (düşükten yükseğe): `=` < `||` < `&&` < `|` < `^` <
`&` < `== != < <= > >=` (non-assoc) < `<< >>` < `+ -` < `* / %` <
birli `- !` < `^^` < indeksleme `[]` < alan erişimi `.`.

---

## 6. Kontrol akışı

### if / else if / else
```
if (cond) { ... }
else if (cond2) { ... }
else { ... }
```

### while
```
while (cond) { ... }
```

### do-while
```
do {
    ...
} while (cond);
```
Gövde **en az bir kez** çalışır, ardından `cond` `true` olduğu sürece
tekrarlanır. `continue`, gövdenin başına değil doğrudan koşul kontrolüne
atlar (koşul hiçbir zaman atlanmaz). `while (cond);` unutulursa parse
hatası verilir. Tek satırlık bir kısayolu yoktur.

### for (klasik üç parçalı)
```
for (var i: int = 0; i < N; i++) { ... }
```
- `init`: yalnızca `var isim: tip = ifade;` biçiminde bir bildirim olabilir
  (mevcut bir değişkene atama olamaz).
- `post`: yalnızca `isim = ifade`, `isim++` veya `isim--` olabilir.
- `init`'te bildirilen değişken, `for`'un tamamına (init+cond+post+body)
  özel scope'tadır.
- **`for`'un `while` gibi tek satırlık bir kısayolu yoktur** — üç parça da
  (init/cond/post) zorunludur, hiçbiri opsiyonel değildir.

### for-in (dizi/liste gezinme)
```
for (x in xs) { ... }
```
`xs` bir dilim (`T[]`: `byte[]`/`int32[]`/`float[]`/`Point[]`/…) ya da
`list<int>`/`list<byte>` olmalı; `x`, elemanın tipine (döngü gövdesine özel
scope'ta) bağlanır. İçeride `while` + gizli indeks sayacına desugar edilir.
Dilimde uzunluk başlıktan bir kez okunur.

### break / continue
En içteki döngüyü hedefler (`while`/`do-while`/`for`/`for-in`); döngü
dışında kullanımı semantic error'dur.

### switch
```
switch (expr) {
    case v1: ...
    case v2: ...
        break;
    default: ...
}
```
C tarzı fall-through (bir `case`'in sonuna `break` konmazsa bir sonrakine
düşer); en fazla bir `default` olabilir; `case` değer tipi `switch`
subject'iyle eşleşmelidir.

---

## 7. Fonksiyonlar

### Normal fonksiyon
```
fn ad(param1: tip1, param2: tip2): dönüş_tipi {
    ...
    return ifade;
}
```
Dönüş tipi yazılmazsa (`fn ad(params) { ... }`) `void` varsayılır.
`return;` (değersiz) yalnızca `void` fonksiyonda, `return ifade;`
(değerli) yalnızca `void`-olmayan fonksiyonda geçerlidir.

Fonksiyonlar dosyada herhangi bir sırada tanımlanabilir; ileri referans ve
doğrudan/dolaylı recursion serbestçe çalışır (semantic check iki geçişli:
önce tüm imzalar toplanır, sonra gövdeler kontrol edilir).

### efn — tek ifadeli kısayol
```
efn square(x) => x * x;
efn greet(name: string) => "Hello " + name;
```
`efn AD(PARAMS) => IFADE;` parser seviyesinde gövdesi tek bir
`return IFADE;` olan normal bir `fn`'e desugar edilir. Parametreler
tipsiz yazılabilir (varsayılan `int`) ya da açıkça tiplenebilir, aynı
`efn` içinde karışık kullanılabilir. Dönüş tipi ifadenin tipinden
**çıkarılır**. Normal fonksiyonlarla tamamen aynı kurallara tabidir
(yeniden tanımlama/reserved-isim/tip kontrolü).

### private
```
private fn yardimci(...) { ... }
```
Tanımı yalnızca kendi dosyasına kapatır (bkz. §15).

### Fonksiyon değerleri ve closure'lar
```
var op: fn(int): int = square;
io::out(op(5));
op = double;

fn apply(f: fn(int): int, x: int): int { return f(x); }
```
Bare bir fonksiyon adı (parantezsiz) otomatik olarak `fn(...)` tipinde bir
değer sayılır. `fn(x: int) => x + 1` veya `fn(x: int): int { ... }` bir
closure üretir; dış kapsamdaki yereller yakalanır ve heap ortamda tutulur
(oluşturma anındaki değer kopyalanır). `fn(...)` imza kontrolü M40 ile
tutulan fonksiyon için çağrı sitesinde doğrulanır. Reserved builtin'ler
(`push`/`len`/...) ve `extern fn` fonksiyon değeri olarak alınamaz.

### Jenerik fonksiyonlar

```
fn max<T>(a: T, b: T): T {
    if (a > b) { return a; }
    return b;
}

io::out(max(3, 9));      // max__int
io::out(max(2.5, 1.0));  // max__double
```

Tip parametreleri (`<T>`, `<T, U>`) yalnızca fonksiyon tanımında yazılır;
tip değerleri çağrı argümanlarından **çıkarılır**. Açık tip argümanı
(`max<int>(...)`) yoktur.

- Her somut kullanım için ayrı bir kopya üretilir: `max__int`,
  `max__double`, struct değerler için `max__Point`. Aynı tipte ikinci bir
  çağrı mevcut kopyayı yeniden kullanır.
- Şablonlar tanım sırasından bağımsızdır; çağrıdan sonra tanımlanabilir.
- Gövde yalnızca somut kullanımlarda kontrol edilir: hiç çağrılmayan bir
  jenerik fonksiyonun gövdesindeki hatalar raporlanmaz.
- Desteklenenler: ilkel tip ve struct değer parametreleri, `T*` parametresi
  (pointee ilkel tipse), gövdede `sizeof(T)`, `*p = v`, `var x: T`, ve bir
  jenerik fonksiyonun başka bir jenerik fonksiyonu çağırması.
- Sınırlar: `T*` dönüş tipi reddedilir; pointee bir struct olan `T*`
  parametresinden tip çıkarılamaz (değeri geçirin); jenerik `struct` ve
  `enum` yoktur (bkz. §18).

---

## 8. Dilimler (`T[]`) ve listeler

### Dilim (`T[]`)

`T[]` sabit boyutlu bir dizi değil, **değer semantiğine sahip bir dilimdir**
(slice). `T`; `int` ailesi (işaretli/işaretsiz 8–64 bit), `float`, `double`,
`bool`, `string` veya bir `struct` olabilir. Dilim değeri heap'te tutulan
`{uzunluk, veri, sahip}` başlığına işaret eder; veri ayrı bir heap bloğudur.

```
var xs: int[]     = [1, 2, 3];
var bs: byte[]    = [10, 20, 30];
var dbl: double[] = [1.5, 2.5];

xs[0];          // okuma
xs[0] = 10;     // yazma (değer öğe tipine uyumlu olmalı)
len(xs);        // 3 — başlıktaki uzunluk; parametre dilimlerde de çalışır
for (v in xs) { io::out(v); }

struct Point { x: int; y: int; }
var ps: Point[] = [Point{x: 1, y: 2}, Point{x: 3, y: 4}];
ps[0].x = 9;           // struct öğenin alanına atama
var b: Point = ps[0];  // değer kopyası (b.x değişince ps[0].x değişmez)
```

- **Değer semantiği:** atama ve fonksiyona geçirme bağımsız bir değer üretir;
  struct dilimlerinde öğeler de kopyalanır (`b = a;` sonrası `b`'yi değiştirmek
  `a`'yı etkilemez). Derleyici yalnızca son kullanımda ve aynı blokta taşıma
  (O(1)) seçebilir; başlık paylaşımı (görünüm) yoktur, diğer kopyalar veri
  kopyasıdır (O(n)) ve bir kopyadaki her türlü yazma diğerini etkilemez.
- **Dilim literali** (`[1, 2, 3]`, `[Point{...}, ...]`) kendi verisini ve
  başlığını sahiplenir. Bir `list<T>` değeri `T[]` beklenen yere verilirse
  veri her zaman derin kopyalanır (O(n)); liste ile dilim başlık/veri
  paylaşmaz, bu yüzden listeyi sonradan değiştirmek dilimi etkilemez.
- **Dönüş:** yerel sahipli dilim taşınır; parametre ya da ödünç döndürülürse
  kendi verisini kopyalayan yeni bir dilim üretilir.
- **Global dilimler:** `var g: Point[] = [Point{x: 1, y: 2}];` yalnızca sabit
  literal öğelerle (iç içe struct literal alanları dahil) başlatılabilir.
  Veri bloğu ve başlık `main` içinde kurulur; bu yüzden başlatıcıda değişken,
  çağrı ya da aritmetik ifade kullanılamaz. Global dilime atama eski değeri
  serbest bırakır ve yeni değerin kopyasını sahiplenir; `g = g;` etkisizdir.
  Çağrı sonucu ya da dilim literali doğrudan sahiplenilir.
- **Derleme zamanı sınır denetimi:** negatif sabit indeks ve uzunluğu
  derlemede bilinen bir dilimde sınır dışı sabit indeks derleme hatasıdır
  (`slice index is negative/out of bounds (compile-time constant)`). Uzunluğu
  derlemede bilinen dilim, literal ile başlatılmış ya da böyle bir dilimden
  kopyalanmış yerel değişkendir.
- **Sıfır maliyetli erişim:** sınır içi olduğu derlemede kanıtlanan erişim (ör.
  `a[0]`) hiç denetim üretmez. Dinamik indeksli erişim (ör. `a[i]`) tek bir
  işaretsiz karşılaştırma yapar; sınır dışıysa `rapidc: runtime error: index N
  out of bounds (len=M) in slice index` hatasıyla temiz biçimde durur.
- **Döngü sürümlemeli sınır denetimi eleme (M73):** `while (i < n) { ... a[i] ...
  i++ }` kalıbında (LLVM arka ucunda, PGO olmadan) döngü girişinde bir
  kez `i >= 0 && n <= len(a) && a != null` koruması sınanır. Koruma geçerse
  gövde sınır denetimi olmadan çalışır; geçmezse eski denetimli gövde
  çalıştığı için güvenlik garantisi ve hata mesajı değişmez. Yalnız gövde sonu
  `i++`/`i = i + 1` olan ve korunan kapsayıcıyı gövdede değiştirmeyen
  döngülerde uygulanır.
  Dilim başlığı ve verisi derleyicinin sahiplik/taşıma kurallarıyla erişim
  boyunca geçerli tutulur; normal derlemede ayrıca bölge defteri denetimi
  yapılmaz. `--reclaim` modunda etiketli işaretçi doğrulaması için tam denetim
  yolu kullanılır. `len(dilim)` ve `for (v in dilim)` başlıktaki uzunluğu
  doğrudan okur.
- Sıfır başlatılmış bir struct alanı olan boş (null) dilim başlığına erişim
  temiz bir `unsafe memory access` hatası verir.

### Dinamik liste (`list<int>`, `list<byte>`)
```
var xs: list<int> = [1, 2, 3];   // veya [] (boş)
push(xs, 4);        // sona ekler, gerekirse kapasiteyi 2 katına çıkarır
var ys: list<int> = listCopy(xs); // bağımsız derin kopya
len(xs);             // eleman sayısı (başlıktan)
```
Heap'te `[len:8][cap:8][data...]` header'ıyla tutulur. `push`, gerekirse
`xs`'i otomatik olarak yeni pointer'a günceller. `push` derleyici tarafından
reserve edilmiştir; `len`/`listCopy` `std/std.rapid` kütüphanesindedir.

`xs[i]` okuma/yazma ve `for (x in xs)` hem dilimler (`T[]`) hem
`list<int>`/`list<byte>` üzerinde çalışır. `list<T>` yalnızca `int`/`byte`
tutabilir; diğer öğe tipleri için dilim kullanın.

---

## 9. String'ler

```
var s: string = "merhaba\ndunya";   // \n \t \" \\ escape'leri desteklenir
var t: string = s + "!";            // birleştirme (rapidc_strcat)
s == t;  s != t;  s < t;            // strcmp tabanlı karşılaştırma
s[i];                                 // byte okuma (yazma yok)
len(s);                               // strlen
toInt(s);      // string -> int
toString(42);  // int/byte -> string
```

---

## 10. Struct'lar

```
struct Point {
    x: int;
    y: int;
}

fn main() {
    var p: Point = Point { x: 1, y: 2 };
    io::out(p.x);
    p.x = 5;
}
```
Alanlar `;` veya `,` ile ayrılır — **her alandan sonra** (son alan dahil)
bir ayraç gerekir; sondaki ayracı atlamak parse hatası verir. Struct
literal alan sırası bildirim sırasıyla aynı olmak zorunda değildir.
`private struct` ile dosyaya kapatılabilir. Alan erişimi zincirlenebilir
(`o.inner.a`), iç içe struct alanları desteklenir.

---

## 11. Enum'lar

```
enum Color {
    Red,
    Green,
    Blue = 10
}

var c: Color = Color::Blue;
```
Üye değeri verilmezse önceki üyeden +1 (ilk üye 0'dan başlar). `private
enum` ile dosyaya kapatılabilir.

---

## 12. İşaretçiler (pointer)

```
var x: int = 42;
var p: int* = &x;      // adres al
var pp: int** = &p;    // pointere pointer
var ppp: int*** = &pp; // üç seviye pointer

*p;          // dereference (okuma)
*p = 100;    // dereference (yazma)
**pp;        // çift dereference
***ppp;      // üçlü dereference
```
`T*` herhangi bir `base_type`'a uygulanabilir. `void*` herhangi bir `T*` ile
örtük uyumludur (atama, argüman, dönüş, karşılaştırma); `void*` üzerinde
dereference, indeksleme ve pointer aritmetiği reddedilir. `T**` ve `T***`
desteklenir. İki pointer
`==`/`!=`/`< <= > >=`/`-` (fark) ile karşılaştırılabilir; pointee tipleri
farklıysa (biri `null` değilse) semantic error. `null`, herhangi bir `T*`
ile karşılaştırılabilir (kendi sabit pointee tipi yoktur).

`&`, yalnızca "adreslenebilir" bir lvalue'ya (int/byte gibi
`type_ptr_ok()` tipinde bir değişkene) uygulanabilir — `float`/`double`
lvalue'ların adresi alınamaz.

### 12.1 Pointer aritmetiği (C semantiği)

`T*` ile `int` arasında `+`, `-` (ve ters sıralama `int + T*`) desteklenir;
`T* - T*` iki pointerun arasındaki **eleman** sayısını verir (byte farkı değil).
İşletme, pointerin gösterdiği tipe göre ölçeklenir — yani `p + 1`, `p`'nin
gösterdiği türün byte cinsinden boyutu kadar ileri gider (`int*` için 8,
`byte*` için 1). `p++`/`p--` da aynı ölçeklendirme kurallarıyla çalışır.

```
var a: int[] = [10, 20, 30, 40, 50];
var p: int* = &a[0];
io::out(*(p + 1));   // 20  — ölçeklendirilmiş: a[1]
io::out(*(2 + p));   // 30  — int + T* da geçer
var q: int* = p + 3;
io::out(q - p);      // 3   — eleman farkı
p++;
io::out(*p);         // 20
```

Ayrıca `T*` üzerinde doğrudan `p[i]` okuma/yazma da desteklenir (C'deki
`p[i]` == `*(p+i)` eşdeğeri), ölçeklendirme aynı kuralla yapılır:

```
io::out(p[1]);        // a[1] == 20
p[2] = 300;           // a[2]'yi yazar (p a[0]'da iken)
io::out(a[2]);        // 300
```

Yalnızca `+` ve `-` kullanılabilir; `int - T*` (ters yönlü çıkarma) ve
işaretçilerle `*`/`/`/`%` gibi diğer aritmetikler semantic hatasıdır — bu,
C'nin aynı kısıtlamalarını yansıtır.

---

## 13. `io::` — girdi/çıktı

```
io::out(x);                        // tek değer + newline
io::out("Merhaba, {}! Yas: {}", name, 25);  // {} yer tutuculu format
var line: string = io::in();       // stdin'den bir satır oku (trailing \n atılır)
```
Çok argümanlı `io::out(fmt, ...)`, `fmt` içindeki her `{}`'yi sırasıyla
argümanlarla değiştirir (int/byte/string karışık olabilir; **float/double
desteklenmez** bu formda — yalnızca tek argümanlı `io::out(f)` float
basar, `%g` formatıyla).

**Dosya G/Ç (ham syscall wrapper'ları):**
```
io::open(path: string, flags: int, mode: int): int   // fd döner, hata: negatif
io::read(fd: int, buf: byte*|int*|string, count: int): int
io::write(fd: int, buf: byte*|int*|string, count: int): int
io::close(fd: int): int
io::errno(): int   // son io:: çağrısının errno'su (yalnızca başarısızlıkta anlamlı)
```
Yaygın flag değerleri (dilde henüz sabit yok, ham int girilir):
`O_RDONLY=0 O_WRONLY=1 O_RDWR=2 O_CREAT=64 O_TRUNC=512 O_APPEND=1024`
(bit-or ile birleştirilir, örn. `O_WRONLY|O_CREAT|O_TRUNC = 577`).

---

## 14. Sistem programlama primitifleri

```
var p: int* = alloc(64);   // malloc benzeri, byte cinsinden boyut
*p = 42;
free(p);

var pid: int = syscall(39, 0, 0, 0, 0, 0, 0);  // ham Linux syscall (SYS_getpid)
```
`syscall`, 1 (yalnızca numara) ile 7 (numara + 6 argüman) arasında int
argüman alır. `alloc`/`free`/`syscall` reserve isimlerdir.

**Bellek güvenliği:** Derleyici tüm heap bloklarını (alloc, liste, string,
dilim, map/array) ve `&yerel`/`&global` adres bölgelerini çalışma zamanı kayıt
defterinde izler. Ham `T*` okuma/yazması, liste ve string indeksleme
doğrulanır; null, sınır dışı, serbest bırakılmış (use-after-free) veya
bilinmeyen adres temiz bir `unsafe memory access` hatası verir. Dilimlerde
sabit indeksler derlemede denetlenir; kanıtlanan erişim sıfır denetimlidir,
dinamik indeks tek işaretsiz karşılaştırma kullanır (bkz. §8).

Dilin **varsayılan bellek modeli nesil etiketli geri kazanımdır**: serbest
bırakılan bloklar karantinaya alınmadan hemen yeniden kullanılır ve ham
`alloc` işaretçisi üst 16 bitte 16-bit nesil (generation) etiketi taşır.
Eski nesle ait erişim veya `free` `use after free` / `double free` hatası
verir; blok yeniden kullanılsa bile eski işaretçi yeni veriyi okuyamaz. Liste,
string, dilim ve runtime blokları aynı havuza bağlıdır. `extern fn` (C FFI)
çağrılarına giden işaretçilerin nesil etiketi kodgen tarafından temizlenir;
C tarafı her zaman ham adres görür. 10M alloc/free döngüsünde tepe RSS
yaklaşık 13.6 MB'dır. `--reclaim` bayrağı geriye uyum için
kabul edilir (etkisiz). Freestanding/baremetal hedeflerde nesil etiketi yoktur
(`rapidc_alloc_tagged` = `rapidc_alloc`).

---

## 15. Modüller (`use`)

```
use "dosya.rapid";              // içe aktar (kaynak-seviyesi önişlemci)
use "dosya.rapid" as takma_ad;  // alias altında içe aktar
```
`use`, `main.c` içinde `yyparse()` çağrılmadan önce çalışan bir metin
birleştirme adımıdır — lexer/parser bunun tek dosya olduğunu bilmez.
Aynı dosya birden fazla yerden `use` edilirse yalnızca bir kez dahil
edilir (diamond import); döngüsel `use` derleme zamanında reddedilir.

Alias'lı içe aktarımda, o dosyanın public üst-seviye isimleri yalnızca
`takma_ad::isim` ile erişilebilir:
```
use "vecmath.rapid" as vm;
io::out(vm::add(3, 4));
```

`private fn`/`efn`/`struct`/`enum`, tanımı yalnızca kendi dosyasına
kapatır — `use` eden başka bir dosya (alias ile bile) erişemez. Bir
modülün kendi `main`'i, entry-point dosyası dışında her zaman örtük
private kabul edilir (iki dosyanın `main` çakışması olmaz).

`use` yolları kullanan dosyaya göre relative'dir (mutlak yol da kabul
edilir).

---

## 16. FFI — dış fonksiyonlar

Ayrıntılar için `docs/FFI-MANUAL.md`; kısa özet:

### extern fn — C fonksiyonu bildirimi
```
extern fn strlen(s: string): int;
extern fn printf(fmt: string, ...): int;   // varargs: sondaki `, ...`
extern fn exit(code: int): void;
```
Gövdesiz, `;` ile biter, dönüş tipi her zaman açık yazılmalıdır. Yalnızca
doğrudan isimle çağrılabilir (fonksiyon değeri olarak alınamaz).

### link — harici kütüphane linkleme
```
link "m";          // -lm
extern fn sqrt(x: double): double;
```
Son `cc` link komutuna `-l<isim>` ekler.

### header — C prototiplerini içe aktarma

```rapid
header "libc_subset.h";   // C header'ındaki prototipler extern fn olur
link "m";                 // kütüphaneyi bağla
```

C yardımcı dosyası yoktur. Ayrıntılar ve desteklenen tipler için
`docs/FFI-MANUAL.md` ve `docs/RAPID-MANUAL.md` bölümüne bakın.


### keyword — yeniden adlandırılabilir FFI kısayolu
```
keyword sqrt(x: double): double  => extern "sqrt" from "m";
keyword httpGet(url: string, out_status: int*): string
    => extern "rapidc_http_get";
```
`keyword AD(...) => extern "csembol" [from "kütüphane"];`, derleyici
koduna dokunmadan, saf metinsel bir genişletme adımında (`module.c`)
`link` + `extern fn` (+ isim farklıysa bir `efn` forwarding wrapper'ı)
çiftine dönüştürülür. `use` edilen bir dosya içinde tanımlanabilir —
yani bir "FFI keyword kütüphanesi" ayrı `.rapid` dosyasında toplanıp
projeler arasında paylaşılabilir. Standart kütüphane bunun üstüne
kuruludur: `std/math.rapid` (libm, 28 fonksiyon), `std/net.rapid`
(libcurl üzerinden basit HTTP GET).

---

## 17. Hata mesajları

`rapidc`, kaynağı iki aşamada denetler:

**Syntax hataları (parser):** `dosya:N: parse error: mesaj` biçiminde,
dosya yolu ve satır numarasıyla basılır (M42; `use` ile içe alınan
dosyalarda da o dosyanın kendi satırı). Parser bir syntax hatasında tamamen durmaz —
bozuk statement/tanımı bir sonraki `;` veya `}`'a kadar atlayıp
dosyanın geri kalanını parse etmeye devam eder, böylece tek çalıştırmada
birden fazla syntax hatası birden raporlanabilir. Herhangi bir syntax
hatası varsa derleme yine de `parse failed` ile başarısız sonuçlanır.

**Semantic hataları (M42):** `dosya:N: semantic error: mesaj: isim` biçiminde
basılır. Konum, hatanın bulunduğu en içteki ifade/statement'ın satırıdır;
birkaç satıra yayılan ifadelerde son tokenin satırı gösterilebilir. Konumu
olmayan nadir hatalar (ör. `no main function found`) eski biçimde
(`semantic error: mesaj: isim`) basılır.
Semantic check de ilk hatada durmaz, bulduğu tüm hataları biriktirip
hepsini raporladıktan sonra `semantic check failed` ile başarısız olur.

---

## 19. Standart çekirdek kütüphane: `std/std.rapid` ve overload (M41)

```
// len, listCopy, toInt, toString, toFloat, toDouble, syscall: use satırı GEREKMEZ,
// std/std.rapid her programa otomatik dahil edilir (kapatmak için: rapidc ... -nostd)
io::out(toInt("42") + len("abc"));   // öneksiz (legacy yazım)
io::out(std::toString(7));           // önek opsiyonel
```
Kütüphane `module std global;` ile yazılmıştır: isimleri mangle edilmez, `std::`
öneki silinir. Açık `use "std/std.rapid" as s;` ek bir önek olarak (`s::toInt`) çalışır.
Açık `use` yolu göreli bulunamazsa `rapidc`'nin dizininde aranır.

**Overload:** ayni adda, parametre tipleri farklı birden fazla `fn`/`efn` tanımlanabilir:
```
fn show(x: int): string    { return "int"; }
fn show(x: string): string { return "str"; }
```
Seçim argüman tiplerine göre yapılır (tam eşleşme, tamsayı/float uyumundan önce gelir;
eşitlikte ilk tanım). Aynı imza `redeclaration` hatasıdır; `extern fn` overload edilemez.
Overload'lu bir ismin bare adı (`var f: fn(int): int = show;`) ilk tanıma bağlanır.

Derleyicide kalan icsel fonksiyonlar: `push`, `alloc`, `free`, `toInt(enum)`.

### 19.1 Kütüphane ekleri (`std/`)

Standart kütüphane hiyerarşik `modül::AltModül::Fonksiyon(...)` (PascalCase)
API'si kullanır; tam imza listesi `AGENTS.md` ve `API_CONVENTION.md` içindedir.
Dosyalar: `std/std.rapid`, `sys.rapid`, `net.rapid`, `str.rapid`, `math.rapid`,
`matrix.rapid`, `vec.rapid`, `ds.rapid`, `map.rapid`, `list.rapid`, `clib.rapid`, `simd.rapid`.
Örnekler: `std::Conv::ToInt(s)`, `sys::File::Read(path)`, `str::Edit::Trim(s)`,
`math::Sqrt(x)`, `vec::Int::Push(v, x)`, `ds::Stack::Top(s)`,
`matrix::Get(m, r, c)`, `map::StrInt::Set(m, k, v)`, `list::Sort(xs)`.

---

## 18. Bilinen sınırlar

- Dilimlerde sınır denetimi yalnızca derlemede kanıtlanan sabit indeksler
  için tamamen kalkar. Dinamik indeks (`a[i]`) çalışma zamanında tek bir
  karşılaştırma yapar; sınır dışı erişim temiz hata verir (Rust'taki gibi).
  Dilim uzunluğu derlemede bilinmiyorsa (fonksiyon parametreleri, çağrı
  sonuçları, uzunluğu bilinmeyen bir dilimden atamalar) sabit indeks de
  çalışma zamanında denetlenir.
- Dilimler ham işaretçiden üretilemez ve `null` dilim değeri yoktur (tür
  sistemi `null`'ı dilime atamayı reddeder; sıfır başlatılmış struct
  alanındaki dilim erişimi temiz hata verir). Dilim sahipliği derleyicinin
  kopyala/taşı kurallarıyla yönetilir; kullanıcıya açık ömür (lifetime) ya da
  ödünç (borrow) sözdizimi yoktur.
- `float`/`double` için: pointer yok, `++`/`--` yok, `list<T>` eleman
  tipi olarak yok (dilimlerde `float[]`/`double[]` desteklenir), çok argümanlı
  `io::out(fmt, ...)` içinde desteklenmiyor, tamsayı tiplerine örtük
  dönüştürülmüyor.
- `int8..64`/`uint8..64` için işaretçi (`int32*` gibi) yok — yalnızca
  `int*`/`byte*`.
- `fn(...)` closure'ları yakaladıkları değerleri kopyalar; `extern fn`
  fonksiyon değeri olarak alınamaz.
- `array`/`struct`'ı by-value bir `extern fn`'e geçirmek/döndürmek C ABI
  uyumu garanti edilmeden test edilmemiştir.
- Jenerik fonksiyonlarda açık tip argümanı (`f<int>(...)`) yoktur; `T*`
  dönüş tipi reddedilir; pointee struct olan `T*` parametresinden tip
  çıkarılamaz; jenerik `struct`/`enum` yoktur (bkz. §7).
- Semantik hata mesajlarında satır numarası ve kaynak satırı vardır
  (`dosya:satır: semantic error: ...`); konumu olmayan nadir hatalar
  (ör. `no main function found`) yalnızca mesaj basar.


---

## 20. Hata yönetimi (M43)

Hata yönetimi, Zig'deki "error union" modelinin sade bir uyarlamasıdır: istisna
(exception) yoktur, gizli kontrol akışı yoktur ve bir hatayı **yok saymak
derleme hatasıdır**.

### Söz dizimi

```
fn parse(s: string): !int {          // `!T`: int döner VEYA hata verir
    if (len(s) == 0) { fail error::Empty; }
    return toInt(s);
}

fn twice(s: string): !int {
    var v: int = try parse(s);       // hata varsa AYNI hatayla buradan da çık
    return v * 2;
}

fn main() {
    io::out(twice("21") catch 0);    // hata varsa varsayılan değer: 42
    io::out(twice("") catch -1);     // -1
    io::out(errname(lasterr()));     // "Empty"
}
```

| Yapı | Anlamı |
|---|---|
| `: !T` | Fonksiyon `T` döndürebilir ya da hata verebilir (`!void` de olur). |
| `fail error::Ad;` | Bu fonksiyondan `Ad` hatasıyla çık. Yalnızca `: !T` fonksiyonda geçerli. |
| `try çağrı` | Hata varsa aynı hatayla geri dön; yoksa değeri ver. Yalnızca `: !T` fonksiyonda. |
| `çağrı catch varsayılan` | Hata varsa hatayı "yakala" ve `varsayılan`ı kullan (yalnızca hata olursa değerlendirilir). `!void` çağrıda varsayılan yalnızca yan etki içindir (`f() catch io::out("hata");`). |
| `error::Ad` | Hata değeri (bir `int` kodu, ≥ 1). İlk kullanımda otomatik tanımlanır. |
| `lasterr()` | En son `catch` ile yakalanan hatanın kodu (`std`'den; hiç yakalanmadıysa 0). |
| `errname(kod)` | Hata kodunun adı (`error::Empty` → `"Empty"`). |

`catch` en düşük öncelikli ikili işleçtir (`a() catch b + c` = `a() catch (b + c)`).
`try` tekli işleç gibi sıkı bağlanır (`try a() + try b()` = `(try a()) + (try b())`).

### Derleyicinin zorladığı kurallar

- Hata dönebilen bir çağrı **yalnızca** `try` veya `catch` ile kullanılabilir.
  `var x: int = parse(s);` ve tek başına `parse(s);` semantic hatadır.
- `try` ve `fail`, yalnızca kendisi `: !T` olan fonksiyonda geçerlidir.
  `main` `!T` olamaz: hataları `catch` ile bitirmelisin.
- `try`/`catch` yalnızca hata dönebilen bir **çağrıya** uygulanır.
- `catch` varsayılanının tipi çağrı sonucuyla uyumlu olmalıdır (`double` sonuç için `1` değil `1.0`).
- Hata dönebilen fonksiyon fonksiyon değeri olarak alınamaz (`var f: fn(): int = p;` hatadır).
- `: !T` ile struct değer dönülemez (şimdilik); `extern fn` hata dönemez.

### Nasıl çalışır

Hata dönen fonksiyon, hata anında global `rapid_err` değişkenine sıfırdan farklı
kodu yazıp boş değer döndürür. `try` çağrıdan sonra bu değişkene bakar ve doluysa
fonksiyondan çıkar; `catch` kodu `rapid_last`'a taşıyıp temizler. Derleyici,
hata dönebilen çağrıların `try`/`catch` dışında kullanılmasına izin vermediği için
normal kodda `rapid_err` her zaman 0'dır. Maliyet: hata dönebilen her çağrıdan sonra
bir bellek okuması ve bir dallanma; ek tahsis yok, `unwinding` yok, çalışma zamanında
tür bilgisi yok.

### Sınırlar (bilinçli veya henüz yapılmadı)

- Hatanın bir **yükü (payload)** yoktur, yalnızca kodu ve adı vardır; `catch |e|` ile
  bağlama yok, bunun için `lasterr()` kullanılır (en son yakalananı verir).
- Hata adları bildirilmez: `error::Ad` ilk kullanımda tanımlanır ve tüm modüllerde
  **tek ortak ad uzayındadır**. Yazım hatası (`error::NotFond`) sessizce yeni bir hata olur.
- Hata durumu (`rapid_err`/`rapid_last`) thread-yerel değildir; `try`/`catch`
  ve `fail` eşzamanlı thread'lerde paylaşılan hatayı etkileyebilir.
- `defer` blok/return/break/continue/fail çıkışlarında LIFO çalışır; `defer`
  içinde `return`/`break`/`continue`/`fail` ve iç içe `defer` yasaktır.
- `thread::spawn(fn)` 0 parametreli bir fonksiyon değeri alır ve `int` handle
  döndürür; `thread::join(h)` sonucu (`int`/`bool`/`byte`/`void`) döndürür.
  Hosted runtime pthread kullanır; freestanding/baremetal'de thread yoktur.
