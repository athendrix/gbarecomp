// program_loader.cpp - see program_loader.h and README.md ("Linking").
//
// game/code_NNN.wasm: the recompiled functions in windows of 256 (program.bin name order), one module per
// window, each exporting its own functions and importing only env.memory, env.table and env.jit_*
// (jit_exports.cpp). Valhalla allows 256 exports per vh_code_load and a module of at most 4 MB, so a
// large cartridge is a series of modules; a call into another window is a stub in the caller's module that
// does return_call_indirect through g_vh_book.slot[function index] (filled in as each window is linked).
#include "program_loader.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "mp2k_native.h"
#include "native_program.h"
#include "runtime_arm.h"
#include "symbol_lookup.h"
#include "valhalla.h"
#include "vh_abi_layout.h"
#include "vh_fast_mem.h"

// The shared runtime carries no cartridge: these satisfy the references of runtime_arm.cpp.
extern "C" const DispatchEntry kDispatchTable[] = {{0u, 0u, 0u, nullptr}};
extern "C" const unsigned kDispatchTableLen = 0;

namespace {

struct Name { uint32_t addr; std::string text; };
struct Program {
    std::vector<Name> names;
    std::vector<DispatchEntry> dispatch;
    std::vector<uint32_t> dispatch_fn;                // function index per dispatch entry
    std::vector<RuntimeNativeRamTemplate> ram;
    std::vector<uint32_t> ram_fn, ram_cart_fn;
    std::vector<std::vector<uint8_t>> ram_masks;
    std::vector<std::vector<RuntimeNativeRamInitializerWord>> ram_words;
    std::vector<std::string> ram_hash;
    std::vector<RuntimeNativeRamEntry> ram_entries;
    std::vector<gba::Mp2kNativeBinding> mp2k;
    std::vector<RuntimeNativeImageRange> ranges;
    RuntimeNativeImageDependencies deps{};
    RuntimeNativeProgram program{};
    std::vector<GbaSymbol> symbols;
    std::vector<std::string> ops;
    uint32_t chunks = 0; uint32_t wasm_total = 0;
    uint32_t accounting = 0; bool selected = false, dispatch_applied = false;
} g;

// JIT bookkeeping lives in declared scratch memory (SPEC 21.4): snapshots store it as zeros and
// restores never write it, so it neither enters state hashes nor is rolled back with them.
constexpr uint32_t kMaxFunctions = VH_MAX_SLOTS, kMaxChunks = kMaxFunctions / 256;
struct Book {
    uint32_t slot[kMaxFunctions];   // per function: table slot of its export (read by the generated stubs: keep first)
    int64_t generation;
    int32_t handle[kMaxChunks];
    uint8_t hashes[kMaxChunks][32];
    uint8_t have_hash[kMaxChunks];
    uint32_t linked;                // windows linked in this generation
};
}  // namespace
// slots before a relink (no heap use: the heap is game state); scratch too
static uint32_t g_prev_slots[kMaxFunctions];
static_assert(sizeof(Book) <= VH_BOOK_SIZE, "Book does not fit its fixed region (vh_abi_layout.h)");
// Address baked into generated code (gba_abi.def VAR g_vh_book); also the loader's own bookkeeping. It lives at the
// fixed address VH_BOOK_ADDR, outside the linker's data layout, so rebuilding the runtime never moves it.
#define g_vh_book (*reinterpret_cast<uint32_t(*)[VH_MAX_SLOTS]>(VH_BOOK_ADDR))
namespace {
Book& book = *reinterpret_cast<Book*>(VH_BOOK_ADDR);

[[noreturn]] void die(const char* msg) { vh_log(msg); abort(); }
void die_fmt(const char* fmt, int a) { char line[160]; snprintf(line, sizeof line, fmt, a); vh_log(line); abort(); }

struct Reader {
    const uint32_t* p; const uint32_t* end;
    uint32_t u32() { if (p >= end) die("program.bin: truncated"); return *p++; }
    std::string str() {
        const uint32_t n = u32(); const uint32_t words = (n + 3) / 4;
        if (static_cast<size_t>(end - p) < words) die("program.bin: truncated string");
        std::string s(reinterpret_cast<const char*>(p), n); p += words; return s;
    }
};

#ifndef GBA_VH_WINDOW
#define GBA_VH_WINDOW 256   // functions per code window (module); SPEC 21.1 allows at most 256 exports per vh_code_load
#endif
constexpr uint32_t kChunk = GBA_VH_WINDOW;

// Buffer the window bytes are mapped into (read-only by contract, left out of snapshots); sized for the
// largest window. Only used when a window is not in the host's cache.
uint8_t* map_buf = nullptr; uint32_t map_cap = 0;
void window_path(uint32_t chunk, char* out, size_t n) { snprintf(out, n, "game/code_%03u.wasm", chunk); }

// Returns 0 linked, 1 compile budget spent (retry next tick); aborts on any other error.
int link_chunk(uint32_t chunk, bool allow_cached) {
    const uint32_t first = chunk * kChunk;
    const uint32_t n = static_cast<uint32_t>(g.names.size() - first < kChunk ? g.names.size() - first : kChunk);
    vh_code_export ex[kChunk];
    for (uint32_t i = 0; i < n; ++i) {
        const std::string& s = g.names[first + i].text;
        ex[i] = {s.data(), static_cast<uint32_t>(s.size()), ":", 1u, -1, 0u};
    }
    int32_t h = VH_CODE_NOT_CACHED;
    if (allow_cached && book.have_hash[chunk]) h = vh_code_load_cached(book.hashes[chunk], ex, n);
    if (h < 0) {
        char path[48]; window_path(chunk, path, sizeof path);
        const int32_t sz = vh_asset_size(path);
        if (sz <= 0 || static_cast<uint32_t>(sz) > map_cap) die("gbarecomp/valhalla: code window missing or larger than the mapping buffer");
        if (vh_asset_map_n(path, static_cast<uint32_t>(strlen(path)), map_buf, map_cap) != sz) die("gbarecomp/valhalla: cannot map a code window");
        h = vh_code_load(map_buf, static_cast<uint32_t>(sz), ex, n);
    }
    if (h == VH_CODE_BUSY) return 1;
    if (h < 0) {
        char line[160]; snprintf(line, sizeof line, "gbarecomp/valhalla: vh_code_load failed (%d) for code window %u", h, chunk);
        die(line);
    }
    book.handle[chunk] = h;
    if (vh_code_hash(h, book.hashes[chunk]) == 0) book.have_hash[chunk] = 1;
    for (uint32_t i = 0; i < n; ++i) book.slot[first + i] = static_cast<uint32_t>(ex[i].slot);
    return 0;
}

// Link windows until all are in or the host's per-call compile budget is spent. True when complete.
bool link_pending(bool allow_cached) {
    while (book.linked < g.chunks) {
        if (link_chunk(book.linked, allow_cached) != 0) return false;
        ++book.linked;
    }
    return true;
}

void apply_slots() {
    auto fn = [&](uint32_t idx) { return reinterpret_cast<void (*)(void)>(static_cast<uintptr_t>(book.slot[idx])); };
    for (size_t i = 0; i < g.dispatch.size(); ++i) g.dispatch[i].fn = fn(g.dispatch_fn[i]);
    for (size_t i = 0; i < g.ram.size(); ++i) {
        g.ram[i].fn = fn(g.ram_fn[i]);
        g.ram[i].cart_fn = g.ram_cart_fn[i] == 0xFFFFFFFFu ? nullptr : fn(g.ram_cart_fn[i]);
    }
}

void check_abi(Reader r) {
    struct Sym { const char* name; uint32_t addr; };
    static const Sym here[] = {
#define FN(ret, name, params, args)
#define VAR(name, ...) {#name, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(&name))},
#include "gba_abi.def"
#undef FN
#undef VAR
    };
    const uint32_t n = r.u32();
    for (uint32_t i = 0; i < n; ++i) {
        const std::string name = r.str(); const uint32_t addr = r.u32();
        bool found = false;
        for (const auto& s : here) if (name == s.name) {
            found = true;
            if (s.addr != addr) { char line[200]; snprintf(line, sizeof line, "gbarecomp/valhalla: ABI mismatch: %s is at %u in this runtime, code.wasm was built for %u (converter and runtime are from different builds)", s.name, s.addr, addr); die(line); }
        }
        if (!found) die("gbarecomp/valhalla: code.wasm needs a runtime symbol this runtime lacks");
    }
}

void finish_link_impl() {
    apply_slots(); g.dispatch_applied = true;
    g.program.dispatch = g.dispatch.data(); g.program.dispatch_count = static_cast<uint32_t>(g.dispatch.size());
    g.program.ram_templates = g.ram.data(); g.program.ram_template_count = static_cast<uint32_t>(g.ram.size());
    g.program.ram_entries = g.ram_entries.data(); g.program.ram_entry_count = static_cast<uint32_t>(g.ram_entries.size());
    g.program.image_dependencies = &g.deps;
    g.program.mp2k_bindings = g.mp2k.data(); g.program.mp2k_binding_count = static_cast<uint32_t>(g.mp2k.size());
    g.program.guest_instruction_accounting = g.accounting != 0;
    runtime_select_native_program(&g.program);
    vh_host_program_selected();
    char line[160];
    snprintf(line, sizeof line, "gbarecomp/valhalla: linked %u functions from %u code window(s), %u bytes, %u dispatch entries",
             static_cast<unsigned>(g.names.size()), g.chunks, g.wasm_total, static_cast<unsigned>(g.dispatch.size()));
    vh_log(line);
    g.selected = true;
}

}  // namespace

