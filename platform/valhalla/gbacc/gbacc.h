/* gbacc: a small C-subset to WebAssembly compiler for the code gba_recompile emits.
 *
 * Purpose: run inside the Valhalla converter rune (a wasm32-wasip1 module) and turn the plain-C
 * cartridge code into a wasm module that Valhalla's sandboxed JIT (SPEC section 21, vh_code_load)
 * accepts: imports only env.memory, env.table and env.jit_* functions; no data, no start function,
 * no globals; tail transfers (`__attribute__((musttail)) return f();`) become return_call.
 *
 * The accepted language is the C99 subset the emitter produces (see README.md): integer types up to
 * 64 bits, pointers, structs/arrays reached through extern data symbols, labels at function-body
 * top level with arbitrary goto, switch, loops, calls through extern imports and function pointers.
 * Extern data symbols resolve to fixed linear-memory addresses given in `sym_addrs`.
 */
#ifndef GBACC_H
#define GBACC_H
#include <stddef.h>
#include <stdint.h>

typedef struct {
    const char* name;   /* for diagnostics */
    const char* text;
    size_t len;
} gbacc_source;

/* Compile the sources (parsed in order as one translation unit; preprocessor lines are ignored)
 * to a wasm module. `sym_addrs` is text, one `name 0xADDR` pair per line (may be NULL).
 * Returns 0 and a malloc'd module in *out/*out_len, or non-zero with a message in err. */
int gbacc_compile(const gbacc_source* srcs, int nsrcs, const char* sym_addrs,
                  uint8_t** out, size_t* out_len, char* err, size_t errlen);

/* Multi-module output: module m covers entries [first, first + per_module) of the function order. */
typedef struct { uint8_t* wasm; size_t len; unsigned first, count, stubs; } gbacc_module;
int gbacc_compile_split(const gbacc_source* srcs, int nsrcs, const char* sym_addrs, const char* const* fn_names, unsigned nfn,
                        unsigned per_module, unsigned slot_addr, gbacc_module** mods, unsigned* nmods, char* err, size_t errlen);

typedef struct {
    unsigned functions, imports, exports, body_bytes;
} gbacc_stats;
extern gbacc_stats gbacc_last_stats;
/* Experimental, default 0: inline small static callees (the prelude's helpers) into their call sites. */
extern int gbacc_inline;
#endif
