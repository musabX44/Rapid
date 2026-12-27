#include "ast.h"
#include "semantic.h"
#include "codegen_llvm.h"
#include "llvmgen.h"
#include "module.h"
#include "compiler.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mem.h"
#include "platform.h"

extern FILE *yyin;
int yyparse(void);

/* Convenience wrapper for an embedder (LSP, watch-mode, build-server) that
   wants to reset the whole compiler's per-compile state with one call
   instead of relying on each stage to reset itself at its own entry
   point. A normal one-shot CLI run (this file's own main(), below) never
   calls this: module_reset()/ast_reset()/semantic_reset()
   already run automatically at the top of resolve_modules(), just before
   yyparse(), semantic_check(), and codegen_emit_llvm() respectively, which is
   enough for a fresh process where every global starts zeroed anyway.

   Order follows the pipeline (modules -> parse -> semantic -> codegen) for
   readability; no stage's reset here actually depends on an earlier one
   having run first. Does NOT touch module.c's process-level config (home
   dir / auto-std / allow-C-yardimci) -- see module_reset()'s own comment for
   why; call module_set_home() etc. again if an embedder needs to change
   that between compiles. */
void compiler_reset(void) {
    module_reset();
    ast_reset();
    semantic_reset();
}

/* M5: directory containing the running rapidc executable, so runtime.o can
   be located regardless of the caller's current working directory. */
/* musl hedefi (-target musl): cc yerine musl-gcc -static, runtime-musl.o,
   ayrı C-yardimci .o adları. Ortam değişkeni RAPIDC_MUSL_CC ile derleyici değiştirilebilir. */
static int g_target_musl = 0;
/* --freestanding: libc'siz (-nostdlib) ikili; runtime_freestanding.c kullanilir. */
static int g_freestanding = 0;
/* --baremetal-x64: OS'siz x86_64 ikili (qemu pc). g_freestanding'i de acar;
   hedef amd64, linker script ve runtime-baremetal-x86_64.o kullanilir. */
static int g_baremetal = 0;
/* --reclaim: deneysel nesil etiketli bellek geri kazanimi (varsayilan kapali). */
static int g_reclaim = 1; /* M74: varsayilan bellek modeli (nesil etiketli geri kazanim) */
static int g_release = 0;  /* --release: Rust seviyesi optimizasyon profili (-O3, LTO, march=native) */
/* --emit-llvm: yalnizca LLVM IR (.ll) dosyasini -o yoluna yaz. */
static int g_emit_llvm = 0;
static const char *g_sanitize = NULL;
/* komut satirindaki -l<name> isimleri (musl on kontrolu icin) */
static const char *g_cli_libs[64];
static int g_cli_lib_n = 0;

static const char *target_cc(void) {
    if (g_sanitize && *g_sanitize) return "clang";
    if (!g_target_musl) return "cc";
    const char *env = getenv("RAPIDC_MUSL_CC");
    return (env && *env) ? env : "musl-gcc";
}

static const char *baremetal_cc(void) {
    const char *env = getenv("RAPIDC_BAREMETAL_CC");
    if (env && *env) return env;
    return "cc";
}

static void get_exe_dir(char *buf, size_t bufsz) {
    plat_exe_dir(buf, bufsz);
}

/* SECURITY: external tools (clang, cc) are run with fork()+execvp() on an
   explicit argv array, never through system()/sh -c. Anything that reaches
   this compiler from outside -- `link "..."` / `C-yardimci "..."` directives in a
   (possibly third-party) .rapid file, `-l`/`-obj`/`-o` on the command line --
   is therefore a single, inert argv element and can never be interpreted as
   shell syntax (`;`, `&&`, backticks, $(...), ...). */
typedef struct {
    char **v;
    int n, cap;
} Argv;

static void argv_push(Argv *a, const char *s) {
    if (a->n + 2 > a->cap) { /* room for this entry + the NULL terminator */
        a->cap = a->cap ? a->cap * 2 : 16;
        a->v = realloc(a->v, (size_t)a->cap * sizeof(char *));
        if (!a->v) { perror("rapidc"); exit(1); }
    }
    a->v[a->n] = strdup(s);
    if (!a->v[a->n]) { perror("rapidc"); exit(1); }
    a->n++;
    a->v[a->n] = NULL;
}

/* A path argument must never be mistaken for an option by cc/clang: prefix
   "./" to anything starting with '-'. */
