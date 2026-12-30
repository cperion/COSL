CC      = clang
LUA     = lua
CFLAGS  ?= -std=gnu11 -O2 -pthread -Wall -Wextra -Werror

HEADERS = jit.h stencils.h

WASM_CFLAGS ?= --target=wasm32-wasi -Wno-deprecated --sysroot=/usr/wasm32-wasi -nodefaultlibs -lc -D_WASI_EMULATED_MMAN -std=gnu11 -O2 -Wall -Wextra -Werror

.PHONY: all stencils wasm test test-wasm bench clean

all: jules

stencils: stencils.h

stencils.h: mkstencils.lua
	$(LUA) mkstencils.lua

jules: lisp.c $(HEADERS)
	$(CC) $(CFLAGS) -o jules lisp.c

jules_poison: lisp.c $(HEADERS)
	$(CC) $(CFLAGS) -DPOISON -g -o jules_poison lisp.c

jules.wasm: lisp.c $(HEADERS)
	$(CC) $(WASM_CFLAGS) -Wl,-z,stack-size=4194304 -o jules.wasm lisp.c

wasm: jules.wasm

test-wasm: jules jules.wasm
	./jules --no-jit tests/test.jul > /tmp/jules_out_ref.txt
	node --no-turbo-fast-api-calls --no-warnings -e 'const fs=require("fs"),{WASI}=require("wasi"),w=new WASI({version:"preview1",args:["jules.wasm","tests/test.jul"],env:{PATH:"/usr/bin"},preopens:{".":".","/tmp":"/tmp"}});const i=new WebAssembly.Instance(new WebAssembly.Module(fs.readFileSync("jules.wasm")),w.getImportObject());w.start(i);' > /tmp/jules_out_wasm.txt
	diff -u /tmp/jules_out_ref.txt /tmp/jules_out_wasm.txt
	@rm -f /tmp/jules_out_ref.txt /tmp/jules_out_wasm.txt /tmp/clisp_test_io.txt
	@echo "WEBASSEMBLY (jules.wasm) BBVBT JIT PASSED BIT-EXACT!"

test: jules jules_poison
	@echo "=== [1/6] Ground-truth AST-IR interpreter (--no-jit) ==="
	./jules --no-jit tests/test.jul > /tmp/jules_out_nojit.txt
	@echo "=== [2/6] SBBV + PE + Post-PE Regalloc + Stencils (--no-loops) ==="
	./jules --no-loops tests/test.jul > /tmp/jules_out_noloops.txt
	diff -u /tmp/jules_out_nojit.txt /tmp/jules_out_noloops.txt
	@echo "=== [3/6] Full BBVBT SBBV + Stitch/PE Fusion (default) ==="
	./jules tests/test.jul > /tmp/jules_out_jit.txt
	diff -u /tmp/jules_out_nojit.txt /tmp/jules_out_jit.txt
	@echo "=== [4/6] Zero-PROT_EXEC 1:1 Threaded-Stencil BBVBT JIT (--threaded) ==="
	./jules --threaded tests/test.jul > /tmp/jules_out_th.txt
	./jules --threaded --hot 2 tests/test.jul > /tmp/jules_out_th_hot2.txt
	diff -u /tmp/jules_out_nojit.txt /tmp/jules_out_th.txt
	diff -u /tmp/jules_out_nojit.txt /tmp/jules_out_th_hot2.txt
	@echo "=== [5/6] Aggressive hotness stress (--hot 2) ==="
	./jules --hot 2 tests/test.jul > /tmp/jules_out_hot2.txt
	diff -u /tmp/jules_out_nojit.txt /tmp/jules_out_hot2.txt
	@echo "=== [6/6] Dual-stack -DPOISON memory safety verification ==="
	./jules_poison --no-jit tests/test.jul > /tmp/jules_out_p1.txt
	./jules_poison --hot 2 tests/test.jul > /tmp/jules_out_p2.txt
	./jules_poison --threaded --hot 2 tests/test.jul > /tmp/jules_out_p3.txt
	diff -u /tmp/jules_out_nojit.txt /tmp/jules_out_p1.txt
	diff -u /tmp/jules_out_nojit.txt /tmp/jules_out_p2.txt
	diff -u /tmp/jules_out_nojit.txt /tmp/jules_out_p3.txt
	@rm -f /tmp/jules_out_*.txt /tmp/clisp_test_io.txt
	@echo "ALL JULES (.jul) TESTS PASSED BIT-EXACT ACROSS ALL 9 RUNS!"

bench: jules
	./jules --stats tests/bench.jul

clean:
	rm -f jules jules_poison jules.wasm lisp lisp_poison
