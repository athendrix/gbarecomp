// program_loader.h - loads the converter's generated cartridge code (SPEC 21 sandboxed JIT).
#pragma once
#include <cstdint>

// Reads game/program.bin and game/code.wasm, links the module (vh_code_load), builds the dispatch
// tables the runtime expects (RuntimeNativeProgram) and selects them. Aborts with a log line on error.
void vh_program_load(void);
// Call at the start of every update: if the host dropped generated code (a snapshot restore,
// SPEC 21.4), relink it (by hash when the host still has the module). Returns false while windows are still
// being linked (compile budget spent): the caller skips the tick. Never changes game state.
bool vh_program_check(void);
// Name of an op id recorded in program.bin (for runtime_unimplemented_op_id), or "?".
const char* vh_program_op_name(uint32_t id);
// Implemented by the host (valhalla_host.cpp): called once after runtime_select_native_program.
void vh_host_program_selected(void);
