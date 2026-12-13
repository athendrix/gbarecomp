// c_emit.h — plain-C emission mode (gba_recompile --lang c).
//
// The default emitter output is C++ that relies on runtime_arm.h macros (tail-transfer macros,
// CPSR_* / RUNTIME_TRACE_* constants) and C++-only blocks (RAM-view lambdas, native regions).
// Plain-C mode post-processes each function body into self-contained C99 that only calls the
// runtime_*/bus_*/arm_* C ABI, so it can be compiled by any C compiler, including the small
// gbacc compiler that runs inside the Valhalla converter (platform/valhalla/gbacc).
#pragma once
#include <string>
#include <vector>

namespace gbarecomp {

enum class TailStyle {
    Musttail,    // `__attribute__((musttail)) return f();`: guaranteed tail call (clang, gbacc)
    Trampoline,  // every function returns the next function to run; a driver loop calls it
};

struct CEmitOptions {
    TailStyle tail = TailStyle::Musttail;
    // Strings passed to runtime_unimplemented_op are replaced by indices into this table
    // (generated modules cannot carry data); the table is shipped in the program blob.
    std::vector<std::string>* op_names = nullptr;
    // Drop per-instruction guards that only matter to instruction-granular observers (see lean_c_body in c_emit.cpp).
    bool lean = true;
    bool keep_trace = false;   // keep `if (runtime_trace_enabled()) runtime_trace_event(...)` on memory writes
};

// Rewrite one emitted function body (the text between the braces) for C.
std::string expand_function_body_for_c(const std::string& body, const CEmitOptions& opt);

// The function-signature pieces that differ per tail style.
const char* c_function_return_type(TailStyle t);  // "void" / "gba_fn"

}  // namespace gbarecomp
