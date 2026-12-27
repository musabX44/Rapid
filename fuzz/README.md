# Fuzzing ve bellek güvenliği testleri

## Sahiplik fuzzing'i (mevcut)

`gen.py` rastgele, tip-doğru rapidc programları üretir. Her deyim hem Rapid koduna
hem bir Python modeline yazılır; model dilin **değer semantiğini** (her atama bağımsız
kopya) temsil eder. Beklenen çıktı üretim sırasında hesaplanır.

    ./fuzz/run_fuzz.sh [başlangıç] [adet]      # varsayılan: 1 200
    python3 fuzz/gen.py <tohum> <dizin>         # tek bir program üret

## M66 bellek güvenliği fuzzing'i

`gen_mem.py` ham işaretçi, `alloc`/`free`, işaretçi aritmetiği, `int**`, `byte*`,
`&yerel`, `&global`, `&alan`, yapı alanı ve döngü içi erişim içeren programlar üretir.

    ./fuzz/run_fuzz_mem.sh [başlangıç] [adet]  # geçerli programlar (varsayılan 1 100)
    ./fuzz/run_fuzz_bad.sh [başlangıç] [adet]  # bilerek hatalı programlar (varsayılan 1 40)
    python3 fuzz/gen_mem.py safe <tohum> <dizin>
    python3 fuzz/gen_mem.py bad  <tohum> <dizin>

- `run_fuzz_mem.sh`: programı ASan + LeakSanitizer ile derler/çalıştırır, çıktıyı
  modelle karşılaştırır. ASan hatası, sızıntı, runtime güvenlik hatası veya çıktı
  farkı = hata.
- `run_fuzz_bad.sh`: her programda tek bir ihlal vardır (use-after-free, sınır dışı,
  çift `free`, iç işaretçiyle `free`, sarkan yerel, null, işaretçi sonu). Program
  sıfırdan farklı çıkışla durmalı, `rapidc: runtime error:` ve beklenen metni
  yazmalı; ASan hatası oluşmamalıdır.

## Dilim güvenliği testleri (T4/T5)

Dilim (`T[]`) ve struct dilimi desteği `tests/m64/` altında sınanır:
`test_m64_slices`, `test_m64_struct_slices`, `test_m64_struct_slice_values`,
`test_m64_global_struct_slice`, `test_m64_global_struct_slice_nested`,
`test_m64_global_slice_assignment`, `test_m64_slice_compile_time_bounds`.
Sabit indeksli derleme hataları `test_m64_slice_const_oob_error`,
`test_m64_slice_const_negative_error`, `test_m64_slice_const_assign_oob_error`
ile; dinamik sınır dışı erişimin temiz runtime hatası `tests/m68/run_m68.sh`
içindeki `slice_oob` senaryosuyla doğrulanır. Normal derlemede dilim indeksi
bölge defteri denetimi çağırmaz; kanıtlanan sabit indeks hiç denetim üretmez.

## Derleyici mutasyon fuzzing'i

    ./fuzz/run_mutate.sh [adet] [tohum]         # varsayılan: 300 1

Mevcut test/örnek kaynaklarını rastgele bozar, `rapidc`'yi ASan+UBSan ile derler ve
her mutanti kısıtlı süreyle derler. Kabul edilen bozuk program normal hata vermeli;
ASan/UBSan, sinyal veya zaman aşımı = hata. Bulunan derleyici hataları:

- `codegen.c`: blok kapsamı biten yerel `char` tamponlarına işaret eden
  `int_norm`/`list_take` sonuçları (4 yerde) — ASan `stack-use-after-scope`.
- `module.c`: yalnız `private` içeren dosya sonunda `scan_top_level`'in NUL'dan
  sonra okumaya devam etmesi — ASan `heap-buffer-overflow`.

## Sahiplik fuzz'ının bulduğu QBE hatası

`run_fuzz.sh` bazı geçerli, döngü ve çağrı içeren büyük programlarda QBE
`rega.c:586 Assertion 'x != -1'` hatası verdi. Kök neden, QBE spill geçişinin
döngü arka kenarında canlı geçiciyi spillerken döngü başlığıyla tutarsız kayıt
haritası bırakmasıydı. `qbe-patches/0002-spill-merge-loop-fix.patch` artık bu
arka kenar durumunu da kapsar; `fuzz/failures/genbad_24` ve `genbad_25` artık
derlenip çalışır.

## Uygulama testleri (ASan)

`tests/m66/test_m66_app_*.rapid` matris çarpımı, halka tampon ve map/string/işaretçi
yükünü çalıştırır. ASan + sızıntı denetimiyle koşmak için:

    ./fuzz/run_apps_asan.sh

Hatalı/şüpheli programlar `fuzz/failures/` altına kopyalanır (düzeltilen derleyici/QBE
hatalarının yeniden üretim dosyaları dahil).
