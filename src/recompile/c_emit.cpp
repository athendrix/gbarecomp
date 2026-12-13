// c_emit.cpp — see c_emit.h.
#include "c_emit.h"

#include <cstring>

namespace gbarecomp {

namespace {

struct Constant { const char* name; const char* value; };
// Macro constants the emitters reference by name (runtime_arm_types.h).
constexpr Constant kConstants[] = {
    {"CPSR_N_BIT", "0x80000000u"}, {"CPSR_Z_BIT", "0x40000000u"}, {"CPSR_C_BIT", "0x20000000u"},
    {"CPSR_V_BIT", "0x10000000u"}, {"CPSR_I_BIT", "0x80u"}, {"CPSR_F_BIT", "0x40u"}, {"CPSR_T_BIT", "0x20u"},
    {"RUNTIME_TRACE_DISPATCH", "1u"}, {"RUNTIME_TRACE_EXCHANGE", "2u"}, {"RUNTIME_TRACE_SWI", "3u"},
    {"RUNTIME_TRACE_MEM_WRITE", "4u"}, {"RUNTIME_TRACE_BRANCH", "5u"}, {"RUNTIME_TRACE_IRQ", "6u"},
    {"RUNTIME_TRACE_CALL", "7u"}, {"RUNTIME_TRACE_MEM_READ", "8u"},
};

// Runtime C ABI calls that plain-C output reaches through prelude inline helpers instead (memory fast paths,
// flag setters, condition tests, data-access cycle counts): same semantics, no call out of the module.
// runtime_arm.h maps these names back to the real functions for builds that compile this C directly.
constexpr Constant kInlineHelpers[] = {
    {"bus_read_u32", "gba_rd32"}, {"bus_read_u16", "gba_rd16"}, {"bus_read_u8", "gba_rd8"},
    {"bus_write_u32", "gba_wr32"}, {"bus_write_u16", "gba_wr16"}, {"bus_write_u8", "gba_wr8"},
    {"runtime_mem_cycles", "gba_mem_cycles"}, {"arm_cond_passes", "gba_cond"},
    {"arm_set_nz", "gba_nz"}, {"arm_set_nzc_logic", "gba_nzc_logic"},
    {"arm_set_nzcv_add", "gba_nzcv_add"}, {"arm_set_nzcv_sub", "gba_nzcv_sub"},
    {"arm_set_nzcv_adc", "gba_nzcv_adc"}, {"arm_set_nzcv_sbc", "gba_nzcv_sbc"},
    {"runtime_native_ram_instruction_matches_masked", "gba_ram_match_m"},
    {"runtime_native_ram_instruction_matches", "gba_ram_match"},
};

bool is_ident_char(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || (c >= '0' && c <= '9'); }

// Index just past the ')' matching the '(' at `open`.
size_t match_paren(const std::string& s, size_t open) {
    int depth = 0;
    for (size_t i = open; i < s.size(); ++i) {
        if (s[i] == '(') ++depth;
        else if (s[i] == ')' && --depth == 0) return i + 1;
    }
    return std::string::npos;
}

// Remove `#if ... defined(__cplusplus) ... #endif` blocks (C++-only constructs).
std::string strip_cxx_blocks(const std::string& in) {
    std::string out; out.reserve(in.size());
    size_t pos = 0;
    while (pos < in.size()) {
        size_t eol = in.find('\n', pos);
        if (eol == std::string::npos) eol = in.size() - 1;
        const std::string line = in.substr(pos, eol - pos + 1);
        if (line.rfind("#if ", 0) == 0 && line.find("defined(__cplusplus)") != std::string::npos) {
            int depth = 1; pos = eol + 1;
            while (pos < in.size() && depth > 0) {
                size_t e2 = in.find('\n', pos); if (e2 == std::string::npos) e2 = in.size() - 1;
                const std::string l2 = in.substr(pos, e2 - pos + 1);
                if (l2.rfind("#if", 0) == 0) ++depth; else if (l2.rfind("#endif", 0) == 0) --depth;
                pos = e2 + 1;
            }
            continue;
        }
        out += line; pos = eol + 1;
    }
    return out;
}


// Plain-C output is run by hosts without per-instruction observers (no instruction trace, no break PCs, no session
// mode), so two per-instruction guards of the exact emission are redundant there and only get in the way of the
// compiler (a call on a cold path ends the basic block and defeats load/store forwarding between instructions):
//   * `if (g_runtime_slow_path) {...block boundary...}` of a non-leader instruction: the flag can only be raised by
//     a device store (bus_write_*), a CPSR write or another runtime call, so it is kept only when the preceding
//     instructions since the last boundary contain such a call or a jump target (a label) intervenes;
//   * `if (runtime_trace_enabled()) runtime_trace_event(...)` (debug trace of memory writes), unless keep_trace.
bool is_benign_runtime_call(const std::string& id) {
    static const char* const ok[] = {"runtime_trace_enabled", "runtime_trace_event", "runtime_prefetch_adjust",
        "runtime_refill_cycles", "runtime_mul_cycles", "runtime_mrs_cpsr", "runtime_mrs_spsr", "runtime_read_user_reg",
        "runtime_native_ram_instruction_matches", "runtime_native_ram_instruction_matches_masked", "runtime_native_arm_immediate"};
    for (const char* o : ok) if (id == o) return true;
    return false;
}

std::string lean_c_body(const std::string& in, bool keep_trace) {
    std::string out; out.reserve(in.size());
    bool dirty = true;   // a call that can raise g_runtime_slow_path happened since the last boundary
    size_t pos = 0;
    while (pos < in.size()) {
        size_t eol = in.find('\n', pos);
        if (eol == std::string::npos) eol = in.size() - 1;
        const std::string line = in.substr(pos, eol - pos + 1);
        pos = eol + 1;
        const size_t a = line.find_first_not_of(' ');
        const bool is_label = a == 0 && line.compare(0, 2, "L_") == 0;
        if (!keep_trace && line.compare(a == std::string::npos ? 0 : a, 31, "if (runtime_trace_enabled()) ru") == 0) continue;
        if (a != std::string::npos && line.compare(a, 30, "if (g_runtime_slow_path) { con") == 0) {
            if (!dirty) continue;      // nothing since the last boundary could have raised the flag
            dirty = false; out += line; continue;
        }
        if (is_label) dirty = true;    // reachable from elsewhere: the flag state is unknown
        if (a != std::string::npos && line.compare(a, 26, "{ const uint32_t _p = _blk") == 0) { dirty = false; out += line; continue; }
        // calls in this line that can raise the flag
        if (line.find("gba_wr") != std::string::npos || line.find("bus_write") != std::string::npos) dirty = true;
        for (size_t i = 0; i + 8 < line.size(); ) {
            if (line.compare(i, 8, "runtime_") == 0 && (i == 0 || !is_ident_char(line[i - 1]))) {
                size_t j = i; while (j < line.size() && is_ident_char(line[j])) ++j;
                if (!is_benign_runtime_call(line.substr(i, j - i))) dirty = true;
                i = j;
            } else ++i;
        }
        out += line;
    }
    return out;
}
}  // namespace

const char* c_function_return_type(TailStyle t) { return t == TailStyle::Trampoline ? "gba_fn" : "void"; }

std::string expand_function_body_for_c(const std::string& body, const CEmitOptions& opt) {
    const std::string src = strip_cxx_blocks(body);
    std::string out; out.reserve(src.size() + src.size() / 8);
    const bool tramp = opt.tail == TailStyle::Trampoline;
    for (size_t i = 0; i < src.size();) {
        const char c = src[i];
        if (c == '"') {  // string literal: only runtime_unimplemented_op takes one
            size_t j = i + 1; while (j < src.size() && src[j] != '"') j += (src[j] == '\\') ? 2 : 1;
            const std::string text = src.substr(i + 1, j - i - 1);
            if (opt.op_names) {
                size_t id = 0; for (; id < opt.op_names->size(); ++id) if ((*opt.op_names)[id] == text) break;
                if (id == opt.op_names->size()) opt.op_names->push_back(text);
                out += std::to_string(id) + "u";
            } else out += "0u";
            i = j + 1; continue;
        }
        if (c == '/' && i + 1 < src.size() && src[i + 1] == '*') {  // keep comments as they are
            size_t j = src.find("*/", i + 2); j = (j == std::string::npos) ? src.size() : j + 2;
            out.append(src, i, j - i); i = j; continue;
        }
        if (is_ident_char(c) && (i == 0 || !is_ident_char(src[i - 1]))) {
            size_t j = i; while (j < src.size() && is_ident_char(src[j])) ++j;
            const std::string id = src.substr(i, j - i);
            if (id.compare(0, 15, "GBARECOMP_TAIL_") == 0 && j < src.size() && src[j] == '(') {
                const size_t end = match_paren(src, j);
                const std::string arg = src.substr(j + 1, end - j - 2);
                const char* callee = nullptr; bool named = false;
                if (id == "GBARECOMP_TAIL_CALL") named = true;
                else if (id == "GBARECOMP_TAIL_DISPATCH") callee = tramp ? "runtime_dispatch_tail_tramp" : "runtime_dispatch_tail";
                else if (id == "GBARECOMP_TAIL_DISPATCH_WITH_EXCHANGE") callee = tramp ? "runtime_dispatch_with_exchange_tail_tramp" : "runtime_dispatch_with_exchange_tail";
                else if (id == "GBARECOMP_TAIL_SWI") callee = tramp ? "runtime_swi_tail_tramp" : "runtime_swi_tail";
                if (named) {
                    out += tramp ? "return " + arg : "__attribute__((musttail)) return " + arg + "()";
                } else if (callee) {
                    out += "g_runtime_tail_arg = (" + arg + "); ";
                    out += tramp ? std::string("return ") + callee + "()" : std::string("__attribute__((musttail)) return ") + callee + "()";
                } else { out += id; i = j; continue; }
                i = end; continue;
            }
            if (id == "runtime_unimplemented_op") { out += "runtime_unimplemented_op_id"; i = j; continue; }
            bool replaced = false;
            for (const auto& k : kConstants) if (id == k.name) { out += k.value; replaced = true; break; }
            if (!replaced) for (const auto& k : kInlineHelpers) if (id == k.name) { out += k.value; replaced = true; break; }
            if (replaced) { i = j; continue; }
            out += id; i = j; continue;
        }
        out += c; ++i;
    }
    if (!tramp && opt.lean) out = lean_c_body(out, opt.keep_trace);
    if (tramp) {  // trampoline: plain `return;` hands control back to the driver loop
        std::string r; r.reserve(out.size());
        for (size_t i = 0; i < out.size();) {
            if (out.compare(i, 7, "return;") == 0 && (i == 0 || !is_ident_char(out[i - 1]))) { r += "return 0;"; i += 7; }
            else r += out[i++];
        }
        out.swap(r);
        // Direct (non-tail) calls to recompiled functions run the callee's trampoline to completion.
        std::string q; q.reserve(r.size());
        size_t pos = 0;
        while (pos < out.size()) {
            size_t eol = out.find('\n', pos); if (eol == std::string::npos) eol = out.size() - 1;
            std::string line = out.substr(pos, eol - pos + 1);
            size_t a = line.find_first_not_of(' ');
            if (a != std::string::npos && line.compare(line.size() - 4, 4, "();\n") == 0) {
                std::string id = line.substr(a, line.size() - 4 - a);
                bool ok = !id.empty(); for (char ch : id) ok = ok && is_ident_char(ch);
                if (ok && id.compare(0, 8, "runtime_") != 0) line = line.substr(0, a) + "gba_run(" + id + ");\n";
            }
            q += line; pos = eol + 1;
        }
        out.swap(q);
    }
    return out;
}

}  // namespace gbarecomp