const char* vh_program_op_name(uint32_t id) { return id < g.ops.size() ? g.ops[id].c_str() : "?"; }

void vh_program_load(void) {
    const int32_t blob_size = vh_asset_size("game/program.bin");
    if (blob_size <= 0) die("no game/program.bin in this rune");
    std::vector<uint32_t> blob((static_cast<size_t>(blob_size) + 3) / 4);
    vh_asset_read("game/program.bin", blob.data(), static_cast<size_t>(blob_size));
    Reader top{blob.data(), blob.data() + blob_size / 4};
    if (top.u32() != 0x50414247u || top.u32() != 1u) die("program.bin: bad magic or version");
    const uint32_t nsec = top.u32();
    Reader names{}, dispatch{}, ramtpl{}, ramentries{}, mp2k{}, ranges{}, ops{}, meta{}, abi{};
    for (uint32_t s = 0; s < nsec; ++s) {
        const uint32_t tag = top.u32(), n = top.u32();
        if (static_cast<size_t>(top.end - top.p) < n) die("program.bin: truncated section");
        Reader sec{top.p, top.p + n}; top.p += n;
        switch (tag) { case 1: names = sec; break; case 2: dispatch = sec; break; case 3: ramtpl = sec; break; case 4: ramentries = sec; break;
            case 5: mp2k = sec; break; case 6: ranges = sec; break; case 8: ops = sec; break; case 9: meta = sec; break; case 10: abi = sec; break; default: break; }
    }
    if (abi.p) check_abi(abi); else die("program.bin has no ABI section (not produced by the converter)");
    for (uint32_t n = names.u32(); n; --n) { Name nm; nm.addr = names.u32(); nm.text = names.str(); g.names.push_back(std::move(nm)); }
    if (g.names.size() > kMaxFunctions) die("too many functions for this runtime");
    vh_scratch(&book, sizeof book); vh_scratch(g_prev_slots, sizeof g_prev_slots);
    for (uint32_t n = dispatch.u32(); n; --n) {
        DispatchEntry e{}; e.addr = dispatch.u32(); const uint32_t flags = dispatch.u32();
        e.thumb = flags & 0xFF; e.resume = (flags >> 8) & 0xFF; g.dispatch_fn.push_back(dispatch.u32()); g.dispatch.push_back(e);
    }
    {   // RAM templates
        const uint32_t n = ramtpl.u32();
        g.ram.resize(n); g.ram_masks.resize(n); g.ram_words.resize(n); g.ram_hash.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            RuntimeNativeRamTemplate& t = g.ram[i]; t = RuntimeNativeRamTemplate{};
            t.size = ramtpl.u32(); t.thumb = static_cast<uint8_t>(ramtpl.u32());
            g.ram_fn.push_back(ramtpl.u32()); g.ram_cart_fn.push_back(ramtpl.u32());
            if (ramtpl.u32()) {
                auto& m = g.ram_masks[i]; m.resize(t.size);
                for (uint32_t o = 0; o < t.size; o += 4) { const uint32_t w = ramtpl.u32(); for (uint32_t b = 0; b < 4 && o + b < t.size; ++b) m[o + b] = static_cast<uint8_t>(w >> (8 * b)); }
                t.masks = m.data();
            }
            t.source_offset = ramtpl.u32(); t.source_image_size = ramtpl.u32();
            if (ramtpl.u32()) { g.ram_hash[i] = ramtpl.str(); t.source_image_sha1 = g.ram_hash[i].c_str(); }
            const uint32_t nw = ramtpl.u32();
            for (uint32_t w = 0; w < nw; ++w) { RuntimeNativeRamInitializerWord iw{ramtpl.u32(), ramtpl.u32(), ramtpl.u32()}; g.ram_words[i].push_back(iw); }
            if (nw) { t.initializer_words = g.ram_words[i].data(); t.initializer_word_count = nw; }
        }
    }
    for (uint32_t n = ramentries.u32(); n; --n) {
        const uint32_t lo = ramentries.u32(), hi = ramentries.u32(), idx = ramentries.u32(), off = ramentries.u32();
        g.ram_entries.push_back({static_cast<uint64_t>(lo) | (static_cast<uint64_t>(hi) << 32), idx, off});
    }
    for (uint32_t n = mp2k.u32(); n; --n) {
        gba::Mp2kNativeBinding b; b.entry_pc = mp2k.u32(); b.rom_offset = mp2k.u32(); b.guard_size = mp2k.u32();
        const uint32_t f = mp2k.u32(); b.family = f == 0 ? gba::Mp2kNativeFamily::Mono : f == 1 ? gba::Mp2kNativeFamily::Stereo : gba::Mp2kNativeFamily::Unknown;
        g.mp2k.push_back(b);
    }
    { const bool complete = ranges.u32() != 0; for (uint32_t n = ranges.u32(); n; --n) { const uint32_t o = ranges.u32(), s = ranges.u32(); g.ranges.push_back({o, s}); }
      if (g.ranges.empty()) g.ranges.push_back({0u, 0u});
      g.deps = {g.ranges.data(), static_cast<uint32_t>(g.ranges.size()), complete}; }
    for (uint32_t n = ops.u32(); n; --n) g.ops.push_back(ops.str());
    const uint32_t accounting = meta.p && meta.end - meta.p >= 2 ? (meta.p[1] != 0) : 0;

    // Symbols for dispatch-miss reports.
    for (const auto& nm : g.names) if (nm.addr) g.symbols.push_back({nm.addr, nm.text.c_str()});
    std::sort(g.symbols.begin(), g.symbols.end(), [](const GbaSymbol& a, const GbaSymbol& b) { return a.addr < b.addr; });
    gba_symbol_register_cart(g.symbols.data(), static_cast<unsigned>(g.symbols.size()));

    // Code: one module per window of 256 functions (see the header comment).
    g.accounting = accounting;
    g.chunks = static_cast<uint32_t>((g.names.size() + kChunk - 1) / kChunk);
    if (g.chunks > kMaxChunks) die("too many code windows");
    for (uint32_t c = 0; c < g.chunks; ++c) {
        char path[48]; window_path(c, path, sizeof path);
        const int32_t sz = vh_asset_size(path);
        if (sz <= 0) die("a code window is missing from this rune");
        if (static_cast<uint32_t>(sz) > map_cap) map_cap = static_cast<uint32_t>(sz);
        g.wasm_total += static_cast<uint32_t>(sz);
    }
    map_buf = static_cast<uint8_t*>(malloc(map_cap));
    for (uint32_t c = 0; c < kMaxChunks; ++c) book.handle[c] = -1;
    book.generation = vh_code_generation(); book.linked = 0;
    if (link_pending(false)) finish_link_impl();
    else vh_log("gbarecomp/valhalla: compile budget spent during init; linking continues on the next ticks");
}

bool vh_program_check(void) {
    const int64_t gen = vh_code_generation();
    if (gen != book.generation) {
        // The host dropped every generated module (snapshot restore). Relink the same windows: lowest
        // free slots first, so every function gets the slot it had; verify rather than assume.
        memcpy(g_prev_slots, book.slot, g.names.size() * sizeof(uint32_t));
        book.generation = gen; book.linked = 0; g.selected = false;
    }
    if (g.selected) return true;
    const bool relink = book.have_hash[0] != 0;
    if (!link_pending(relink)) return false;       // compile budget spent: finish on a later tick
    if (g.dispatch_applied) {
        if (memcmp(g_prev_slots, book.slot, g.names.size() * sizeof(uint32_t)) != 0) { apply_slots(); vh_log("gbarecomp/valhalla: slots changed after relink; dispatch tables rewritten"); }
        g.selected = true;
    } else finish_link_impl();
    return true;
}