static void argv_push_path(Argv *a, const char *path) {
    if (path[0] == '-') {
        size_t n = strlen(path) + 3;
        char *tmp = malloc(n);
        if (!tmp) { perror("rapidc"); exit(1); }
        snprintf(tmp, n, "./%s", path);
        argv_push(a, tmp);
        free(tmp);
    } else {
        argv_push(a, path);
    }
}

static void argv_free(Argv *a) {
    for (int i = 0; i < a->n; i++) free(a->v[i]);
    free(a->v);
    a->v = NULL;
    a->n = a->cap = 0;
}

/* Library names for -l<name>: letters, digits and _ . + - : only (':' allows
   the `-l:libfoo.so.1` form). Rejects whitespace and every shell
   metacharacter outright with a clear message instead of handing garbage to
   the linker. */
static int valid_lib_name(const char *n) {
    if (!n || !*n) return 0;
    for (const char *p = n; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '.' ||
              c == '+' || c == '-' || c == ':'))
            return 0;
    }
    return 1;
}

static void argv_push_lib(Argv *a, const char *name) {
    size_t n = strlen(name) + 3;
    char *tmp = malloc(n);
    if (!tmp) { perror("rapidc"); exit(1); }
    snprintf(tmp, n, "-l%s", name);
    argv_push(a, tmp);
    free(tmp);
}

/* Echo the command the way a shell would need it quoted (for the "+ ..."
   trace only -- nothing is ever re-parsed from this string). */
static void print_quoted(const char *s) {
    int safe = *s != '\0';
    for (const char *p = s; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || strchr("_-./=:,+@%", c))) {
            safe = 0;
            break;
        }
    }
    if (safe) { fputs(s, stderr); return; }
    fputc('\'', stderr);
    for (const char *p = s; *p; p++) {
        if (*p == '\'') fputs("'\\''", stderr);
        else fputc(*p, stderr);
    }
    fputc('\'', stderr);
}

/* Checks each directory in $PATH for an executable file named `name`,
   the same resolution execvp() itself would do, so we can report a
   missing tool (clang) with a specific, actionable message BEFORE forking
   and getting a generic non-zero exit back. Does not itself run `name`. */
static int command_exists_on_path(const char *name) {
    const char *path_env = getenv("PATH");
    const char *def_path = "/usr/bin:/bin";
#if defined(_WIN32)
    def_path = "C:\\Windows\\System32";
#endif
    if (!path_env || !*path_env) path_env = def_path;
    char sep[2] = { plat_path_sep(), '\0' };
    char *path_copy = strdup(path_env);
    int found = 0;
    char *saveptr = NULL;
    for (char *dir = plat_strtok_r(path_copy, sep, &saveptr); dir; dir = plat_strtok_r(NULL, sep, &saveptr)) {
        char candidate[PATH_MAX];
        if (snprintf(candidate, sizeof(candidate), "%s/%s", dir, name) >= (int)sizeof(candidate))
            continue;
        if (plat_access_x(candidate)) { found = 1; break; }
    }
    free(path_copy);
    return found;
}

static int run_argv(Argv *a) {
    fputs("+", stderr);
    for (int i = 0; i < a->n; i++) {
        fputc(' ', stderr);
        print_quoted(a->v[i]);
    }
    fputc('\n', stderr);
    fflush(stderr);

    return plat_run_argv(a->n, a->v);
}

/* Creates a unique, unpredictable, 0600 temp file (mkstemp) instead of the
   old guessable /tmp/rapidc_<pid>.* names, which another local user could
   pre-create as a symlink. */
/* -target musl icin: derleyici calistirilabilir mi (yol veya PATH adi). */
static int target_tool_available(const char *cc) {
    if (strchr(cc, '/') || strchr(cc, '\\')) return plat_access_x(cc);
    return command_exists_on_path(cc);
}

/* Windows'ta LTO, lld (LLVM linker) varsa etkinlestirilir; MinGW ld
   LTO eklentisi tasimaz. Linux'ta her zaman desteklenir. */
static int lto_supported(void) {
#if defined(_WIN32)
    return command_exists_on_path("ld.lld");
#else
    return 1;
#endif
}

