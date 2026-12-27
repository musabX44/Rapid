# Rapid: musl target (`-target musl`)

Compiles the program as a static musl binary (for environments that expect a
static binary, such as Ranix). The default target remains `-target gnu`
(cc, dynamic glibc).

## Requirements
- `musl-gcc` (Debian/Ubuntu: `apt install musl-tools`), or another compiler via `RAPIDC_MUSL_CC`
- If `musl-gcc` is present, `runtime-musl.o` is built during `make`
  (`make MUSL_CC=...` overrides it)

## Usage
    rapidc program.rapid -target musl -o program
    make test-musl        # run the whole test suite in musl mode

## Static libraries
Every library linked via `link "..."` or `-l` must have a static archive for musl.
If it is missing, an explicit error is reported before compilation starts. The
check is done by attempting a real link (`-print-file-name` does not know musl
directories).

| Library | Musl mode |
|---|---|
| `m`, `pthread` | shipped with musl |
| `sqlite3` (ffi/sqlite3.rapid) | static archive required (below) |
| `curl` (std/net.rapid) | static archive required (below), mbedTLS for TLS |

### sqlite3 (static, musl)
    # unpack the sqlite3 source (Ubuntu: apt-get source sqlite3) into a directory
    ./configure --disable-shared --enable-static CC=musl-gcc CFLAGS="-O2 -DSQLITE_THREADSAFE=1"
    make libsqlite3.la
    cp .libs/libsqlite3.a $(dirname $(musl-gcc -print-file-name=libc.a))/   # musl libdir
    # or: /usr/lib/x86_64-linux-musl/ (Ubuntu)

### libcurl + mbedTLS (static, musl)
Build mbedTLS (3.6.x) with musl: `make lib` + `make install DESTDIR=PREFIX`, then:
    CC=musl-gcc CPPFLAGS="-IPREFIX/include" LDFLAGS="-LPREFIX/lib" \
    LIBS="-lmbedtls -lmbedx509 -lmbedcrypto" \
    ./configure --disable-shared --enable-static --with-mbedtls=PREFIX \
      --without-libpsl --without-zlib --without-brotli --without-zstd \
      --without-nghttp2 --without-libidn2 --disable-ldap --disable-docs --disable-manual
    make -C lib libcurl.la
Because the link model only uses `link "curl"`, the mbedTLS archives are merged
into a single archive with `ar -M` and installed as one. Headers (`curl/*.h`)
must be under the system `/usr/include/curl`.

Notes: mbedTLS needs a CA certificate at runtime; this document covers only
compilation and the HTTP test (HTTPS verification was not tested).

## Memory mode
`-target musl` uses the same memory checks as the hosted runtime. Slices use
the same compile-time checks and zero-cost access model: constant indices are
checked at compile time, dynamic indices keep a single bounds comparison.
The experimental `--reclaim` flag also works on the musl target (generation-tagged
raw blocks; 10M alloc/free peak RSS ~ 13.6 MB); default behavior is unchanged.