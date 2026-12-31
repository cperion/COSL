CC      = clang
LUA     = lua
CFLAGS  ?= -std=gnu11 -O2 -pthread -Wall -Wextra -Werror

HEADERS = col.h jit.h stencils.h

WASM_CFLAGS ?= --target=wasm32-wasi -Wno-deprecated --sysroot=/usr/wasm32-wasi -nodefaultlibs -lc -D_WASI_EMULATED_MMAN -std=gnu11 -O2 -Wall -Wextra -Werror

.PHONY: all stencils wasm test test-wasm test-embed test-lsp embed bench clean

all: col

stencils: stencils.h

stencils.h: mkstencils.lua
	$(LUA) mkstencils.lua

col: col.c $(HEADERS)
	$(CC) $(CFLAGS) -o col col.c

col_poison: col.c $(HEADERS)
	$(CC) $(CFLAGS) -DPOISON -g -o col_poison col.c

libcol.o: col.c $(HEADERS)
	$(CC) $(CFLAGS) -DCOL_NO_MAIN -c col.c -o libcol.o

embed: examples/embed.c col.h libcol.o
	$(CC) $(CFLAGS) -I. examples/embed.c libcol.o -o embed

embed_test: tests/embed_test.c col.h libcol.o
	$(CC) $(CFLAGS) -I. tests/embed_test.c libcol.o -o embed_test

test-embed: embed_test
	./embed_test

col.wasm: col.c $(HEADERS)
	$(CC) $(WASM_CFLAGS) -Wl,-z,stack-size=4194304 -o col.wasm col.c

wasm: col.wasm

test-wasm: col col.wasm
	./col --no-jit tests/test.col > /tmp/col_out_ref.txt
	node --no-turbo-fast-api-calls --no-warnings -e 'const fs=require("fs"),{WASI}=require("wasi"),w=new WASI({version:"preview1",args:["col.wasm","tests/test.col"],env:{PATH:"/usr/bin"},preopens:{".":".","/tmp":"/tmp"}});const i=new WebAssembly.Instance(new WebAssembly.Module(fs.readFileSync("col.wasm")),w.getImportObject());w.start(i);' > /tmp/col_out_wasm.txt
	diff -u /tmp/col_out_ref.txt /tmp/col_out_wasm.txt
	@rm -f /tmp/col_out_ref.txt /tmp/col_out_wasm.txt /tmp/col_test_io.txt
	@echo "WEBASSEMBLY (col.wasm) BBVBT JIT PASSED BIT-EXACT!"

test: col col_poison embed_test
	@echo "=== [1/6] Ground-truth AST-IR interpreter (--no-jit) ==="
	./col --no-jit tests/test.col > /tmp/col_out_nojit.txt
	@echo "=== [2/6] SBBV + PE + Post-PE Regalloc + Stencils (--no-loops) ==="
	./col --no-loops tests/test.col > /tmp/col_out_noloops.txt
	diff -u /tmp/col_out_nojit.txt /tmp/col_out_noloops.txt
	@echo "=== [3/6] Full BBVBT SBBV + Stitch/PE Fusion (default) ==="
	./col tests/test.col > /tmp/col_out_jit.txt
	diff -u /tmp/col_out_nojit.txt /tmp/col_out_jit.txt
	@echo "=== [4/6] Zero-PROT_EXEC 1:1 Threaded-Stencil BBVBT JIT (--threaded) ==="
	./col --threaded tests/test.col > /tmp/col_out_th.txt
	./col --threaded --hot 2 tests/test.col > /tmp/col_out_th_hot2.txt
	diff -u /tmp/col_out_nojit.txt /tmp/col_out_th.txt
	diff -u /tmp/col_out_nojit.txt /tmp/col_out_th_hot2.txt
	@echo "=== [5/6] Aggressive hotness stress (--hot 2) ==="
	./col --hot 2 tests/test.col > /tmp/col_out_hot2.txt
	diff -u /tmp/col_out_nojit.txt /tmp/col_out_hot2.txt
	@echo "=== [6/6] Dual-stack -DPOISON memory safety verification ==="
	./col_poison --no-jit tests/test.col > /tmp/col_out_p1.txt
	./col_poison --hot 2 tests/test.col > /tmp/col_out_p2.txt
	./col_poison --threaded --hot 2 tests/test.col > /tmp/col_out_p3.txt
	diff -u /tmp/col_out_nojit.txt /tmp/col_out_p1.txt
	diff -u /tmp/col_out_nojit.txt /tmp/col_out_p2.txt
	diff -u /tmp/col_out_nojit.txt /tmp/col_out_p3.txt
	@rm -f /tmp/col_out_*.txt /tmp/col_test_io.txt
	@echo "ALL COL (.col) TESTS PASSED BIT-EXACT ACROSS ALL 9 RUNS!"
	@echo "=== [7/7] C embedding API (col.h: open/eval/register/call/close) ==="
	./embed_test
	@echo "=== [8/8] Static checker (col --check): no false positives, exact diagnostics ==="
	./col --check tests/test.col
	./col --check tools/lsp.col
	./col --check tests/check_bad.col > /tmp/col_check.txt || true
	diff -u tests/check_bad.expected /tmp/col_check.txt
	@rm -f /tmp/col_check.txt
	@echo "CHECKER PASSED"

test-lsp: col
	python3 tests/lsp_test.py

bench: col
	./col --stats tests/bench.col

clean:
	rm -f col col_poison col.wasm libcol.o embed embed_test