static int make_tmp(char *buf, size_t bufsz, const char *suffix) {
    /* the suffix matters: cc decides "this is assembly" from the .s extension */
    if (!plat_make_tmp(buf, bufsz, suffix)) {
        perror("rapidc: mkstemp");
        return 0;
    }
    return 1;
}

/* -target musl icin: -l<name> gercekten statik olarak baglanabiliyor mu?
   -print-file-name musl dizinlerini bilmez (glibc yollarini doner), bu yuzden
   gercek bir baglama denemesi yapilir: bos bir C programi -static -l<name>
   ile derlenir. name valid_lib_name() ile dogrulanmis olmali; argv dizisi
   kullanilir, kabuk yok. */
static int musl_lib_links(const char *cc, const char *name) {
    char src[PATH_MAX], out[PATH_MAX];
    if (!make_tmp(src, sizeof(src), ".c")) return 0;
    if (!make_tmp(out, sizeof(out), ".bin")) { plat_unlink(src); return 0; }
    FILE *f = fopen(src, "w");
    if (!f) { plat_unlink(src); plat_unlink(out); return 0; }
    fputs("int main(void) { return 0; }\n", f);
    fclose(f);
    Argv a = {0};
    argv_push(&a, cc);
    argv_push(&a, "-static");
    argv_push(&a, "-no-pie");
    argv_push(&a, src);
    argv_push_lib(&a, name);
    argv_push(&a, "-o");
    argv_push_path(&a, out);
    /* Deneme sessiz olsun: bagilayicinin hata/uyari satirlari yerine, asagida
       verilecek acik mesaj gorunsun. stderr gecici olarak /dev/null'a yonlenir. */
    long saved_err = plat_mute_stderr();
    int rc = run_argv(&a);
    plat_unmute_stderr(saved_err);
    argv_free(&a);
    plat_unlink(src);
    plat_unlink(out);
    return rc == 0;
}

int main(int argc, char **argv) {
    g_sanitize = getenv("RAPIDC_SANITIZE");
#if defined(_WIN32)
    /* MSYS/MinGW shells (and some CI runners) do not export TMP/TEMP/
       USERPROFILE, so GetTempPathA() fails and tmpfile() (used by
       plat_fmemopen) returns EACCES. Fall back to the current directory,
       which is writable in practice (the compiler is invoked from the
       project/test directory). Normal Windows shells always set these. */
    if (!getenv("TMP") && !getenv("TEMP") && !getenv("USERPROFILE"))
        _putenv("TMP=.");
#endif
    /* Opt-in, zero-cost unless RAPIDC_DIAG_DEBUG is set -- catches
       diag.h's DIAG_HELP_TABLE going stale against semantic.c's actual
       error-message wording (see diag.h for why this can happen
       silently). */
    semantic_diag_selfcheck(NULL);

    if (argc < 2) {
        fprintf(stderr, "usage: rapidc <input.rapid> [-o output] [-nostd] [-target musl] [--freestanding] [--baremetal-x64] [--emit-llvm] [--reclaim] [--release]\n");
        return 1;
    }

    const char *input_path = NULL;
#if defined(_WIN32)
    const char *output_path = "a.out.exe";
#else
    const char *output_path = "a.out";
#endif
    /* Demo/deneme kolaylığı: `-l<lib>` (link "..."; ile aynı iş, komut
       satırından) ve `-obj <file.o>` (rapidc'nin derleyemediği bir C C-yardimci
       .o'sunu son link adımına eklemek için) argümanları. Kod üretimini
       etkilemez, yalnızca son `cc` komutuna eklenir. Her biri ayrı bir argv
       elemanıdır (kabuk yok), bu yüzden metakarakterler etkisizdir. */
    Argv extra = {0};

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) {
            output_path = argv[++i];
        } else if (strcmp(argv[i], "-l") == 0 && i + 1 < argc) {
            const char *name = argv[++i];
            if (!valid_lib_name(name)) {
                fprintf(stderr, "rapidc: invalid library name for -l: '%s'\n", name);
                return 1;
            }
            if (g_cli_lib_n < 64) g_cli_libs[g_cli_lib_n++] = name;
        } else if (strcmp(argv[i], "-nostd") == 0) {
            module_set_auto_std(0); /* M41: std/std.rapid otomatik dahil edilmesin */
        } else if (strcmp(argv[i], "-obj") == 0 && i + 1 < argc) {
            argv_push_path(&extra, argv[++i]);
        } else if (strcmp(argv[i], "--reclaim") == 0) {
            g_reclaim = 1;      /* M74: geriye uyum; model zaten varsayilan */
        } else if (strcmp(argv[i], "--release") == 0) {
            g_release = 1;      /* --release: -O3 + LTO + march=native profili */
        } else if (strcmp(argv[i], "--llvm") == 0) {
            /* Geriye uyum: LLVM tek arka uctur; bayrak etkisiz kabul edilir. */
        } else if (strcmp(argv[i], "--emit-llvm") == 0) {
            g_emit_llvm = 1;    /* write LLVM IR to -o and stop */
        } else if (strcmp(argv[i], "--freestanding") == 0) {
            g_freestanding = 1; /* libc'siz: -nostdlib, kendi _start'i ve runtime'i */
        } else if (strcmp(argv[i], "--baremetal-x64") == 0) {
            g_baremetal = 1;    /* OS'siz x86_64 (qemu pc): freestanding + amd64 */
            g_freestanding = 1;
        } else if (strcmp(argv[i], "--baremetal") == 0) {
            fprintf(stderr, "rapidc: --baremetal (AArch64) is not supported: "
                            "the QBE backend was removed; use --baremetal-x64\n");
            return 1;
        } else if (strcmp(argv[i], "-target") == 0 && i + 1 < argc) {
            const char *t = argv[++i];
            if (strcmp(t, "musl") == 0) {
                g_target_musl = 1;   /* statik musl ikili (Ranix vb.) */
            } else if (strcmp(t, "gnu") == 0) {
                g_target_musl = 0;   /* varsayılan: cc, dinamik glibc */
            } else {
                fprintf(stderr, "rapidc: unknown -target '%s' (musl|gnu)\n", t);
                return 1;
            }
        } else {
            input_path = argv[i];
        }
    }

    if (!input_path) {
        fprintf(stderr, "rapidc: no input file\n");
        return 1;
    }
    if (g_freestanding && g_target_musl) {
        fprintf(stderr, "rapidc: --freestanding and -target musl cannot be combined "
                        "(both choose the C runtime and link mode)\n");
        return 1;
    }
