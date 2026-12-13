// converter.cpp - the GBARecomp converter rune's driver (a wasm32-wasip1 command, SPEC 28.8).
//
//   /in/<cart>.gba [/in/<cart>.toml]  ->  /out/manifest.toml, /out/main.wasm, /out/game/{game.gba,program.bin,code.wasm}
//
// Steps, all in this one module: gba_recompile (the analyzer+emitter, `main` renamed) emits plain C and
// the program blob into /tmp/gen; gbacc (the bundled small C compiler) turns the C into a wasm module
// that Valhalla's sandboxed JIT accepts; the shared hardware runtime (/self/main.wasm, built once by
// platform/valhalla/build.sh --jit) is copied unchanged. Nothing here reads a clock or random source,
// so the same converter and cart give a byte-identical rune (`valhalla convert --verify`).
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

extern "C" {
#include "gbacc.h"
}
#include "../../../src/gba/sha1.h"

extern "C++" int gba_recompile_main(int argc, char** argv);

namespace fs = std::filesystem;
namespace {

bool read_file(const std::string& path, std::string* out) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    std::fseek(f, 0, SEEK_END); const long n = std::ftell(f); std::fseek(f, 0, SEEK_SET);
    out->resize(static_cast<size_t>(n));
    const bool ok = n == 0 || std::fread(out->data(), 1, out->size(), f) == out->size();
    std::fclose(f); return ok;
}
bool write_file(const std::string& path, const void* data, size_t n) {
    std::error_code ec; fs::create_directories(fs::path(path).parent_path(), ec);
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) { std::fprintf(stderr, "cannot write %s\n", path.c_str()); return false; }
    const bool ok = n == 0 || std::fwrite(data, 1, n, f) == n;
    std::fclose(f); return ok;
}
void put_u32(std::string& s, uint32_t v) { for (int i = 0; i < 4; ++i) s.push_back(static_cast<char>(v >> (8 * i))); }

// Append the ABI section (tag 10: the runtime data-symbol addresses generated code was compiled
// against) to program.bin and bump the section count; the runtime verifies them at startup.
bool add_abi_section(std::string& blob, const std::string& abi_addrs) {
    std::vector<std::pair<std::string, uint32_t>> syms;
    size_t pos = 0;
    while (pos < abi_addrs.size()) {
        size_t eol = abi_addrs.find('\n', pos); if (eol == std::string::npos) eol = abi_addrs.size();
        const std::string line = abi_addrs.substr(pos, eol - pos); pos = eol + 1;
        const size_t sp = line.find(' '); if (sp == std::string::npos) continue;
        syms.emplace_back(line.substr(0, sp), static_cast<uint32_t>(std::strtoul(line.c_str() + sp + 1, nullptr, 0)));
    }
    std::string words; put_u32(words, static_cast<uint32_t>(syms.size()));
    for (const auto& s : syms) {
        put_u32(words, static_cast<uint32_t>(s.first.size()));
        std::string padded = s.first; while (padded.size() % 4) padded.push_back('\0');
        words += padded; put_u32(words, s.second);
    }
    if (blob.size() < 12) return false;
    uint32_t count; std::memcpy(&count, blob.data() + 8, 4); ++count; std::memcpy(&blob[8], &count, 4);
    put_u32(blob, 10u); put_u32(blob, static_cast<uint32_t>(words.size() / 4)); blob += words;
    return true;
}

// program.bin section 1 (function names, in link order): u32 count, then {u32 address, u32 length, padded text}.
bool read_names(const std::string& blob, std::vector<std::string>* names) {
    const uint32_t* w = reinterpret_cast<const uint32_t*>(blob.data());
    const uint32_t* end = w + blob.size() / 4;
    if (end - w < 3 || w[0] != 0x50414247u) return false;
    const uint32_t nsec = w[2]; w += 3;
    for (uint32_t s = 0; s < nsec && end - w >= 2; ++s) {
        const uint32_t tag = w[0], n = w[1]; w += 2;
        if (static_cast<size_t>(end - w) < n) return false;
        if (tag == 1) {
            const uint32_t* p = w; const uint32_t count = *p++;
            for (uint32_t i = 0; i < count; ++i) {
                p++;  // address
                const uint32_t len = *p++;
                names->emplace_back(reinterpret_cast<const char*>(p), len); p += (len + 3) / 4;
            }
            return true;
        }
        w += n;
    }
    return false;
}

