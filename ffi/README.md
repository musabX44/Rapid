# FFI örnekleri

C kütüphanelerini iki direktifle kullanın; C yardımcı dosyası yoktur:

- `header "x.h";` — C header'ındaki düz fonksiyon prototiplerini okur ve her biri için
  `extern fn` bildirimi üretir. Aranan yer: önce dosyanın dizini, sonra `/usr/include`
  ve `/usr/local/include`.
- `link "x";` — kütüphaneyi (`-lx`) bağlar.

Örnekler:
- `sqlite3.rapid` — `header "sqlite3.h"` + `link "sqlite3"` (libsqlite3-dev gerekir).

Header okuyucusunun kapsamı: temel C tipleri, stdint tipleri, `size_t`, `T*` (tek
seviye), `char*` (string), `void*` ve opak yapı işaretçileri (`FILE*`); `...` varargs.
Fonksiyon işaretçisi parametreleri, yapı değeriyle dönüş ve `T**` çıktı parametreleri
desteklenmez; bu prototipler sessizce atlanır.