#if defined(_WIN32)
    if (g_target_musl || g_freestanding || g_baremetal) {
        fprintf(stderr, "rapidc: -target musl, --freestanding and --baremetal-x64 "
                        "are supported on Linux hosts only\n");
        return 1;
    }
#endif

    /* M20: resolve `use "file.rapid";` imports (recursively, with alias
       renaming and private-symbol mangling) into one merged source blob
       before handing anything to the lexer — the rest of the pipeline
       (parser, semantic check, codegen) is unchanged and simply sees what
       looks like a single, larger .rapid file ("basit dosya-bazlı derleme
       birleştirme": tek IR dosyasına linkleme happens implicitly because
       there's only ever one AST/codegen pass over the merged text). */
    {
        char home[PATH_MAX];
        get_exe_dir(home, sizeof(home));
        module_set_home(home); /* M41: `use "std/std.rapid";` yedek arama dizini */
    }
    char *merged_source = resolve_modules(input_path);
    if (!merged_source) {
        fprintf(stderr, "rapidc: module resolution failed\n");
        return 1;
    }
    if (getenv("RAPIDC_DUMP_MERGED")) {
        fprintf(stderr, "----- merged source -----\n%s\n----- end -----\n", merged_source);
    }

    yyin = plat_fmemopen(merged_source, strlen(merged_source));
    if (!yyin) {
        fprintf(stderr, "rapidc: cannot open input file %s\n", input_path);
        free(merged_source);
        return 1;
    }

    /* M44 fix: resolve_modules() (above) already populated
       g_program.link_libs/link_objs from every `link "...";` and
       `C-yardimci "...";` directive found while merging sources -- but
       ast_reset() below unconditionally memset()s the whole of
       g_program, including those two fields, right before yyparse()
       builds the function/struct/enum lists into it. Every `link`/`C-yardimci`
       directive was silently discarded by the time semantic_check() or
       codegen ever saw g_program: `link "m";` never produced `-lm` on
       the final cc command, and no `C-yardimci "x.c";` file was ever actually
       compiled/linked in main.c's post-codegen step (see the loop at
       the `C-yardimci`-consuming site below) -- except this went unnoticed
       because the only C-yardimci in this repo (ffi/sqlite3_helper.c) is never
       exercised by run_tests.sh (sqlite3 is one of run_tests.sh's "harici
       bagimlilik" skips). We stash both lists here, before ast_reset(),
       and splice them back onto the freshly-reset g_program right after,
       since yyparse()/the grammar's link_decl/c_helper_decl rules do not
       themselves repopulate these fields (module.c's own pre-pass is the
       only thing that ever calls link_lib_add/link_obj_add). */
    LinkLib *saved_link_libs = g_program.link_libs;

    /* yyparse() has no entry point of its own to reset itself from (unlike
       resolve_modules/semantic_check/codegen_emit_llvm, which call their own
       module_reset/semantic_reset at the top), so the caller
       resets the AST state it's about to populate here instead. */
    ast_reset();
    g_program.link_libs = saved_link_libs;
    if (yyparse() != 0) {
        fprintf(stderr, "rapidc: parse failed\n");
        free(merged_source);
        return 1;
    }
    free(merged_source); /* flex has already strdup'd every token it kept */

    if (!semantic_check(&g_program)) {
        fprintf(stderr, "rapidc: semantic check failed\n");
        return 1;
    }

            char il_path[PATH_MAX], asm_path[PATH_MAX];
    if (!make_tmp(il_path, sizeof(il_path), ".ssa")) return 1;
    if (!make_tmp(asm_path, sizeof(asm_path), ".o")) {
        plat_unlink(il_path);
        return 1;
    }
    int llvm_rt_merged = 0;
    char rt_ll_path[PATH_MAX + 32] = "";
    if (!g_baremetal) {
        char exe_dir0[PATH_MAX];
        get_exe_dir(exe_dir0, sizeof(exe_dir0));
        snprintf(rt_ll_path, sizeof(rt_ll_path), "%s/%s", exe_dir0,
                 g_freestanding ? "runtime-freestanding-llvm.ll"
                                : g_target_musl ? "runtime-musl-llvm.ll"
                                                : "runtime-llvm.ll");
        if (plat_access_ro(rt_ll_path)) llvm_rt_merged = 1;
    }
    {
        /* LLVM backend: codegen_llvm.c emits LLVM IR directly. */
        ll_init(llvm_rt_merged ? rt_ll_path : NULL);
        codegen_llvm_set_freestanding(g_freestanding);
        codegen_llvm_set_reclaim(g_reclaim);
        const char *ll_target = g_emit_llvm ? output_path : il_path;
        if (!codegen_emit_llvm(&g_program, ll_target)) {
            fprintf(stderr, "rapidc: codegen failed\n");
            plat_unlink(il_path);
            plat_unlink(asm_path);
            return 1;
        }
        if (g_emit_llvm) {
            plat_unlink(il_path);
            plat_unlink(asm_path);
            return 0;
        }
    }
    {
        char ll_path[PATH_MAX];
        if (!make_tmp(ll_path, sizeof(ll_path), ".ll")) {
            plat_unlink(il_path);
            plat_unlink(asm_path);
            return 1;
        }
        /* LLVM IR was written directly by codegen_llvm.c; move it to .ll */
        plat_unlink(ll_path);
        if (rename(il_path, ll_path) != 0) {
            fprintf(stderr, "rapidc: llvm backend failed\n");
            plat_unlink(il_path);
            plat_unlink(ll_path);
            plat_unlink(asm_path);
            return 1;
        }
        const char *clang = getenv("RAPIDC_CLANG");
        if (!clang || !*clang) clang = "clang";
        /* -march=native destegi varsa kullan, yoksa duz -O2 ile derle. */
        int native_ok = 0;
        {
            char tsrc[PATH_MAX], tout[PATH_MAX];
            if (make_tmp(tsrc, sizeof(tsrc), ".c") && make_tmp(tout, sizeof(tout), ".o")) {
                FILE *tf = fopen(tsrc, "w");
                if (tf) { fputs("int x;\n", tf); fclose(tf);
                    Argv probe = {0};
                    argv_push(&probe, clang);
                    argv_push(&probe, "-march=native");
                    argv_push(&probe, "-c");
                    argv_push_path(&probe, tsrc);
                    argv_push(&probe, "-o");
                    argv_push_path(&probe, tout);
                    long saved_err = plat_mute_stderr();
                    if (run_argv(&probe) == 0) native_ok = 1;
                    plat_unmute_stderr(saved_err);
                    argv_free(&probe);
                }
                plat_unlink(tsrc); plat_unlink(tout);
            }
        }
        int llvm_rc = 1;
        if (command_exists_on_path(clang) || strchr(clang, '/') || strchr(clang, '\\')) {
            Argv lc = {0};
            argv_push(&lc, clang);
            argv_push(&lc, g_release ? "-O3" : "-O2");
            argv_push(&lc, "-mavx2");
            argv_push(&lc, "-mfma");
            argv_push(&lc, "-mavx2");
            argv_push(&lc, "-mfma");
            if (native_ok || g_release) argv_push(&lc, "-march=native");
            if (g_release) {
                if (lto_supported()) argv_push(&lc, "-flto=thin");
                argv_push(&lc, "-fomit-frame-pointer");
            }
            if (g_freestanding) {
                argv_push(&lc, "-ffreestanding");
                argv_push(&lc, "-fno-builtin");
            }
            argv_push(&lc, "-fno-addrsig");
            argv_push(&lc, "-Wno-override-module");
            if (g_sanitize && *g_sanitize) { char _sb[256]; snprintf(_sb, sizeof(_sb), "-fsanitize=%s", g_sanitize); argv_push(&lc, _sb); argv_push(&lc, "-fno-omit-frame-pointer"); }
            argv_push(&lc, "-x");
            argv_push(&lc, "ir");
            argv_push(&lc, "-c");
            argv_push_path(&lc, ll_path);
            argv_push(&lc, "-o");
            argv_push_path(&lc, asm_path);
            llvm_rc = run_argv(&lc);
            argv_free(&lc);
        } else if (command_exists_on_path("llc")) {
            Argv lc = {0};
            argv_push(&lc, "llc");
            argv_push(&lc, g_release ? "-O3" : "-O2");
            argv_push(&lc, "-filetype=obj");
            argv_push_path(&lc, ll_path);
            argv_push(&lc, "-o");
            argv_push_path(&lc, asm_path);
            llvm_rc = run_argv(&lc);
            argv_free(&lc);
        } else {
            fprintf(stderr,
                "rapidc: --llvm: clang/llc not found on PATH\n"
                "  Install LLVM (clang/llc), or set RAPIDC_CLANG to the clang binary.\n");
            plat_unlink(il_path);
            plat_unlink(ll_path);
            plat_unlink(asm_path);
            return 1;
        }
        plat_unlink(il_path);
        plat_unlink(ll_path);
        if (llvm_rc != 0) {
            fprintf(stderr, "rapidc: llvm backend failed\n");
            plat_unlink(asm_path);
            return 1;
        }
    }

    if (g_target_musl) {
        /* -target musl on kontrolleri: derleyici, runtime-musl.o ve her
           baglanan kutuphanenin statik arsivi. Eksikse linker'in ham hatasi
           yerine ne yapilacagini soyleyen bir mesaj verilir. */
        const char *mcc = target_cc();
        char mexe[PATH_MAX];
        get_exe_dir(mexe, sizeof(mexe));
        char mrt[PATH_MAX + 32], mrtll[PATH_MAX + 32];
        snprintf(mrt, sizeof(mrt), "%s/runtime-musl.o", mexe);
        snprintf(mrtll, sizeof(mrtll), "%s/runtime-musl-llvm.ll", mexe);
        const char *why = NULL;
        if (!target_tool_available(mcc)) {
            fprintf(stderr, "rapidc: -target musl: '%s' bulunamadi.\n"
                "  musl-gcc kurun (Debian/Ubuntu: apt install musl-tools)\n"
                "  veya RAPIDC_MUSL_CC ile derleyicinin yolunu verin.\n", mcc);
            why = "cc";
        } else if (!plat_access_ro(mrt) && !plat_access_ro(mrtll)) {
            fprintf(stderr, "rapidc: -target musl: runtime-musl.o bulunamadi (%s).\n"
                "  'make' ile derleyin (musl-gcc gerekir).\n", mrt);
            why = "rt";
        } else {
            /* Ad, kabuk komutuna (popen) girmeden ONCE dogrulanir: musl_lib_links
               bir kabuk kullanir, dolayisiyla yalnizca guvenli karakterli adlar gecer. */
            for (LinkLib *lib = g_program.link_libs; lib && !why; lib = lib->next) {
                if (!valid_lib_name(lib->name)) {
                    fprintf(stderr, "rapidc: invalid library name in link directive: '%s'\n", lib->name);
                    why = "name";
                } else if (!musl_lib_links(mcc, lib->name)) {
                    fprintf(stderr, "rapidc: -target musl: lib%s.a statik olarak bulunamadi.\n"
                        "  Bu kutuphane musl hedefinde desteklenmiyor (ornek: std/net.rapid, ffi/sqlite3.rapid).\n", lib->name);
                    why = "lib";
                }
            }
            for (int i = 0; i < g_cli_lib_n && !why; i++) {
                if (!valid_lib_name(g_cli_libs[i])) {
                    fprintf(stderr, "rapidc: invalid library name for -l: '%s'\n", g_cli_libs[i]);
                    why = "name";
                } else if (!musl_lib_links(mcc, g_cli_libs[i])) {
                    fprintf(stderr, "rapidc: -target musl: lib%s.a statik olarak bulunamadi.\n", g_cli_libs[i]);
                    why = "lib";
                }
            }
        }
        if (why) {
            plat_unlink(il_path);
            plat_unlink(asm_path);
            return 1;
        }
    }

    /* M5: link in the small C runtime helper (string concatenation, etc).
       runtime.o is built alongside rapidc itself (see Makefile) and lives
       next to the rapidc binary. */
    char exe_dir[PATH_MAX];
    get_exe_dir(exe_dir, sizeof(exe_dir));
    char runtime_path[PATH_MAX + 32];
    snprintf(runtime_path, sizeof(runtime_path), "%s/%s", exe_dir,
             g_baremetal ? "runtime-baremetal-x86_64.o"
                         : g_freestanding ? "runtime-freestanding.o"
                                          : g_target_musl ? "runtime-musl.o" : "runtime.o");
    char bm_ldscript[PATH_MAX + 64];
    snprintf(bm_ldscript, sizeof(bm_ldscript), "%s/src/%s", exe_dir,
             "baremetal_x86_64.ld");
    if (g_baremetal) {
        const char *bcc = baremetal_cc();
        const char *why = NULL;
        int bad_lib = 0;
        for (LinkLib *lib = g_program.link_libs; lib; lib = lib->next)
            if (strcmp(lib->name, "m") != 0) bad_lib = 1;
        for (int i = 0; i < g_cli_lib_n; i++)
            if (strcmp(g_cli_libs[i], "m") != 0) bad_lib = 1;
        if (bad_lib) {
            fprintf(stderr, "rapidc: --baremetal: yalnizca \"m\" (yerlesik libm alt kumesi) desteklenir;\n"
                            "  diger kutuphaneler (libcurl, sqlite3, pthread, ...) bu hedefte yok.\n");
            why = "lib";
        } else if (!target_tool_available(bcc)) {
            fprintf(stderr, "rapidc: --baremetal: '%s' bulunamadi.\n"
                "  aarch64-linux-gnu-gcc kurun (Debian/Ubuntu: apt install gcc-aarch64-linux-gnu)\n"
                "  veya RAPIDC_BAREMETAL_CC ile derleyicinin yolunu verin.\n", bcc);
            why = "cc";
        } else if (!plat_access_ro(runtime_path)) {
            fprintf(stderr, "rapidc: --baremetal: %s bulunamadi.\n"
                "  'make' ile derleyin (aarch64-linux-gnu-gcc gerekir).\n", runtime_path);
            why = "rt";
        } else if (!plat_access_ro(bm_ldscript)) {
            fprintf(stderr, "rapidc: --baremetal: linker script bulunamadi (%s).\n", bm_ldscript);
            why = "ld";
        }
        if (why) {
            plat_unlink(il_path);
            plat_unlink(asm_path);
            return 1;
        }
    }
    if (g_freestanding && !llvm_rt_merged && !plat_access_ro(runtime_path)) {
        fprintf(stderr, "rapidc: --freestanding: %s bulunamadi.\n"
                        "  'make' ile derleyin (x86_64 Linux gerekir).\n", runtime_path);
        plat_unlink(il_path);
        plat_unlink(asm_path);
        return 1;
    }


    /* M28: `link "name";` directives collected during parsing become
       trailing `-l<name>` flags on the link command, in source order.
       Appended (not prepended) so they follow the normal `cc` convention
       of listing libraries after the objects that need their symbols. */
    Argv link_flags = {0};
    for (LinkLib *lib = g_program.link_libs; lib; lib = lib->next) {
        if (!valid_lib_name(lib->name)) {
            fprintf(stderr, "rapidc: invalid library name in link directive: '%s'\n", lib->name);
            plat_unlink(il_path);
            plat_unlink(asm_path);
            return 1;
        }
        /* baremetal: libm yerlesik (runtime/libc_baremetal.c); -lm verilmez */
        if (g_baremetal && strcmp(lib->name, "m") == 0) continue;
        argv_push_lib(&link_flags, lib->name);
    }
    for (int i = 0; i < g_cli_lib_n; i++) {
        if (g_baremetal && strcmp(g_cli_libs[i], "m") == 0) continue;
        argv_push_lib(&link_flags, g_cli_libs[i]);
    }

    /* runtime.o unconditionally calls libm's pow/powf (for the `**`
       operator's float case), so every rapidc-compiled program needs -lm
       at final link time now, regardless of whether the source itself
       used `link "m";` — appended last (after any link_flags/-l<name>
       directives) same -l-after-consumers convention as those. */
    Argv cc = {0};
    argv_push(&cc, g_baremetal ? baremetal_cc() : g_freestanding ? (g_sanitize && *g_sanitize ? "clang" : "cc") : (g_release ? "clang" : target_cc()));
    if (g_baremetal) {
        /* OS'siz: crt, libc, libgcc yok; giris _start (runtime/platform basligi),
           bellek ve cikis kendi linker script'imizle (qemu virt RAM 0x40000000). */
        argv_push(&cc, "-static");
        argv_push(&cc, "-nostdlib");
        argv_push(&cc, "-Wl,-e,_start");
        argv_push(&cc, "-T");
        argv_push(&cc, bm_ldscript);
    } else if (g_freestanding) {
        /* Hosted libc yok: crt, libc ve libgcc linklenmez; giris noktasi
           runtime_freestanding.c'deki _start. */
        argv_push(&cc, "-static");
        argv_push(&cc, "-nostdlib");
        argv_push(&cc, "-Wl,-e,_start");
    } else if (g_target_musl) {
        argv_push(&cc, "-static");
    }
