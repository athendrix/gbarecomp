/* gbacc command line: gbacc [-s symaddrs.txt] -o out.wasm in.c... */
#include "gbacc.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static char* slurp(const char* path, size_t* n) {
    FILE* f = fopen(path, "rb"); if (!f) { fprintf(stderr, "gbacc: cannot read %s\n", path); exit(1); }
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    char* b = malloc(sz + 1); if (fread(b, 1, sz, f) != (size_t)sz) exit(1); b[sz] = 0; fclose(f); *n = sz; return b;
}
/* Split mode (what the converter rune does): gbacc -s syms.txt --split DIR --order names.txt --per 256 --slot 0xADDR in.c...
 * writes DIR/code_NNN.wasm, one module per window of `per` functions of the order file (one name per line). */
static int split_main(const char* dir, const char* order, unsigned per, unsigned slot, const char* syms, gbacc_source* src, int n) {
    size_t l; char* ot = slurp(order, &l); const char** names = 0; unsigned nn = 0, cap = 0;
    for (char* p = strtok(ot, "\n"); p; p = strtok(0, "\n")) { if (nn == cap) { cap = cap ? cap * 2 : 1024; names = realloc(names, cap * sizeof *names); } names[nn++] = p; }
    char* symtext = syms ? slurp(syms, &l) : 0; gbacc_module* mods; unsigned nm; char err[512];
    if (gbacc_compile_split(src, n, symtext, names, nn, per, slot, &mods, &nm, err, sizeof err)) { fprintf(stderr, "gbacc: %s\n", err); return 1; }
    size_t total = 0;
    for (unsigned m = 0; m < nm; m++) { char path[512]; snprintf(path, sizeof path, "%s/code_%03u.wasm", dir, m); FILE* f = fopen(path, "wb"); fwrite(mods[m].wasm, 1, mods[m].len, f); fclose(f); total += mods[m].len; }
    fprintf(stderr, "gbacc: %u windows, %zu bytes of wasm\n", nm, total); return 0;
}
int main(int argc, char** argv) {
    const char *out = "a.wasm", *syms = 0; gbacc_source src[256]; int n = 0; char* symtext = 0;
    const char *split = 0, *order = 0; unsigned per = 256, slot = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--inline")) gbacc_inline = 1;
        else if (!strcmp(argv[i], "--no-inline")) gbacc_inline = 0;
        else if (!strcmp(argv[i], "--split") && i + 1 < argc) split = argv[++i];
        else if (!strcmp(argv[i], "--order") && i + 1 < argc) order = argv[++i];
        else if (!strcmp(argv[i], "--per") && i + 1 < argc) per = (unsigned)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--slot") && i + 1 < argc) slot = (unsigned)strtoul(argv[++i], 0, 0);
        else if (!strcmp(argv[i], "-o") && i + 1 < argc) out = argv[++i];
        else if (!strcmp(argv[i], "-s") && i + 1 < argc) syms = argv[++i];
        else { size_t l; src[n].text = slurp(argv[i], &l); src[n].len = l; src[n].name = argv[i]; n++; }
    }
    if (split) return split_main(split, order, per, slot, syms, src, n);
    if (syms) { size_t l; symtext = slurp(syms, &l); }
    uint8_t* m; size_t ml; char err[512];
    if (gbacc_compile(src, n, symtext, &m, &ml, err, sizeof err)) { fprintf(stderr, "gbacc: %s\n", err); return 1; }
    FILE* f = fopen(out, "wb"); fwrite(m, 1, ml, f); fclose(f);
    fprintf(stderr, "gbacc: %u functions, %u imports, %u bytes of code, module %zu bytes\n", gbacc_last_stats.functions, gbacc_last_stats.imports, gbacc_last_stats.body_bytes, ml);
    return 0;
}