uint32_t addr_of(const std::string& addrs, const std::string& name) {
    size_t pos = 0;
    while (pos < addrs.size()) {
        size_t eol = addrs.find('\n', pos); if (eol == std::string::npos) eol = addrs.size();
        const std::string line = addrs.substr(pos, eol - pos); pos = eol + 1;
        const size_t sp = line.find(' ');
        if (sp != std::string::npos && line.compare(0, sp, name) == 0) return static_cast<uint32_t>(std::strtoul(line.c_str() + sp + 1, nullptr, 0));
    }
    return 0;
}

std::string substitute(std::string text, const std::string& key, const std::string& value) {
    for (size_t at; (at = text.find(key)) != std::string::npos;) text.replace(at, key.size(), value);
    return text;
}

// Header title (12 bytes at 0xA0), reduced to a manifest-safe display name.
std::string cart_title(const std::string& rom) {
    std::string t;
    for (size_t i = 0xA0; i < 0xAC && i < rom.size(); ++i) { const char c = rom[i]; if (c == 0) break; if (c >= 32 && c < 127 && c != '"' && c != '\\') t.push_back(c); }
    while (!t.empty() && t.back() == ' ') t.pop_back();
    return t.empty() ? "GBA game" : t;
}

}  // namespace

int main() {
    // 1. Find the cartridge in /in (the first *.gba by name) and an optional <stem>.toml next to it.
    std::string cart_path, config_path, save_path;
    {
        std::vector<std::string> names;
        std::error_code ec;
        for (const auto& e : fs::directory_iterator("/in", ec)) if (e.is_regular_file()) names.push_back(e.path().filename().string());
        std::sort(names.begin(), names.end());
        for (const auto& n : names) if (n.size() > 4 && n.compare(n.size() - 4, 4, ".gba") == 0) { cart_path = "/in/" + n; break; }
        if (cart_path.empty()) { std::fprintf(stderr, "no .gba file in /in\n"); return 2; }
        const std::string toml = cart_path.substr(0, cart_path.size() - 4) + ".toml";
        if (fs::exists(toml, ec)) config_path = toml;
        const std::string sav = cart_path.substr(0, cart_path.size() - 4) + ".sav";
        if (fs::exists(sav, ec)) save_path = sav;
    }
    std::string rom;
    if (!read_file(cart_path, &rom) || rom.size() < 0xC0) { std::fprintf(stderr, "cannot read a GBA image from %s\n", cart_path.c_str()); return 2; }
    const std::string sha1 = gba::sha1(reinterpret_cast<const uint8_t*>(rom.data()), rom.size()).hex();
    std::printf("converting %s (%zu bytes, sha1 %s)%s\n", cart_path.c_str(), rom.size(), sha1.c_str(), config_path.empty() ? "" : " with its .toml config");

    // 2. Analyze and emit plain C + program blob (the emitter, built for wasm).
    std::vector<std::string> args = {"gba_recompile", "--rom", cart_path, "--entry", "0x08000000", "--out", "/tmp/gen",
                                     "--lang", "c", "--tail", "musttail", "--program-blob"};
    if (!config_path.empty()) { args.push_back("--config"); args.push_back(config_path); }
    std::vector<char*> argv; for (auto& a : args) argv.push_back(a.data());
    if (gba_recompile_main(static_cast<int>(argv.size()), argv.data()) != 0) { std::fprintf(stderr, "gba_recompile failed\n"); return 1; }
    std::fflush(stdout);

    // 3. Compile the C with gbacc against the runtime ABI prelude and the fixed data addresses.
    std::string prelude, addrs, header, blob;
    if (!read_file("/self/gba_c_abi.h", &prelude) || !read_file("/self/abi_addrs.txt", &addrs)) { std::fprintf(stderr, "converter is missing its ABI files\n"); return 1; }
    if (!read_file("/tmp/gen/recompiled.h", &header) || !read_file("/tmp/gen/program.bin", &blob)) { std::fprintf(stderr, "emitter output missing\n"); return 1; }
    std::vector<std::string> shard_names;
    { std::error_code ec; for (const auto& e : fs::directory_iterator("/tmp/gen", ec)) { const std::string n = e.path().filename().string();
        if (n.size() > 2 && n.compare(n.size() - 2, 2, ".c") == 0) shard_names.push_back(n); } }
    std::sort(shard_names.begin(), shard_names.end());
    std::vector<std::string> shard_text(shard_names.size());
    std::vector<gbacc_source> srcs = {{"gba_c_abi.h", prelude.data(), prelude.size()}, {"recompiled.h", header.data(), header.size()}};
    for (size_t i = 0; i < shard_names.size(); ++i) {
        if (!read_file("/tmp/gen/" + shard_names[i], &shard_text[i])) return 1;
        srcs.push_back({shard_names[i].c_str(), shard_text[i].data(), shard_text[i].size()});
    }
    // One module per window of 256 functions (SPEC 21: <= 256 exports per vh_code_load, module <= 4 MB).
    std::vector<std::string> names; std::vector<const char*> name_ptrs;
    if (!read_names(blob, &names)) { std::fprintf(stderr, "program.bin has no function names\n"); return 1; }
    for (const auto& n : names) name_ptrs.push_back(n.c_str());
    const uint32_t book_addr = addr_of(addrs, "g_vh_book");
    if (!book_addr) { std::fprintf(stderr, "abi_addrs.txt has no g_vh_book\n"); return 1; }
    constexpr unsigned kWindow = 256;
    gbacc_inline = 1;   // speed first: inline small static callees (prelude helpers) at their call sites; ~+70 % code, still inside the limits below
    gbacc_module* mods = nullptr; unsigned nmods = 0; char err[512];
    if (gbacc_compile_split(srcs.data(), static_cast<int>(srcs.size()), addrs.c_str(), name_ptrs.data(), static_cast<unsigned>(name_ptrs.size()),
                            kWindow, book_addr, &mods, &nmods, err, sizeof err) != 0) { std::fprintf(stderr, "gbacc: %s\n", err); return 1; }
    size_t wasm_len = 0; unsigned max_module = 0, stubs = 0;
    for (unsigned m = 0; m < nmods; ++m) { wasm_len += mods[m].len; max_module = std::max<unsigned>(max_module, static_cast<unsigned>(mods[m].len)); stubs += mods[m].stubs; }
    std::printf("gbacc: %u functions in %u code windows (largest %u bytes, %u cross-window stubs), %zu bytes of wasm, %u body bytes\n",
                gbacc_last_stats.functions, nmods, max_module, stubs, wasm_len, gbacc_last_stats.body_bytes);
    if (!add_abi_section(blob, addrs)) return 1;

    // 4. Assemble the rune: shared runtime, generated code, tables, cartridge, manifest.
    std::string runtime, manifest;
    if (!read_file("/self/runtime.wasm", &runtime) || !read_file("/self/game_manifest.toml", &manifest)) { std::fprintf(stderr, "converter is missing the runtime\n"); return 1; }
    const unsigned module_kb = (max_module + 1023) / 1024;
    const unsigned total_kb = static_cast<unsigned>((wasm_len + 1023) / 1024);
    manifest = substitute(manifest, "@ID@", "local.gbarecomp." + sha1.substr(0, 16));
    manifest = substitute(manifest, "@NAME@", cart_title(rom));
    // Heap holds the program tables (names, dispatch, RAM templates) plus the machine: scale with the table size.
    manifest = substitute(manifest, "@MEMORY_MB@", std::to_string(std::min<size_t>(1024, 32 + (blob.size() * 6) / (1024 * 1024))));
    manifest = substitute(manifest, "@MAX_MODULE_KB@", std::to_string(std::min(4096u, module_kb + 16)));
    manifest = substitute(manifest, "@MAX_MODULES@", std::to_string(std::min(16384u, nmods + 16)));
    manifest = substitute(manifest, "@MAX_CODE_MB@", std::to_string(std::min(512u, total_kb / 1024 + 4)));
    manifest = substitute(manifest, "@MAX_KB_PER_CALL@", std::to_string(std::min(16384u, module_kb * 4 + 64)));
    manifest = substitute(manifest, "@MAX_SLOTS@", std::to_string(std::min(262144u, (static_cast<unsigned>(names.size()) + 255) / 256 * 256 + 256)));
    bool ok = write_file("/out/manifest.toml", manifest.data(), manifest.size()) &&
              write_file("/out/main.wasm", runtime.data(), runtime.size()) &&
              write_file("/out/game/game.gba", rom.data(), rom.size()) &&
              write_file("/out/game/program.bin", blob.data(), blob.size());
    for (unsigned m = 0; ok && m < nmods; ++m) { char path[48]; std::snprintf(path, sizeof path, "/out/game/code_%03u.wasm", m); ok = write_file(path, mods[m].wasm, mods[m].len); std::free(mods[m].wasm); }
    std::free(mods);
    // A same-stem .sav beside the cartridge is the initial battery save (used until the player's own save exists).
    if (ok && !save_path.empty()) { std::string sav; if (read_file(save_path, &sav)) ok = write_file("/out/game/initial.sav", sav.data(), sav.size()); }
    if (!ok) return 1;
    std::printf("wrote rune files: runtime %zu bytes, code %zu bytes in %u windows, program tables %zu bytes\n", runtime.size(), wasm_len, nmods, blob.size());
    return 0;
}
