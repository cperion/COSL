CC      = clang
LUA     = lua
CFLAGS  ?= -std=gnu11 -O2 -pthread -Wall -Wextra -Werror

HEADERS = cosl.h jit.h stencils.h

WASM_CFLAGS ?= --target=wasm32-wasi -Wno-deprecated --sysroot=/usr/wasm32-wasi -nodefaultlibs -lc -D_WASI_EMULATED_MMAN -std=gnu11 -O2 -Wall -Wextra -Werror

.PHONY: all stencils wasm test test-wasm test-embed test-lsp embed bench clean

all: cosl

stencils: stencils.h

stencils.h: mkstencils.lua
	$(LUA) mkstencils.lua

cosl: cosl.c $(HEADERS)
	$(CC) $(CFLAGS) -o cosl cosl.c

cosl_poison: cosl.c $(HEADERS)
	$(CC) $(CFLAGS) -DPOISON -g -o cosl_poison cosl.c

libcosl.o: cosl.c $(HEADERS)
	$(CC) $(CFLAGS) -DCOSL_NO_MAIN -c cosl.c -o libcosl.o

embed: examples/embed.c cosl.h libcosl.o
	$(CC) $(CFLAGS) -I. examples/embed.c libcosl.o -o embed

embed_test: tests/embed_test.c cosl.h libcosl.o
	$(CC) $(CFLAGS) -I. tests/embed_test.c libcosl.o -o embed_test

test-embed: embed_test
	./embed_test

cosl.wasm: cosl.c $(HEADERS)
	$(CC) $(WASM_CFLAGS) -Wl,-z,stack-size=4194304 -o cosl.wasm cosl.c

wasm: cosl.wasm

test-wasm: cosl cosl.wasm
	./cosl --no-jit tests/test.cosl > /tmp/cosl_out_ref.txt
	node --no-turbo-fast-api-calls --no-warnings -e 'const fs=require("fs"),{WASI}=require("wasi"),w=new WASI({version:"preview1",args:["cosl.wasm","tests/test.cosl"],env:{PATH:"/usr/bin"},preopens:{".":".","/tmp":"/tmp"}});const i=new WebAssembly.Instance(new WebAssembly.Module(fs.readFileSync("cosl.wasm")),w.getImportObject());w.start(i);' > /tmp/cosl_out_wasm.txt
	diff -u /tmp/cosl_out_ref.txt /tmp/cosl_out_wasm.txt
	@rm -f /tmp/cosl_out_ref.txt /tmp/cosl_out_wasm.txt /tmp/cosl_test_io.txt
	@echo "WEBASSEMBLY (cosl.wasm) BBVBT JIT PASSED BIT-EXACT!"

test: cosl cosl_poison embed_test
	@echo "=== [1/6] Ground-truth AST-IR interpreter (--no-jit) ==="
	./cosl --no-jit tests/test.cosl > /tmp/cosl_out_nojit.txt
	@echo "=== [2/6] SBBV + PE + Post-PE Regalloc + Stencils (--no-loops) ==="
	./cosl --no-loops tests/test.cosl > /tmp/cosl_out_noloops.txt
	diff -u /tmp/cosl_out_nojit.txt /tmp/cosl_out_noloops.txt
	@echo "=== [3/6] Full BBVBT SBBV + Stitch/PE Fusion (default) ==="
	./cosl tests/test.cosl > /tmp/cosl_out_jit.txt
	diff -u /tmp/cosl_out_nojit.txt /tmp/cosl_out_jit.txt
	@echo "=== [4/6] Zero-PROT_EXEC 1:1 Threaded-Stencil BBVBT JIT (--threaded) ==="
	./cosl --threaded tests/test.cosl > /tmp/cosl_out_th.txt
	./cosl --threaded --hot 2 tests/test.cosl > /tmp/cosl_out_th_hot2.txt
	diff -u /tmp/cosl_out_nojit.txt /tmp/cosl_out_th.txt
	diff -u /tmp/cosl_out_nojit.txt /tmp/cosl_out_th_hot2.txt
	@echo "=== [5/6] Aggressive hotness stress (--hot 2) ==="
	./cosl --hot 2 tests/test.cosl > /tmp/cosl_out_hot2.txt
	diff -u /tmp/cosl_out_nojit.txt /tmp/cosl_out_hot2.txt
	@echo "=== [6/6] Dual-stack -DPOISON memory safety verification ==="
	./cosl_poison --no-jit tests/test.cosl > /tmp/cosl_out_p1.txt
	./cosl_poison --hot 2 tests/test.cosl > /tmp/cosl_out_p2.txt
	./cosl_poison --threaded --hot 2 tests/test.cosl > /tmp/cosl_out_p3.txt
	diff -u /tmp/cosl_out_nojit.txt /tmp/cosl_out_p1.txt
	diff -u /tmp/cosl_out_nojit.txt /tmp/cosl_out_p2.txt
	diff -u /tmp/cosl_out_nojit.txt /tmp/cosl_out_p3.txt
	@rm -f /tmp/cosl_out_*.txt /tmp/cosl_test_io.txt
	@echo "ALL COSL (.cosl) TESTS PASSED BIT-EXACT ACROSS ALL 9 RUNS!"
	@echo "=== [7/7] C embedding API (cosl.h: open/eval/register/call/close) ==="
	./embed_test
	@echo "=== [8/8] Static checker (cosl --check): no false positives, exact diagnostics ==="
	./cosl --check tests/test.cosl
	./cosl --check tools/lsp.cosl
	./cosl --check tests/check_bad.cosl > /tmp/cosl_check.txt || true
	diff -u tests/check_bad.expected /tmp/cosl_check.txt
	@rm -f /tmp/cosl_check.txt
	@echo "CHECKER PASSED"

test-lsp: cosl
	python3 tests/lsp_test.py

bench: cosl
	./cosl --stats tests/bench.cosl

clean:
	rm -f cosl cosl_poison cosl.wasm libcosl.o embed embed_test
