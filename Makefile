CC = cc
CFLAGS = -Wall -Wextra -g -Isrc -Ibuild
# Sorun-5 fix: -Werror only on our own hand-written sources, so a new
# warning there fails the build (that was the whole point -- the 7
# pre-existing warnings this limit was meant to catch were all in our own
# code). Deliberately NOT applied to parser.tab.c/lexer.yy.c: those are
# flex/bison-generated, we don't control their warnings (e.g. the
# generated-but-unused `input`/`yyunput` helpers), and -Werror on
# generated code would make the build fragile to flex/bison version
# differences rather than to our own regressions.
OWN_CFLAGS = $(CFLAGS) -Werror
SRC = src
# OBJ: ara derleme ciktilari (.o) ve uretilmis parser/lexer dosyalari.
# rapidc ikilisi ile runtime*.o kokte kalir: derleyici bunlari kendi dizininde
# arar (std/ ve runtime icin), bu yuzden OBJ'ye tasinmazlar.
OBJ = build
HDRS = $(wildcard $(SRC)/*.h)
PSABI_FLAG = $(if $(shell printf 'int x;' | $(CC) -Wno-psabi -x c -c -o /dev/null - 2>/dev/null && echo y),-Wno-psabi)

MUSL_CC ?= musl-gcc

# runtime-musl.o: -target musl icin (statik musl). musl-gcc yoksa atlanir.
MUSL_RUNTIME = $(if $(shell command -v $(MUSL_CC) 2>/dev/null),runtime-musl.o)

# runtime-freestanding.o yalnizca x86_64 Linux'ta derlenir (diger hostlarda
# runtime_freestanding.c #error verir). Diger hostlarda --freestanding acik
# bir "bulunamadi" hatasi verir; make kirilmaz.
FS_RUNTIME = $(if $(and $(filter Linux,$(shell uname -s 2>/dev/null)),$(filter x86_64,$(shell uname -m 2>/dev/null))),runtime-freestanding.o)

# LLVM: runtime'in LLVM IR hali (runtime-llvm.ll vb.). clang varsa uretilir;
# rapidc bu dosyayi program IR'i ile birlestirir, boylece rapidc_* yardimcilari
# -O2 ile satirici (inline) olabilir. clang yoksa runtime.o ayrica link edilir.
LLVM_CC ?= clang
LLVM_CC_OK = $(shell command -v $(LLVM_CC) >/dev/null 2>&1 && echo y)
LLVM_RUNTIME = $(if $(LLVM_CC_OK),runtime-llvm.ll $(if $(FS_RUNTIME),runtime-freestanding-llvm.ll) $(if $(MUSL_RUNTIME),runtime-musl-llvm.ll))

all: rapidc runtime.o $(MUSL_RUNTIME) $(FS_RUNTIME) runtime-baremetal-x86_64.o $(LLVM_RUNTIME)

$(OBJ):
	mkdir -p $(OBJ)

$(OBJ)/lexer.yy.c: $(SRC)/lexer.l $(OBJ)/parser.tab.h | $(OBJ)
	flex -o $(OBJ)/lexer.yy.c $(SRC)/lexer.l

$(OBJ)/parser.tab.c $(OBJ)/parser.tab.h: $(SRC)/parser.y | $(OBJ)
	bison -d -o $(OBJ)/parser.tab.c $(SRC)/parser.y

# Own sources compiled to objects with -Werror, then linked with the
# generated parser/lexer (built without -Werror, see OWN_CFLAGS comment).
$(OBJ)/main.o: $(SRC)/main.c $(SRC)/ast.h $(SRC)/semantic.h $(SRC)/codegen_llvm.h $(SRC)/module.h $(HDRS) | $(OBJ)
	$(CC) $(OWN_CFLAGS) -c -o $@ $(SRC)/main.c

$(OBJ)/ast.o: $(SRC)/ast.c $(SRC)/ast.h $(HDRS) | $(OBJ)
	$(CC) $(OWN_CFLAGS) -c -o $@ $(SRC)/ast.c

$(OBJ)/semantic.o: $(SRC)/semantic.c $(SRC)/semantic.h $(HDRS) | $(OBJ)
	$(CC) $(OWN_CFLAGS) -c -o $@ $(SRC)/semantic.c

$(OBJ)/var_struct_map.o: $(SRC)/var_struct_map.c $(SRC)/var_struct_map.h $(HDRS) | $(OBJ)
	$(CC) $(OWN_CFLAGS) -c -o $@ $(SRC)/var_struct_map.c

$(OBJ)/mem.o: $(SRC)/mem.c $(SRC)/mem.h $(HDRS) | $(OBJ)
	$(CC) $(OWN_CFLAGS) -c -o $@ $(SRC)/mem.c

$(OBJ)/module.o: $(SRC)/module.c $(SRC)/module.h $(HDRS) | $(OBJ)
	$(CC) $(OWN_CFLAGS) -c -o $@ $(SRC)/module.c

$(OBJ)/ffi_check.o: $(SRC)/ffi_check.c $(SRC)/ffi_check.h $(SRC)/ast.h $(HDRS) | $(OBJ)
	$(CC) $(OWN_CFLAGS) -c -o $@ $(SRC)/ffi_check.c

$(OBJ)/cheader.o: $(SRC)/cheader.c $(SRC)/ast.h $(HDRS) | $(OBJ)
	$(CC) $(OWN_CFLAGS) -c -o $@ $(SRC)/cheader.c

$(OBJ)/llvmgen.o: $(SRC)/llvmgen.c $(SRC)/llvmgen.h $(HDRS) | $(OBJ)
	$(CC) $(OWN_CFLAGS) -c -o $@ $(SRC)/llvmgen.c

$(OBJ)/codegen_llvm.o: $(SRC)/codegen_llvm.c $(SRC)/codegen_llvm.h $(SRC)/llvmgen.h $(HDRS) | $(OBJ)
	$(CC) $(OWN_CFLAGS) -c -o $@ $(SRC)/codegen_llvm.c

$(OBJ)/parser.tab.o: $(OBJ)/parser.tab.c $(HDRS)
	$(CC) $(CFLAGS) -c -o $@ $(OBJ)/parser.tab.c

$(OBJ)/lexer.yy.o: $(OBJ)/lexer.yy.c $(HDRS)
	$(CC) $(CFLAGS) -c -o $@ $(OBJ)/lexer.yy.c

COMPILER_OBJS = $(addprefix $(OBJ)/,main.o ast.o semantic.o codegen_llvm.o llvmgen.o mem.o var_struct_map.o module.o cheader.o parser.tab.o lexer.yy.o)

rapidc: $(COMPILER_OBJS)
	$(CC) $(CFLAGS) -o rapidc $(COMPILER_OBJS)

# M5: runtime.c is compiled to a .o once and linked into every program rapidc produces.
# runtime.c now calls libm's pow/powf (for the ** operator's float case), so
# libm is linked at the final link step (-lm in rapidc's cc command), not here.
#
# Each function/datum goes into its own section (-ffunction-sections /
# -fdata-sections) so that rapidc's final link, which passes --gc-sections,
# can drop every rapidc_* helper the program never calls (and with them the
# libc/libm imports only those helpers needed, e.g. pow/powf).
# Runtime is compiled for baseline x86-64 (no AVX/AVX-512). SIMD vec types lower
# to SSE2 pairs and the binary also runs on CPUs without AVX. AVX2/FMA/AVX-512
# code is only produced when the user asks for it (--release uses -march=native).
# -Wno-psabi: GCC's psabi note about 32/64-byte vector ABI is expected here.
runtime.o: $(SRC)/runtime.c Makefile
	$(CC) $(OWN_CFLAGS) $(PSABI_FLAG) -O2 -ffunction-sections -fdata-sections -c -o runtime.o $(SRC)/runtime.c

# Musl modu testi: run_tests.sh her derlemeye -target musl ekler (musl-gcc gerekir).
test-musl: all
	RAPIDC_TARGET=musl bash run_tests.sh

runtime-musl.o: $(SRC)/runtime.c Makefile
	$(MUSL_CC) $(OWN_CFLAGS) $(PSABI_FLAG) -O2 -ffunction-sections -fdata-sections -c -o runtime-musl.o $(SRC)/runtime.c

# --freestanding: libc'siz runtime (raw syscall, kendi _start'i). Yalnizca
# x86_64 Linux; -fno-tree-loop-distribute-patterns: GCC ddongu->memset/memcpy
# donusumu yapip libc'ye baglanmasin diye.
# -fno-tree-loop-distribute-patterns yalnizca GCC'de var (clang bilinmeyen -f
# bayragini hata sayar); yoksa GCC memset govdesini kendisi memset cagrisina
# donusturup sonsuz ozyineleme yapabilir. Varligi derleyiciye sorulur.
FS_LOOP_FLAG = $(if $(shell printf 'int x;' | $(CC) -fno-tree-loop-distribute-patterns -x c -c -o /dev/null - 2>/dev/null && echo y),-fno-tree-loop-distribute-patterns)

runtime-freestanding.o: $(SRC)/runtime_freestanding.c Makefile
	$(CC) $(OWN_CFLAGS) $(PSABI_FLAG) -ffreestanding -fno-builtin -fno-stack-protector -fno-pic $(FS_LOOP_FLAG) -O2 -ffunction-sections -fdata-sections -c -o runtime-freestanding.o $(SRC)/runtime_freestanding.c

# --llvm icin runtime LLVM IR'i: -O0 (optnone kapali) uretilir; nihai
# optimizasyon/satirlama programla birlestirilmis modulde clang -O2'de olur.
runtime-llvm.ll: $(SRC)/runtime.c Makefile
	$(LLVM_CC) -O0 -Xclang -disable-O0-optnone -S -emit-llvm -fno-addrsig -o $@ $(SRC)/runtime.c
	sed -i "s/ captures(none)//g; s/f0x/0x/g" $@

runtime-freestanding-llvm.ll: $(SRC)/runtime_freestanding.c Makefile
	$(LLVM_CC) -O0 -Xclang -disable-O0-optnone -S -emit-llvm -fno-addrsig -ffreestanding -fno-builtin -fno-stack-protector -fno-pic -o $@ $(SRC)/runtime_freestanding.c

runtime-musl-llvm.ll: $(SRC)/runtime.c Makefile
	$(LLVM_CC) -O0 -Xclang -disable-O0-optnone -S -emit-llvm -fno-addrsig -o $@ $(SRC)/runtime.c

test-freestanding: all
	RAPIDC_TARGET=freestanding bash run_tests.sh

# runtime-baremetal-x86_64.o: --baremetal-x64 (x86_64 qemu pc). Host cc (x86_64) yeter.
runtime-baremetal-x86_64.o: $(SRC)/runtime_baremetal_x64.c $(SRC)/runtime_freestanding.c $(SRC)/libc_baremetal.c $(SRC)/platform_baremetal_x86_64.h $(SRC)/irq_baremetal_x64.c Makefile
	cc $(OWN_CFLAGS) $(PSABI_FLAG) -ffreestanding -fno-builtin -fno-stack-protector -fno-pic -fno-tree-loop-distribute-patterns -O2 -ffunction-sections -fdata-sections -c -o runtime-baremetal-x86_64.o $(SRC)/runtime_baremetal_x64.c

test-baremetal-x64: all
	RAPIDC_TARGET=baremetal-x64 bash run_tests.sh

test: all
	bash run_tests.sh

rapid: rapidc
	./rapidc tools/rapid/rapid.rapid -o tools/rapid/rapid
	chmod +x tools/rapid/rapid rapid

clean:
	rm -f rapidc runtime.o runtime-musl.o runtime-freestanding.o runtime-baremetal-x86_64.o runtime-llvm.ll runtime-freestanding-llvm.ll runtime-musl-llvm.ll tools/rapid/rapid tools/rapid/rapid.exe
	rm -rf $(OBJ)

.PHONY: all clean test test-freestanding test-baremetal-x64 test-musl
