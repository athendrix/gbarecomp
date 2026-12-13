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
int main(int argc, char** argv) {
    const char *out = "a.wasm", *syms = 0; gbacc_source src[256]; int n = 0; char* symtext = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-o") && i + 1 < argc) out = argv[++i];
        else if (!strcmp(argv[i], "-s") && i + 1 < argc) syms = argv[++i];
        else { size_t l; src[n].text = slurp(argv[i], &l); src[n].len = l; src[n].name = argv[i]; n++; }
    }
    if (syms) { size_t l; symtext = slurp(syms, &l); }
    uint8_t* m; size_t ml; char err[512];
    if (gbacc_compile(src, n, symtext, &m, &ml, err, sizeof err)) { fprintf(stderr, "gbacc: %s\n", err); return 1; }
    FILE* f = fopen(out, "wb"); fwrite(m, 1, ml, f); fclose(f);
    fprintf(stderr, "gbacc: %u functions, %u imports, %u bytes of code, module %zu bytes\n", gbacc_last_stats.functions, gbacc_last_stats.imports, gbacc_last_stats.body_bytes, ml);
    return 0;
}
