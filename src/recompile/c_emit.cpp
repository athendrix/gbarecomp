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
            if (replaced) { i = j; continue; }
            out += id; i = j; continue;
        }
        out += c; ++i;
    }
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