#if !defined(_WIN32)
    argv_push(&cc, "-no-pie");
#endif
    if (g_sanitize && *g_sanitize) { char _sb[256]; snprintf(_sb, sizeof(_sb), "-fsanitize=%s", g_sanitize); argv_push(&cc, _sb); argv_push(&cc, "-fno-omit-frame-pointer"); }
    if (g_release) {
        argv_push(&cc, "-O3");
        if (lto_supported()) {
#if defined(_WIN32)
            argv_push(&cc, "-fuse-ld=lld");
#endif
            argv_push(&cc, "-flto=thin");
        }
        argv_push(&cc, "-march=native");
        argv_push(&cc, "-fomit-frame-pointer");
    }
    argv_push(&cc, asm_path);
    if (!llvm_rt_merged) argv_push(&cc, runtime_path);
    for (int i = 0; i < link_flags.n; i++) argv_push(&cc, link_flags.v[i]);
    for (int i = 0; i < extra.n; i++) argv_push(&cc, extra.v[i]);
    /* Dead-code elimination: runtime.o is built with -ffunction-sections, so
       --gc-sections drops every rapidc_* helper the program never reaches
       (and the libc imports only those helpers needed). NOTE: libm stays in
       DT_NEEDED even then -- ld decides --as-needed before gc-sections runs,
       so the discarded pow/powf references still count. */
#if !defined(_WIN32)
    argv_push(&cc, "-Wl,--gc-sections");
#endif
    if (!g_freestanding) {
#if !defined(_WIN32)
        argv_push(&cc, "-pthread");
#endif
        argv_push(&cc, "-lm");
    }
    argv_push(&cc, "-o");
    argv_push_path(&cc, output_path);
    int cc_rc = run_argv(&cc);
    argv_free(&cc);
    argv_free(&link_flags);
    argv_free(&extra);
    if (cc_rc != 0) {
        fprintf(stderr, "rapidc: assemble/link failed\n");
        plat_unlink(il_path);
        plat_unlink(asm_path);
        return 1;
    }

    plat_unlink(il_path);
    plat_unlink(asm_path);

    return 0;
}
