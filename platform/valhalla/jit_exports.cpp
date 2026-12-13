// jit_exports.cpp - the runtime functions generated code imports (SPEC 21.2: env.jit_* resolve to
// the ROM's exports of the same name). Expanded from gba_abi.def.
#include <cstdint>
#include "runtime_arm.h"

// Generated modules carry no strings: runtime_unimplemented_op("x", pc) becomes (id, pc); the host
// (valhalla_host.cpp) maps the id back through program.bin.
extern "C" void runtime_unimplemented_op_id(uint32_t id, uint32_t pc);

#define FN(ret, name, params, args) \
    extern "C" __attribute__((export_name("jit_" #name), used)) ret jit_##name params { return name args; }
#define VAR(name, ...)
// void-returning wrappers: `return f(...)` of a void call is valid C++.
#include "gba_abi.def"
#undef FN
#undef VAR

