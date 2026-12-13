/* gbacc.c - see gbacc.h. Single translation unit, plain C99, no dependencies beyond libc. */
#include "gbacc.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef GBACC_NO_SJLJ
#include <setjmp.h>
#endif

gbacc_stats gbacc_last_stats;

/* ------------------------------------------------------------------ utilities */
static char* g_err; static size_t g_errlen;
static const char* g_curfile = "?"; static int g_curline;
static void fatal(const char* fmt, ...) {
    va_list ap; va_start(ap, fmt);
    char msg[400]; vsnprintf(msg, sizeof msg, fmt, ap); va_end(ap);
    if (g_err) snprintf(g_err, g_errlen, "%s:%d: %s", g_curfile, g_curline, msg);
    else fprintf(stderr, "gbacc: %s:%d: %s\n", g_curfile, g_curline, msg);
    extern void gbacc_abort(void); gbacc_abort();
}

typedef struct { uint8_t* p; size_t n, cap; } Buf;
static void bgrow(Buf* b, size_t need) {
    if (b->n + need <= b->cap) return;
    size_t c = b->cap ? b->cap : 256; while (c < b->n + need) c *= 2;
    b->p = (uint8_t*)realloc(b->p, c); if (!b->p) { fprintf(stderr, "gbacc: out of memory\n"); exit(1); }
    b->cap = c;
}
static void bput(Buf* b, int v) { bgrow(b, 1); b->p[b->n++] = (uint8_t)v; }
static void bwrite(Buf* b, const void* d, size_t n) { bgrow(b, n); memcpy(b->p + b->n, d, n); b->n += n; }
static void uleb(Buf* b, uint64_t v) { do { int c = v & 0x7f; v >>= 7; if (v) c |= 0x80; bput(b, c); } while (v); }
static void sleb(Buf* b, int64_t v) {
    for (;;) { int c = v & 0x7f; v >>= 7;
        if ((v == 0 && !(c & 0x40)) || (v == -1 && (c & 0x40))) { bput(b, c); return; }
        bput(b, c | 0x80); }
}
static void uleb5(Buf* b, uint32_t v) { for (int i = 0; i < 5; i++) bput(b, ((v >> (7 * i)) & 0x7f) | (i < 4 ? 0x80 : 0)); }
static void patch5(uint8_t* p, uint32_t v) { for (int i = 0; i < 5; i++) p[i] = ((v >> (7 * i)) & 0x7f) | (i < 4 ? 0x80 : 0); }

/* arena: function-scope allocations are released together */
typedef struct Chunk { struct Chunk* next; } Chunk;
typedef struct { Chunk* head; char* cur; char* end; } Arena;
static void* aalloc(Arena* a, size_t n) {
    n = (n + 7) & ~(size_t)7;
    if (a->cur + n > a->end) {
        size_t sz = n + sizeof(Chunk) > (1u << 20) ? n + sizeof(Chunk) : (1u << 20);
        Chunk* c = (Chunk*)malloc(sz); if (!c) { fprintf(stderr, "gbacc: out of memory\n"); exit(1); }
        c->next = a->head; a->head = c; a->cur = (char*)(c + 1); a->end = (char*)c + sz;
    }
    void* r = a->cur; a->cur += n; memset(r, 0, n); return r;
}
static void arena_free(Arena* a) { while (a->head) { Chunk* n = a->head->next; free(a->head); a->head = n; } a->cur = a->end = 0; }
static Arena GA, FA; /* global (types, symbols), function */

/* ------------------------------------------------------------------ types */
enum { T_VOID, T_BOOL, T_CHAR, T_SHORT, T_INT, T_LONG, T_LLONG, T_PTR, T_ARRAY, T_STRUCT, T_FUNC };
typedef struct Type Type;
typedef struct Member { struct Ident* name; Type* ty; int off; struct Member* next; } Member;
typedef struct Param { Type* ty; struct Param* next; } Param;
struct Type {
    int kind, size, align, uns;
    Type* base; int len;           /* ptr/array element */
    Member* members; int is_union; /* struct */
    Type* ret; Param* params; int nparams; int variadic; int complete;
    int tyid;                      /* function-type interning */
};
static Type ty_void = {T_VOID, 1, 1}, ty_bool = {T_BOOL, 1, 1, 1}, ty_char = {T_CHAR, 1, 1}, ty_uchar = {T_CHAR, 1, 1, 1},
    ty_short = {T_SHORT, 2, 2}, ty_ushort = {T_SHORT, 2, 2, 1}, ty_int = {T_INT, 4, 4}, ty_uint = {T_INT, 4, 4, 1},
    ty_long = {T_LONG, 4, 4}, ty_ulong = {T_LONG, 4, 4, 1}, ty_llong = {T_LLONG, 8, 8}, ty_ullong = {T_LLONG, 8, 8, 1};
static Type* new_type(int kind, int size, int align) { Type* t = aalloc(&GA, sizeof *t); t->kind = kind; t->size = size; t->align = align; t->complete = 1; return t; }
static Type* ptr_to(Type* b) { Type* t = new_type(T_PTR, 4, 4); t->base = b; t->uns = 1; return t; }
static Type* array_of(Type* b, int n) { Type* t = new_type(T_ARRAY, b->size * (n < 0 ? 0 : n), b->align); t->base = b; t->len = n; t->complete = n >= 0; return t; }
static int is_int(Type* t) { return t->kind >= T_BOOL && t->kind <= T_LLONG; }
static int is_ptr(Type* t) { return t->kind == T_PTR; }
static int is_scalar(Type* t) { return is_int(t) || is_ptr(t); }
static int is64(Type* t) { return t->kind == T_LLONG; }
static int wt(Type* t) { return is64(t) ? 0x7e : 0x7f; } /* wasm value type of a scalar */

/* ------------------------------------------------------------------ identifiers and symbols */
typedef struct Sym Sym;
typedef struct Ident { struct Ident* next; char* name; unsigned hash; int len;
    Sym* sym; struct { Type* t; } tag; Type* tagty; uint64_t addr; int has_addr; int label; int label_epoch; int gid1; } Ident;
enum { S_LOCAL, S_GLOBAL, S_FUNC, S_TYPEDEF, S_CONST };
struct Sym { int kind; Ident* id; Type* ty; Sym* shadow; int local; int fid; int is_static, defined, used;
    int64_t cval; struct Node* inline_body; int is_inline; int defidx1; };
#define HSZ 16384
static Ident* idtab[HSZ];
static Ident* intern(const char* s, int len) {
    unsigned h = 2166136261u; for (int i = 0; i < len; i++) h = (h ^ (unsigned char)s[i]) * 16777619u;
    for (Ident* i = idtab[h % HSZ]; i; i = i->next) if (i->hash == h && i->len == len && !memcmp(i->name, s, len)) return i;
    Ident* i = aalloc(&GA, sizeof *i); i->name = aalloc(&GA, len + 1); memcpy(i->name, s, len); i->hash = h; i->len = len;
    i->next = idtab[h % HSZ]; idtab[h % HSZ] = i; return i;
}

/* ------------------------------------------------------------------ lexer */
enum { TK_EOF, TK_ID, TK_NUM, TK_STR, TK_P };
enum { P_SHL = 256, P_SHR, P_LE, P_GE, P_EQ, P_NE, P_AND, P_OR, P_INC, P_DEC, P_ARROW, P_ELLIPSIS,
       P_ADDA, P_SUBA, P_MULA, P_DIVA, P_MODA, P_ANDA, P_ORA, P_XORA, P_SHLA, P_SHRA };
typedef struct { int kind; int p; Ident* id; uint64_t val; int is_u, is_ll; int line; const char* file; } Tok;
static const gbacc_source* g_srcs; static int g_nsrc, g_si; static const char *g_c, *g_e;
static Tok g_la[4]; static int g_nla;
static void src_open(void) { g_curfile = g_srcs[g_si].name; g_c = g_srcs[g_si].text; g_e = g_c + g_srcs[g_si].len; g_curline = 1; }
static int g_atbol = 1;
static Tok lex(void) {
    Tok t; memset(&t, 0, sizeof t);
    for (;;) {
        if (g_c >= g_e) { if (g_si + 1 < g_nsrc) { g_si++; src_open(); g_atbol = 1; continue; } t.kind = TK_EOF; t.line = g_curline; t.file = g_curfile; return t; }
        char c = *g_c;
        if (c == '\n') { g_curline++; g_c++; g_atbol = 1; continue; }
        if (c == ' ' || c == '\t' || c == '\r' || c == '\f') { g_c++; continue; }
        if (c == '/' && g_c + 1 < g_e && g_c[1] == '/') { while (g_c < g_e && *g_c != '\n') g_c++; continue; }
        if (c == '/' && g_c + 1 < g_e && g_c[1] == '*') {
            g_c += 2; while (g_c + 1 < g_e && !(g_c[0] == '*' && g_c[1] == '/')) { if (*g_c == '\n') g_curline++; g_c++; }
            g_c += 2; continue; }
        if (c == '#' && g_atbol) { /* preprocessor line: ignored, except that #if...__cplusplus blocks are skipped */
            const char* ls = g_c;
            while (g_c < g_e && *g_c != '\n') { if (*g_c == '\\' && g_c + 1 < g_e && g_c[1] == '\n') { g_curline++; g_c++; } g_c++; }
            size_t ll = (size_t)(g_c - ls);
            int is_if = ll > 3 && !memcmp(ls, "#if", 3);
            int cxx = 0; for (size_t k = 0; is_if && k + 11 <= ll; k++) if (!memcmp(ls + k, "__cplusplus", 11)) cxx = 1;
            if (cxx) { int depth = 1;
                while (g_c < g_e && depth > 0) { /* skip lines */
                    if (*g_c == '\n') { g_curline++; g_c++; }
                    const char* l2 = g_c; while (g_c < g_e && *g_c != '\n') g_c++;
                    if (g_c - l2 >= 3 && !memcmp(l2, "#if", 3)) depth++; else if (g_c - l2 >= 6 && !memcmp(l2, "#endif", 6)) depth--; }
            }
            continue; }
        g_atbol = 0; break;
    }
    char c = *g_c; t.line = g_curline; t.file = g_curfile;
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_') {
        const char* s = g_c; while (g_c < g_e && ((*g_c >= 'a' && *g_c <= 'z') || (*g_c >= 'A' && *g_c <= 'Z') || *g_c == '_' || (*g_c >= '0' && *g_c <= '9'))) g_c++;
        t.kind = TK_ID; t.id = intern(s, (int)(g_c - s)); return t; }
    if ((c >= '0' && c <= '9')) {
        uint64_t v = 0; int base = 10;
        if (c == '0' && g_c + 1 < g_e && (g_c[1] == 'x' || g_c[1] == 'X')) { base = 16; g_c += 2; }
        else if (c == '0') base = 8;
        for (;; g_c++) { int d; char ch = g_c < g_e ? *g_c : 0;
            if (ch >= '0' && ch <= '9') d = ch - '0'; else if (base == 16 && ch >= 'a' && ch <= 'f') d = ch - 'a' + 10; else if (base == 16 && ch >= 'A' && ch <= 'F') d = ch - 'A' + 10; else break;
            v = v * base + d; }
        for (;; g_c++) { char ch = g_c < g_e ? *g_c : 0; if (ch == 'u' || ch == 'U') t.is_u = 1; else if (ch == 'l' || ch == 'L') t.is_ll++; else break; }
        t.kind = TK_NUM; t.val = v; t.p = base; return t; }
    if (c == '\'') {
        g_c++; int v = (unsigned char)*g_c++;
        if (v == '\\') { int e = *g_c++; v = e == 'n' ? 10 : e == 't' ? 9 : e == 'r' ? 13 : e == '0' ? 0 : e; }
        if (*g_c != '\'') fatal("bad character literal"); g_c++;
        t.kind = TK_NUM; t.val = (uint64_t)v; t.p = 10; return t; }
    if (c == '"') { g_c++; while (g_c < g_e && *g_c != '"') { if (*g_c == '\\') g_c++; g_c++; } g_c++; t.kind = TK_STR; return t; }
    static const struct { const char* s; int p; } ops[] = { {"<<=", P_SHLA}, {">>=", P_SHRA}, {"...", P_ELLIPSIS}, {"->", P_ARROW}, {"++", P_INC}, {"--", P_DEC},
        {"<<", P_SHL}, {">>", P_SHR}, {"<=", P_LE}, {">=", P_GE}, {"==", P_EQ}, {"!=", P_NE}, {"&&", P_AND}, {"||", P_OR},
        {"+=", P_ADDA}, {"-=", P_SUBA}, {"*=", P_MULA}, {"/=", P_DIVA}, {"%=", P_MODA}, {"&=", P_ANDA}, {"|=", P_ORA}, {"^=", P_XORA} };
    for (unsigned i = 0; i < sizeof ops / sizeof *ops; i++) { size_t n = strlen(ops[i].s);
        if ((size_t)(g_e - g_c) >= n && !memcmp(g_c, ops[i].s, n)) { g_c += n; t.kind = TK_P; t.p = ops[i].p; return t; } }
    g_c++; t.kind = TK_P; t.p = (unsigned char)c; return t;
}
static Tok* peek(int n) { while (g_nla <= n) g_la[g_nla++] = lex(); return &g_la[n]; }
static Tok next(void) { Tok t = *peek(0); memmove(g_la, g_la + 1, (--g_nla) * sizeof(Tok)); g_curline = t.line; return t; }
#define CUR (*peek(0))
static int is_p(int p) { return CUR.kind == TK_P && CUR.p == p; }
static int eat_p(int p) { if (is_p(p)) { next(); return 1; } return 0; }
static void expect_p(int p) { if (!eat_p(p)) { g_curline = CUR.line; fatal("expected '%c' (token %d)", p < 256 ? p : '?', CUR.p); } }
static int is_id(const char* s) { return CUR.kind == TK_ID && !strcmp(CUR.id->name, s); }
static int eat_id(const char* s) { if (is_id(s)) { next(); return 1; } return 0; }

/* ------------------------------------------------------------------ AST */
enum { N_NUM, N_LOCAL, N_GLOBAL, N_FUNC, N_DEREF, N_ADDR, N_MEMBER, N_BIN, N_NEG, N_BNOT, N_LNOT, N_ASSIGN, N_INCDEC, N_COND, N_CALL, N_CAST, N_LAND, N_LOR, N_COMMA,
       /* statements */
       N_EXPR, N_IF, N_FOR, N_WHILE, N_DO, N_RETURN, N_BLOCK, N_GOTO, N_LABEL, N_SWITCH, N_CASE, N_DEFAULT, N_BREAK, N_CONTINUE, N_NULL };
enum { OP_ADD = 1, OP_SUB, OP_MUL, OP_DIV, OP_MOD, OP_AND, OP_OR, OP_XOR, OP_SHL, OP_SHR, OP_EQ, OP_NE, OP_LT, OP_LE, OP_GT, OP_GE };
typedef struct Node Node;
struct Node { int k; Type* ty; Node *a, *b, *c, *d, *next; Sym* sym; int64_t val; int op; int line; Type* cty; int flag; Ident* label; };
static Node* nn(int k, Type* ty) { Node* n = aalloc(&FA, sizeof *n); n->k = k; n->ty = ty; n->line = g_curline; return n; }

/* ------------------------------------------------------------------ scopes */
typedef struct Scope { Sym** syms; int n, cap; struct Scope* up; Ident** tags; int nt, capt; } Scope;
static Scope* g_scope; /* NULL at file scope */
static Sym* new_sym(int kind, Ident* id, Type* ty) { Sym* s = aalloc(g_scope ? &FA : &GA, sizeof *s); s->kind = kind; s->id = id; s->ty = ty; return s; }
static void bind(Sym* s) {
    s->shadow = s->id->sym; s->id->sym = s;
    if (g_scope) { if (g_scope->n == g_scope->cap) { int c = g_scope->cap ? g_scope->cap * 2 : 8; Sym** ns = aalloc(&FA, c * sizeof(Sym*)); if (g_scope->n) memcpy(ns, g_scope->syms, g_scope->n * sizeof(Sym*)); g_scope->syms = ns; g_scope->cap = c; }
        g_scope->syms[g_scope->n++] = s; }
}
/* local slots: wasm locals; reused per type after a scope ends */
static Buf g_localtypes; static int g_nparams;
static int* g_freelist[2]; static int g_nfree[2], g_capfree[2]; /* per type: 0=i32 1=i64 */
static int alloc_local(int vt) {
    int k = vt == 0x7e; if (g_nfree[k]) return g_freelist[k][--g_nfree[k]];
    bput(&g_localtypes, vt); return g_nparams + (int)g_localtypes.n - 1;
}
static void release_local(int idx, int vt) {
    int k = vt == 0x7e; if (g_nfree[k] == g_capfree[k]) { g_capfree[k] = g_capfree[k] ? g_capfree[k] * 2 : 64; g_freelist[k] = realloc(g_freelist[k], g_capfree[k] * sizeof(int)); }
    g_freelist[k][g_nfree[k]++] = idx;
}
static void push_scope(void) { Scope* s = aalloc(&FA, sizeof *s); s->up = g_scope; g_scope = s; }
static void pop_scope(void) {
    Scope* s = g_scope;
    for (int i = s->n - 1; i >= 0; i--) { Sym* y = s->syms[i]; y->id->sym = y->shadow; if (y->kind == S_LOCAL) release_local(y->local, wt(y->ty)); }
    for (int i = 0; i < s->nt; i++) s->tags[i]->tagty = (Type*)s->tags[i]->tag.t;
    g_scope = s->up;
}

/* ------------------------------------------------------------------ constant folding / typing helpers */
static Type* int_promote(Type* t) { if (is_int(t) && t->size < 4) return &ty_int; if (t->kind == T_BOOL) return &ty_int; return t; }
static Type* common_type(Type* a, Type* b) {
    a = int_promote(a); b = int_promote(b);
    if (is64(a) || is64(b)) { if ((is64(a) && a->uns) || (is64(b) && b->uns)) return &ty_ullong; return &ty_llong; }
    if (a->uns || b->uns) return &ty_uint; return &ty_int;
}
static int64_t trunc_to(int64_t v, Type* t) {
    switch (t->size) {
    case 1: return t->kind == T_BOOL ? (v != 0) : t->uns ? (int64_t)(uint8_t)v : (int64_t)(int8_t)v;
    case 2: return t->uns ? (int64_t)(uint16_t)v : (int64_t)(int16_t)v;
    case 4: return t->uns || is_ptr(t) ? (int64_t)(uint32_t)v : (int64_t)(int32_t)v;
    default: return v; }
}
static Node* new_num(int64_t v, Type* t) { Node* n = nn(N_NUM, t); n->val = trunc_to(v, t); return n; }
static Node* cast_to(Node* e, Type* t) {
    if (e->ty == t) return e;
    if (t->kind == T_VOID) { Node* n = nn(N_CAST, t); n->a = e; return n; }
    if (!is_scalar(t)) fatal("cast to non-scalar type");
    if (e->ty->kind == T_ARRAY || e->ty->kind == T_FUNC) fatal("internal: array not decayed");
    if (!is_scalar(e->ty)) fatal("cast of non-scalar value");
    if (e->k == N_NUM) {
        int64_t v = e->val; /* sign: e->val holds value truncated to its type */
        return new_num(t->kind == T_BOOL ? v != 0 : v, t); }
    if (wt(e->ty) == wt(t) && e->ty->size == t->size && e->ty->uns == t->uns && e->ty->kind != T_BOOL && t->kind != T_BOOL) { Node* n = nn(N_CAST, t); n->a = e; n->flag = 1; return n; }
    Node* n = nn(N_CAST, t); n->a = e; return n;
}
static Node* decay(Node* e) {
    if (e->ty->kind == T_ARRAY) { Node* n = nn(N_ADDR, ptr_to(e->ty->base)); n->a = e; return n; }
    if (e->ty->kind == T_FUNC) { Node* n = nn(N_ADDR, ptr_to(e->ty)); n->a = e; return n; }
    return e;
}
static Node* rv(Node* e) { return decay(e); }
static int is_lvalue(Node* e) { return e->k == N_LOCAL || e->k == N_GLOBAL || e->k == N_DEREF || e->k == N_MEMBER; }

static int64_t fold(int op, int64_t a, int64_t b, Type* t) {
    uint64_t ua = (uint64_t)a, ub = (uint64_t)b;
    if (t->size == 4) { ua = (uint32_t)a; ub = (uint32_t)b; }
    switch (op) {
    case OP_ADD: return a + b; case OP_SUB: return a - b; case OP_MUL: return (int64_t)(ua * ub);
    case OP_DIV: return t->uns ? (int64_t)(ua / ub) : a / b; case OP_MOD: return t->uns ? (int64_t)(ua % ub) : a % b;
    case OP_AND: return a & b; case OP_OR: return a | b; case OP_XOR: return a ^ b;
    case OP_SHL: return (int64_t)(ua << (ub & (t->size * 8 - 1)));
    case OP_SHR: return t->uns ? (int64_t)(ua >> (ub & (t->size * 8 - 1))) : a >> (ub & (t->size * 8 - 1));
    case OP_EQ: return a == b; case OP_NE: return a != b;
    case OP_LT: return t->uns ? ua < ub : a < b; case OP_LE: return t->uns ? ua <= ub : a <= b;
    case OP_GT: return t->uns ? ua > ub : a > b; case OP_GE: return t->uns ? ua >= ub : a >= b; }
    return 0;
}
static Node* new_bin(int op, Node* a, Node* b) {
    a = rv(a); b = rv(b);
    if (op == OP_SHL || op == OP_SHR) {
        if (!is_int(a->ty) || !is_int(b->ty)) fatal("shift of non-integer");
        Type* t = int_promote(a->ty); a = cast_to(a, t); b = cast_to(b, is64(t) ? &ty_ullong : &ty_uint);
        if (a->k == N_NUM && b->k == N_NUM) return new_num(fold(op, a->val, b->val, t), t);
        Node* n = nn(N_BIN, t); n->op = op; n->a = a; n->b = b; n->cty = t; return n; }
    int cmp = op >= OP_EQ;
    if (is_ptr(a->ty) || is_ptr(b->ty)) {
        if (cmp) { Node* n = nn(N_BIN, &ty_int); n->op = op; n->cty = &ty_uint; n->a = cast_to(a, &ty_uint); n->b = cast_to(b, &ty_uint); return n; }
        if (op == OP_ADD || op == OP_SUB) {
            if (is_ptr(a->ty) && is_ptr(b->ty)) { /* difference */
                int sz = a->ty->base->size ? a->ty->base->size : 1;
                Node* d = nn(N_BIN, &ty_int); d->op = OP_SUB; d->cty = &ty_uint; d->a = cast_to(a, &ty_uint); d->b = cast_to(b, &ty_uint);
                Node* q = nn(N_BIN, &ty_int); q->op = OP_DIV; q->cty = &ty_int; q->a = d; q->b = new_num(sz, &ty_int); return q; }
            if (op == OP_ADD && is_ptr(b->ty)) { Node* t = a; a = b; b = t; }
            if (!is_ptr(a->ty) || !is_int(b->ty)) fatal("bad pointer arithmetic");
            int sz = a->ty->base->size ? a->ty->base->size : 1;
            b = cast_to(b, &ty_int);
            Node* sc = b->k == N_NUM ? new_num(b->val * sz, &ty_int) : (sz == 1 ? b : new_bin(OP_MUL, b, new_num(sz, &ty_int)));
            Node* n = nn(N_BIN, a->ty); n->op = op; n->cty = &ty_uint; n->a = cast_to(a, &ty_uint); n->b = cast_to(sc, &ty_uint);
            n->a->ty = &ty_uint; return n; }
        fatal("bad pointer operation");
    }
    if (!is_int(a->ty) || !is_int(b->ty)) fatal("arithmetic on non-integer");
    Type* t = common_type(a->ty, b->ty); a = cast_to(a, t); b = cast_to(b, t);
    if (a->k == N_NUM && b->k == N_NUM && !((op == OP_DIV || op == OP_MOD) && b->val == 0))
        return new_num(fold(op, a->val, b->val, t), cmp ? &ty_int : t);
    Node* n = nn(N_BIN, cmp ? &ty_int : t); n->op = op; n->a = a; n->b = b; n->cty = t; return n;
}
static Node* new_ptr_add_scaled(Node* p, Node* i) { return new_bin(OP_ADD, p, i); }
static Node* new_deref(Node* p) {
    p = rv(p);
    if (!is_ptr(p->ty)) fatal("dereference of non-pointer");
    Node* n = nn(N_DEREF, p->ty->base); n->a = p;
    if (n->ty->kind == T_VOID) fatal("dereference of void pointer");
    return n;
}
static Node* new_member(Node* s, Member* m) { Node* n = nn(N_MEMBER, m->ty); n->a = s; n->val = m->off; return n; }

/* constant expression evaluator for declarations / case labels */
static int64_t const_eval(Node* e) {
    switch (e->k) { case N_NUM: return e->val;
    case N_CAST: return trunc_to(const_eval(e->a), e->ty);
    case N_COND: return const_eval(e->a) ? const_eval(e->b) : const_eval(e->c);
    case N_LNOT: return !const_eval(e->a); case N_NEG: return trunc_to(-const_eval(e->a), e->ty); case N_BNOT: return trunc_to(~const_eval(e->a), e->ty);
    default: fatal("constant expression expected"); } return 0;
}

/* ------------------------------------------------------------------ parser: types and declarations */
static Type* parse_declspec(int* is_typedef, int* is_static, int* is_extern, int* is_inline);
static Type* parse_declarator(Type* base, Ident** name);
static Node* parse_expr(void); static Node* parse_assign(void); static Node* parse_cond(void); static Node* parse_stmt(void); static Node* parse_cast(void);

static int is_typename_start(void) {
    if (CUR.kind != TK_ID) return 0;
    static const char* kw[] = {"void", "char", "short", "int", "long", "signed", "unsigned", "_Bool", "struct", "union", "enum", "const", "volatile", "static", "extern", "inline", "register", "typedef", "__inline", "__inline__", "_Thread_local", "thread_local", 0};
    for (int i = 0; kw[i]; i++) if (!strcmp(CUR.id->name, kw[i])) return 1;
    return CUR.id->sym && CUR.id->sym->kind == S_TYPEDEF;
}
static void skip_attribute(int* musttail) {
    while (is_id("__attribute__") || is_id("__attribute") || is_id("__extension__") || is_id("__restrict") || is_id("restrict") || is_id("__restrict__")) {
        int attr = is_id("__attribute__") || is_id("__attribute"); next();
        if (attr && is_p('(')) { int depth = 0;
            do { if (is_p('(')) depth++; else if (is_p(')')) depth--; else if (CUR.kind == TK_ID && !strcmp(CUR.id->name, "musttail") && musttail) *musttail = 1;
                 if (CUR.kind == TK_EOF) fatal("eof in attribute"); next(); } while (depth > 0); }
    }
}
static Type* find_tag(Ident* id) { return id->tagty; }
static void set_tag(Ident* id, Type* t) {
    if (g_scope) { Scope* s = g_scope; if (s->nt == s->capt) { int c = s->capt ? s->capt * 2 : 4; Ident** nt = aalloc(&FA, c * sizeof(Ident*)); if (s->nt) memcpy(nt, s->tags, s->nt * sizeof(Ident*)); s->tags = nt; s->capt = c; }
        s->tags[s->nt++] = id; id->tag.t = id->tagty; }
    id->tagty = t;
}
static Type* parse_struct(int is_union) {
    Ident* tag = 0; skip_attribute(0);
    if (CUR.kind == TK_ID) tag = next().id;
    Type* t = 0;
    if (tag && !is_p('{')) { t = find_tag(tag); if (t) return t; }
    if (tag && is_p('{')) { t = find_tag(tag); if (t && t->complete) t = 0; }
    if (!t) { t = aalloc(&GA, sizeof *t); t->kind = T_STRUCT; t->align = 1; t->is_union = is_union; if (tag) set_tag(tag, t); }
    if (!eat_p('{')) return t;
    int off = 0, align = 1; Member** tail = &t->members;
    while (!eat_p('}')) {
        int a, b, c, d; Type* base = parse_declspec(&a, &b, &c, &d);
        do { Ident* name = 0; Type* mt = parse_declarator(base, &name);
            if (!name) fatal("anonymous struct members unsupported");
            if (is_p(':')) fatal("bit-fields unsupported");
            Member* m = aalloc(&GA, sizeof *m); m->name = name; m->ty = mt;
            if (mt->align > align) align = mt->align;
            if (is_union) { m->off = 0; if (mt->size > off) off = mt->size; }
            else { off = (off + mt->align - 1) & ~(mt->align - 1); m->off = off; off += mt->size; }
            *tail = m; tail = &m->next; } while (eat_p(','));
        expect_p(';');
    }
    t->align = align; t->size = (off + align - 1) & ~(align - 1); t->complete = 1;
    return t;
}
static Type* parse_declspec(int* is_typedef, int* is_static, int* is_extern, int* is_inline) {
    *is_typedef = *is_static = *is_extern = *is_inline = 0;
    int nvoid = 0, nchar = 0, nshort = 0, nint = 0, nlong = 0, nsigned = 0, nunsigned = 0, nbool = 0; Type* other = 0; int any = 0;
    for (;;) {
        skip_attribute(0);
        if (CUR.kind != TK_ID) break;
        const char* s = CUR.id->name;
        if (!strcmp(s, "typedef")) *is_typedef = 1; else if (!strcmp(s, "static")) *is_static = 1; else if (!strcmp(s, "extern")) *is_extern = 1;
        else if (!strcmp(s, "inline") || !strcmp(s, "__inline") || !strcmp(s, "__inline__")) *is_inline = 1;
        else if (!strcmp(s, "const") || !strcmp(s, "volatile") || !strcmp(s, "register") || !strcmp(s, "_Thread_local") || !strcmp(s, "thread_local") || !strcmp(s, "__const")) ;
        else if (!strcmp(s, "void")) nvoid++; else if (!strcmp(s, "char")) nchar++; else if (!strcmp(s, "short")) nshort++;
        else if (!strcmp(s, "int")) nint++; else if (!strcmp(s, "long")) nlong++; else if (!strcmp(s, "signed")) nsigned++;
        else if (!strcmp(s, "unsigned")) nunsigned++; else if (!strcmp(s, "_Bool")) nbool++;
        else if (!strcmp(s, "float") || !strcmp(s, "double")) fatal("floating point is not supported");
        else if (!strcmp(s, "struct") || !strcmp(s, "union")) { int u = s[0] == 'u'; next(); other = parse_struct(u); any = 1; continue; }
        else if (!strcmp(s, "enum")) fatal("enum is not supported");
        else if (CUR.id->sym && CUR.id->sym->kind == S_TYPEDEF && !other && !(nvoid + nchar + nshort + nint + nlong + nsigned + nunsigned + nbool)) { other = CUR.id->sym->ty; }
        else break;
        next(); any = 1;
    }
    if (other) return other;
    if (!any) fatal("type expected near '%s'", CUR.kind == TK_ID ? CUR.id->name : "?");
    if (nvoid) return &ty_void; if (nbool) return &ty_bool;
    if (nchar) return nunsigned ? &ty_uchar : &ty_char;
    if (nshort) return nunsigned ? &ty_ushort : &ty_short;
    if (nlong >= 2) return nunsigned ? &ty_ullong : &ty_llong;
    if (nlong) return nunsigned ? &ty_ulong : &ty_long;
    return nunsigned ? &ty_uint : &ty_int;
}
static Type* parse_params(Type* ret) {
    Type* f = new_type(T_FUNC, 1, 1); f->ret = ret; Param** tail = &f->params;
    if (is_id("void") && peek(1)->kind == TK_P && peek(1)->p == ')') { next(); }
    else if (!is_p(')')) {
        for (;;) {
            if (eat_p(P_ELLIPSIS)) { f->variadic = 1; break; }
            int a, b, c, d; Type* base = parse_declspec(&a, &b, &c, &d); Ident* name = 0;
            Type* pt = parse_declarator(base, &name);
            if (pt->kind == T_ARRAY) pt = ptr_to(pt->base); else if (pt->kind == T_FUNC) pt = ptr_to(pt);
            Param* p = aalloc(&GA, sizeof *p); p->ty = pt; *tail = p; tail = &p->next; f->nparams++;
            /* remember names for definitions */
            extern Ident* g_pnames[64]; if (f->nparams <= 64) g_pnames[f->nparams - 1] = name;
            if (!eat_p(',')) break;
        }
    }
    expect_p(')'); return f;
}
Ident* g_pnames[64]; static int g_pnames_valid;
static Type* type_suffix(Type* base) {
    if (eat_p('(')) { Ident* saved[64]; memcpy(saved, g_pnames, sizeof saved); Type* f = parse_params(base); (void)saved; g_pnames_valid = 1; return f; }
    if (eat_p('[')) {
        int len = -1;
        if (!is_p(']')) { Node* e = parse_cond(); len = (int)const_eval(e); }
        expect_p(']'); Type* inner = type_suffix(base); return array_of(inner, len); }
    return base;
}
static Type* parse_declarator(Type* base, Ident** name) {
    while (eat_p('*')) { base = ptr_to(base); for (;;) { skip_attribute(0); if (eat_id("const") || eat_id("volatile") || eat_id("__restrict") || eat_id("restrict")) continue; break; } }
    skip_attribute(0);
    if (is_p('(') && !(peek(1)->kind == TK_ID && (peek(1)->id->sym && peek(1)->id->sym->kind == S_TYPEDEF)) &&
        (peek(1)->kind == TK_P && (peek(1)->p == '*' || peek(1)->p == '('))) {
        next(); Type* ph = aalloc(&GA, sizeof *ph); Type* inner = parse_declarator(ph, name); expect_p(')');
        Type* outer = type_suffix(base); *ph = *outer; return inner; }
    *name = 0;
    if (CUR.kind == TK_ID && !is_typename_start()) *name = next().id;
    else if (CUR.kind == TK_ID && CUR.id->sym && CUR.id->sym->kind == S_TYPEDEF && !(peek(1)->kind == TK_P && (peek(1)->p == ')' || peek(1)->p == ','))) { /* redeclaring a typedef name */ *name = next().id; }
    Type* t = type_suffix(base); skip_attribute(0); return t;
}
static Type* parse_typename(void) {
    int a, b, c, d; Type* base = parse_declspec(&a, &b, &c, &d); Ident* nm; return parse_declarator(base, &nm);
}

/* ------------------------------------------------------------------ parser: expressions */
static Sym* lookup(Ident* id) { return id->sym; }
static Node* parse_primary(void) {
    Tok t = CUR;
    if (t.kind == TK_NUM) { next(); Type* ty;
        int dec = t.p == 10; uint64_t v = t.val;
        if (t.is_ll >= 2 || (!(t.is_ll) && 0)) ty = t.is_u ? &ty_ullong : &ty_llong;
        else if (t.is_u) ty = v > 0xffffffffull ? &ty_ullong : &ty_uint;
        else if (v <= 0x7fffffffull) ty = &ty_int;
        else if (!dec && v <= 0xffffffffull) ty = &ty_uint;
        else ty = v > 0x7fffffffffffffffull ? &ty_ullong : &ty_llong;
        if (t.is_ll == 1 && ty->size == 4) ty = t.is_u ? &ty_ulong : (ty == &ty_uint ? &ty_ulong : &ty_long);
        Node* n = nn(N_NUM, ty); n->val = trunc_to((int64_t)v, ty); return n; }
    if (t.kind == TK_STR) fatal("string literals are not supported");
    if (t.kind == TK_ID) {
        next(); Sym* s = lookup(t.id);
        if (!s) fatal("undeclared identifier '%s'", t.id->name);
        switch (s->kind) {
        case S_LOCAL: { Node* n = nn(N_LOCAL, s->ty); n->sym = s; return n; }
        case S_GLOBAL: { Node* n = nn(N_GLOBAL, s->ty); n->sym = s; return n; }
        case S_FUNC: { Node* n = nn(N_FUNC, s->ty); n->sym = s; return n; }
        case S_CONST: return new_num(s->cval, &ty_int);
        default: fatal("'%s' is a type", t.id->name); } }
    if (eat_p('(')) { Node* e = parse_expr(); expect_p(')'); return e; }
    fatal("unexpected token in expression (kind %d p %d)", t.kind, t.p); return 0;
}
static Member* find_member(Type* st, Ident* id) {
    for (Member* m = st->members; m; m = m->next) if (m->name == id) return m;
    fatal("no member '%s'", id->name); return 0;
}
static Node* parse_postfix(void) {
    Node* e = parse_primary();
    for (;;) {
        if (eat_p('[')) { Node* i = parse_expr(); expect_p(']'); e = new_deref(new_ptr_add_scaled(e, i)); }
        else if (eat_p('(')) {
            Node* callee = e; Type* ft;
            if (callee->k == N_FUNC) ft = callee->ty; else { callee = rv(callee); if (!is_ptr(callee->ty) || callee->ty->base->kind != T_FUNC) fatal("call of non-function"); ft = callee->ty->base; }
            Node* call = nn(N_CALL, ft->ret); call->a = callee; call->cty = ft;
            Node** tail = &call->b; Param* p = ft->params; int n = 0;
            if (!is_p(')')) do { Node* a = rv(parse_assign());
                if (p) { a = cast_to(a, p->ty); p = p->next; } else if (!ft->variadic) fatal("too many arguments"); else fatal("variadic calls unsupported");
                *tail = a; tail = &a->next; n++; } while (eat_p(','));
            if (n != ft->nparams) fatal("wrong number of arguments (%d, expected %d)", n, ft->nparams);
            expect_p(')'); call->val = n; if (callee->k == N_FUNC) callee->sym->used = 1; e = call; }
        else if (is_p('.') || is_p(P_ARROW)) {
            int arrow = next().p == P_ARROW; Ident* id = next().id;
            if (arrow) e = new_deref(e);
            if (e->ty->kind != T_STRUCT) fatal("member access on non-struct");
            e = new_member(e, find_member(e->ty, id)); }
        else if (is_p(P_INC) || is_p(P_DEC)) {
            int inc = next().p == P_INC; if (!is_lvalue(e) || !is_scalar(e->ty)) fatal("bad ++/--");
            Node* n = nn(N_INCDEC, e->ty); n->a = e; n->val = inc ? 1 : -1; n->flag = 1; /* post */ e = n; }
        else break;
    }
    return e;
}
static Node* make_assign(Node* lhs, Node* rhs, int op) {
    if (!is_lvalue(lhs) || !is_scalar(lhs->ty)) fatal("assignment to non-lvalue or aggregate");
    rhs = rv(rhs);
    Node* n = nn(N_ASSIGN, lhs->ty); n->a = lhs; n->op = op;
    if (!op) { n->b = cast_to(rhs, lhs->ty); return n; }
    if (is_ptr(lhs->ty)) { /* p += i : scaled */
        if (op != OP_ADD && op != OP_SUB) fatal("bad pointer compound assignment");
        int sz = lhs->ty->base->size ? lhs->ty->base->size : 1; Node* r = cast_to(rhs, &ty_int);
        n->b = cast_to(r->k == N_NUM ? new_num(r->val * sz, &ty_int) : new_bin(OP_MUL, r, new_num(sz, &ty_int)), &ty_uint); n->cty = &ty_uint; return n; }
    if (op == OP_SHL || op == OP_SHR) { Type* t = int_promote(lhs->ty); n->cty = t; n->b = cast_to(rhs, is64(t) ? &ty_ullong : &ty_uint); return n; }
    Type* t = common_type(lhs->ty, rhs->ty); n->cty = t; n->b = cast_to(rhs, t); return n;
}
static Node* parse_unary(void) {
    if (CUR.kind == TK_P) {
        switch (CUR.p) {
        case '+': next(); { Node* e = rv(parse_cast()); if (!is_int(e->ty)) fatal("bad unary +"); return cast_to(e, int_promote(e->ty)); }
        case '-': next(); { Node* e = rv(parse_cast()); if (!is_int(e->ty)) fatal("bad unary -"); e = cast_to(e, int_promote(e->ty));
            if (e->k == N_NUM) return new_num(-e->val, e->ty); Node* n = nn(N_NEG, e->ty); n->a = e; return n; }
        case '~': next(); { Node* e = rv(parse_cast()); if (!is_int(e->ty)) fatal("bad ~"); e = cast_to(e, int_promote(e->ty));
            if (e->k == N_NUM) return new_num(~e->val, e->ty); Node* n = nn(N_BNOT, e->ty); n->a = e; return n; }
        case '!': next(); { Node* e = rv(parse_cast()); if (!is_scalar(e->ty)) fatal("bad !"); if (e->k == N_NUM) return new_num(!e->val, &ty_int); Node* n = nn(N_LNOT, &ty_int); n->a = e; return n; }
        case '*': next(); return new_deref(parse_cast());
        case '&': next(); { Node* e = parse_cast(); if (e->k == N_FUNC) fatal("address of function unsupported");
            if (!is_lvalue(e)) fatal("address of non-lvalue");
            if (e->k == N_LOCAL) fatal("address of a local variable is unsupported (local '%s')", e->sym->id->name);
            Node* n = nn(N_ADDR, ptr_to(e->ty)); n->a = e; return n; }
        case P_INC: case P_DEC: { int inc = next().p == P_INC; Node* e = parse_unary(); if (!is_lvalue(e) || !is_scalar(e->ty)) fatal("bad ++/--");
            Node* n = nn(N_INCDEC, e->ty); n->a = e; n->val = inc ? 1 : -1; return n; }
        }
    }
    if (is_id("sizeof")) { next(); Type* t;
        if (is_p('(') && (peek(1)->kind == TK_ID && ((peek(1)->id->sym && peek(1)->id->sym->kind == S_TYPEDEF) ||
            !strcmp(peek(1)->id->name, "struct") || !strcmp(peek(1)->id->name, "unsigned") || !strcmp(peek(1)->id->name, "int") || !strcmp(peek(1)->id->name, "char") || !strcmp(peek(1)->id->name, "short") || !strcmp(peek(1)->id->name, "long") || !strcmp(peek(1)->id->name, "signed") || !strcmp(peek(1)->id->name, "void") || !strcmp(peek(1)->id->name, "const")))) {
            next(); t = parse_typename(); expect_p(')'); }
        else { Node* e = parse_unary(); t = e->ty; }
        return new_num(t->size, &ty_uint); }
    return parse_postfix();
}
static Node* parse_cast(void) {
    if (is_p('(') && peek(1)->kind == TK_ID && ((peek(1)->id->sym && peek(1)->id->sym->kind == S_TYPEDEF) || (!peek(1)->id->sym && 0) ||
        ({ const char* n = peek(1)->id->name; !strcmp(n, "struct") || !strcmp(n, "unsigned") || !strcmp(n, "int") || !strcmp(n, "char") || !strcmp(n, "short") || !strcmp(n, "long") || !strcmp(n, "signed") || !strcmp(n, "void") || !strcmp(n, "const") || !strcmp(n, "_Bool") || !strcmp(n, "volatile"); }))) {
        next(); Type* t = parse_typename(); expect_p(')');
        Node* e = rv(parse_cast());
        if (t->kind == T_VOID) { Node* n = nn(N_CAST, t); n->a = e; return n; }
        return cast_to(e, t); }
    return parse_unary();
}
static Node* parse_mul(void) { Node* e = parse_cast();
    for (;;) { if (eat_p('*')) e = new_bin(OP_MUL, e, parse_cast()); else if (eat_p('/')) e = new_bin(OP_DIV, e, parse_cast()); else if (eat_p('%')) e = new_bin(OP_MOD, e, parse_cast()); else return e; } }
static Node* parse_add(void) { Node* e = parse_mul();
    for (;;) { if (eat_p('+')) e = new_bin(OP_ADD, e, parse_mul()); else if (eat_p('-')) e = new_bin(OP_SUB, e, parse_mul()); else return e; } }
static Node* parse_shift(void) { Node* e = parse_add();
    for (;;) { if (eat_p(P_SHL)) e = new_bin(OP_SHL, e, parse_add()); else if (eat_p(P_SHR)) e = new_bin(OP_SHR, e, parse_add()); else return e; } }
static Node* parse_rel(void) { Node* e = parse_shift();
    for (;;) { if (eat_p('<')) e = new_bin(OP_LT, e, parse_shift()); else if (eat_p('>')) e = new_bin(OP_GT, e, parse_shift());
        else if (eat_p(P_LE)) e = new_bin(OP_LE, e, parse_shift()); else if (eat_p(P_GE)) e = new_bin(OP_GE, e, parse_shift()); else return e; } }
static Node* parse_eq(void) { Node* e = parse_rel();
    for (;;) { if (eat_p(P_EQ)) e = new_bin(OP_EQ, e, parse_rel()); else if (eat_p(P_NE)) e = new_bin(OP_NE, e, parse_rel()); else return e; } }
static Node* parse_band(void) { Node* e = parse_eq(); while (is_p('&')) { next(); e = new_bin(OP_AND, e, parse_eq()); } return e; }
static Node* parse_bxor(void) { Node* e = parse_band(); while (eat_p('^')) e = new_bin(OP_XOR, e, parse_band()); return e; }
static Node* parse_bor(void) { Node* e = parse_bxor(); while (is_p('|')) { next(); e = new_bin(OP_OR, e, parse_bxor()); } return e; }
static Node* parse_land(void) { Node* e = parse_bor();
    while (eat_p(P_AND)) { Node* r = rv(parse_bor()); e = rv(e);
        if (e->k == N_NUM && r->k == N_NUM) e = new_num(e->val && r->val, &ty_int); else { Node* n = nn(N_LAND, &ty_int); n->a = e; n->b = r; e = n; } }
    return e; }
static Node* parse_lor(void) { Node* e = parse_land();
    while (eat_p(P_OR)) { Node* r = rv(parse_land()); e = rv(e);
        if (e->k == N_NUM && r->k == N_NUM) e = new_num(e->val || r->val, &ty_int); else { Node* n = nn(N_LOR, &ty_int); n->a = e; n->b = r; e = n; } }
    return e; }
static Node* parse_cond(void) {
    Node* c = parse_lor();
    if (!eat_p('?')) return c;
    Node* a = rv(parse_expr()); expect_p(':'); Node* b = rv(parse_cond()); c = rv(c);
    Type* t;
    if (a->ty->kind == T_VOID || b->ty->kind == T_VOID) t = &ty_void;
    else if (is_ptr(a->ty)) t = a->ty; else if (is_ptr(b->ty)) t = b->ty; else t = common_type(a->ty, b->ty);
    if (t->kind != T_VOID) { a = cast_to(a, t); b = cast_to(b, t); }
    if (c->k == N_NUM) return c->val ? a : b;
    Node* n = nn(N_COND, t); n->a = c; n->b = a; n->c = b; return n;
}
static Node* parse_assign(void) {
    Node* l = parse_cond();
    if (CUR.kind != TK_P) return l;
    int op = -1;
    switch (CUR.p) { case '=': op = 0; break; case P_ADDA: op = OP_ADD; break; case P_SUBA: op = OP_SUB; break; case P_MULA: op = OP_MUL; break; case P_DIVA: op = OP_DIV; break;
        case P_MODA: op = OP_MOD; break; case P_ANDA: op = OP_AND; break; case P_ORA: op = OP_OR; break; case P_XORA: op = OP_XOR; break; case P_SHLA: op = OP_SHL; break; case P_SHRA: op = OP_SHR; break; }
    if (op < 0) return l;
    next(); return make_assign(l, parse_assign(), op);
}
static Node* parse_expr(void) {
    Node* e = parse_assign();
    while (eat_p(',')) { Node* r = parse_assign(); Node* n = nn(N_COMMA, rv(r)->ty); n->a = e; n->b = rv(r); e = n; }
    return e;
}

/* ------------------------------------------------------------------ parser: statements */
static int g_cur_seg;          /* index of current top-level segment (labels seen so far) */
static int g_depth_blocks;     /* nesting depth of compound statements (0 = function body top level) */
static Node** g_gotos; static int g_ngotos, g_capgotos; static int* g_goto_seg;
static Ident** g_labels; static int g_nlabels, g_caplabels; static int g_label_epoch;
static Type* g_cur_ret;

static Node* parse_decl_stmt(void) {
    int td, st, ex, in; Type* base = parse_declspec(&td, &st, &ex, &in);
    Node* seq = 0; Node** tail = &seq;
    if (eat_p(';')) return nn(N_NULL, &ty_void);
    do { Ident* name = 0; Type* t = parse_declarator(base, &name); if (!name) fatal("declarator without name");
        if (td) { Sym* s = new_sym(S_TYPEDEF, name, t); bind(s); continue; }
        if (ex) { fatal("local extern unsupported"); }
        if (!is_scalar(t)) fatal("local variable '%s' must be scalar (arrays/structs unsupported)", name->name);
        Sym* s = new_sym(S_LOCAL, name, t); s->local = alloc_local(wt(t));
        Node* init = 0;
        if (eat_p('=')) { Node* v = rv(parse_assign()); Node* l = nn(N_LOCAL, t); l->sym = s; Node* a = nn(N_ASSIGN, t); a->a = l; a->b = cast_to(v, t); init = nn(N_EXPR, &ty_void); init->a = a; }
        bind(s); /* bound after the initializer, like C */
        if (init) { *tail = init; tail = &init->next; }
    } while (eat_p(','));
    expect_p(';');
    if (!seq) return nn(N_NULL, &ty_void);
    if (!seq->next) return seq;
    Node* b = nn(N_BLOCK, &ty_void); b->a = seq; b->flag = 1; /* flag: no scope */ return b;
}
static Node* parse_block_body(void) {
    Node* head = 0; Node** tail = &head;
    while (!is_p('}')) { if (CUR.kind == TK_EOF) fatal("unexpected end of file in block"); Node* s = parse_stmt(); if (s) { *tail = s; while (s->next) s = s->next; tail = &s->next; } }
    next(); return head;
}
static Node* parse_stmt(void) {
    g_curline = CUR.line;
    int musttail = 0; skip_attribute(&musttail);
    if (is_p('{')) { next(); push_scope(); g_depth_blocks++; Node* n = nn(N_BLOCK, &ty_void); n->a = parse_block_body(); g_depth_blocks--; pop_scope(); return n; }
    if (eat_p(';')) return nn(N_NULL, &ty_void);
    if (CUR.kind == TK_ID) {
        const char* s = CUR.id->name;
        if (peek(1)->kind == TK_P && peek(1)->p == ':' && !is_typename_start() && strcmp(s, "default")) {
            Ident* id = next().id; next();
            if (g_depth_blocks != 1 || g_scope == 0) fatal("label '%s' must be at function top level", id->name);
            Node* n = nn(N_LABEL, &ty_void); n->label = id; n->val = ++g_cur_seg;
            if (id->label_epoch == g_label_epoch) fatal("duplicate label '%s'", id->name);
            id->label_epoch = g_label_epoch; id->label = g_cur_seg;
            if (is_p('}')) { n->a = nn(N_NULL, &ty_void); return n; }
            n->a = parse_stmt(); /* labeled statement is emitted after the marker */ return n; }
        if (!strcmp(s, "if")) { next(); expect_p('('); Node* c = rv(parse_expr()); expect_p(')'); Node* n = nn(N_IF, &ty_void); n->a = c; n->b = parse_stmt(); if (eat_id("else")) n->c = parse_stmt(); return n; }
        if (!strcmp(s, "while")) { next(); expect_p('('); Node* c = rv(parse_expr()); expect_p(')'); Node* n = nn(N_WHILE, &ty_void); n->a = c; n->b = parse_stmt(); return n; }
        if (!strcmp(s, "do")) { next(); Node* n = nn(N_DO, &ty_void); n->b = parse_stmt(); if (!eat_id("while")) fatal("while expected"); expect_p('('); n->a = rv(parse_expr()); expect_p(')'); expect_p(';'); return n; }
        if (!strcmp(s, "for")) { next(); expect_p('('); push_scope(); Node* n = nn(N_FOR, &ty_void);
            if (is_typename_start()) n->c = parse_decl_stmt(); else { if (!is_p(';')) { n->c = nn(N_EXPR, &ty_void); n->c->a = parse_expr(); } expect_p(';'); }
            if (!is_p(';')) n->a = rv(parse_expr()); expect_p(';');
            if (!is_p(')')) { n->d = nn(N_EXPR, &ty_void); n->d->a = parse_expr(); } expect_p(')');
            n->b = parse_stmt(); pop_scope(); return n; }
        if (!strcmp(s, "return")) { next(); Node* n = nn(N_RETURN, &ty_void); n->flag = musttail;
            if (!is_p(';')) { Node* e = rv(parse_expr()); if (g_cur_ret->kind == T_VOID) { if (e->ty->kind != T_VOID) fatal("return value in void function"); n->a = e; } else n->a = cast_to(e, g_cur_ret); }
            else if (g_cur_ret->kind != T_VOID) fatal("return without value");
            expect_p(';'); if (musttail && (!n->a || n->a->k != N_CALL)) fatal("musttail needs a call"); return n; }
        if (!strcmp(s, "goto")) { next(); Node* n = nn(N_GOTO, &ty_void); n->label = next().id; expect_p(';');
            if (g_ngotos == g_capgotos) { g_capgotos = g_capgotos ? g_capgotos * 2 : 64; g_gotos = realloc(g_gotos, g_capgotos * sizeof(Node*)); g_goto_seg = realloc(g_goto_seg, g_capgotos * sizeof(int)); }
            g_gotos[g_ngotos] = n; g_goto_seg[g_ngotos++] = g_cur_seg; return n; }
        if (!strcmp(s, "break")) { next(); expect_p(';'); return nn(N_BREAK, &ty_void); }
        if (!strcmp(s, "continue")) { next(); expect_p(';'); return nn(N_CONTINUE, &ty_void); }
        if (!strcmp(s, "switch")) { next(); expect_p('('); Node* c = rv(parse_expr()); expect_p(')'); if (!is_int(c->ty) || is64(c->ty)) fatal("switch on unsupported type");
            c = cast_to(c, int_promote(c->ty)); Node* n = nn(N_SWITCH, &ty_void); n->a = c; n->b = parse_stmt(); return n; }
        if (!strcmp(s, "case")) { next(); Node* e = parse_cond(); expect_p(':'); Node* n = nn(N_CASE, &ty_void); n->val = const_eval(e); return n; }
        if (!strcmp(s, "default")) { next(); expect_p(':'); return nn(N_DEFAULT, &ty_void); }
        if (is_typename_start()) return parse_decl_stmt();
    }
    Node* n = nn(N_EXPR, &ty_void); n->a = parse_expr(); expect_p(';'); return n;
}

/* ------------------------------------------------------------------ wasm module state */
typedef struct FType { char* key; } FType;
static char** g_ftypes; static int g_nftypes, g_capftypes;
static int functype_index(Type* f) {
    char key[256]; int n = 0;
    for (Param* p = f->params; p; p = p->next) key[n++] = is64(p->ty) ? 'I' : 'i';
    key[n++] = ':'; key[n++] = f->ret->kind == T_VOID ? 'v' : is64(f->ret) ? 'I' : 'i'; key[n] = 0;
    for (int i = 0; i < g_nftypes; i++) if (!strcmp(g_ftypes[i], key)) return i;
    if (g_nftypes == g_capftypes) { g_capftypes = g_capftypes ? g_capftypes * 2 : 32; g_ftypes = realloc(g_ftypes, g_capftypes * sizeof(char*)); }
    g_ftypes[g_nftypes] = strdup(key); return g_nftypes++;
}
typedef struct { Sym* sym; Buf body; Buf patches; /* offsets of call-index placeholders */ } FuncDef;
static FuncDef* g_defs; static int g_ndefs, g_capdefs;
static Sym** g_funcsyms; static int g_nfuncsyms, g_capfuncsyms; /* all function symbols in id order */
static int func_id(Sym* s) { if (s->fid == 0) { if (g_nfuncsyms == g_capfuncsyms) { g_capfuncsyms = g_capfuncsyms ? g_capfuncsyms * 2 : 64; g_funcsyms = realloc(g_funcsyms, g_capfuncsyms * sizeof(Sym*)); } g_funcsyms[g_nfuncsyms++] = s; s->fid = g_nfuncsyms; } return s->fid - 1; }

/* ------------------------------------------------------------------ code generation */
static Buf* B; /* current function body */
static Buf* P; /* patch list */
static int g_depth;   /* open wasm constructs */
typedef struct { int depth; int kind; } Target; /* kind: 1 break, 2 continue */
static Target g_targets[256]; static int g_ntargets;
static int* g_labeldepth; /* construct index of block B_k, per label index (1-based) */
static int g_loopdepth = -1, g_stdepth = -1, g_nseg_labels; static int g_use_loop; static int g_st_local;
static void op(int o) { bput(B, o); }
static void i32c(int32_t v) { op(0x41); sleb(B, v); }
static void i64c(int64_t v) { op(0x42); sleb(B, v); }
static void lget(int i) { op(0x20); uleb(B, i); }
static void lset(int i) { op(0x21); uleb(B, i); }
static void ltee(int i) { op(0x22); uleb(B, i); }
static void open_c(int o, int bt) { op(o); op(bt); g_depth++; }
static void end_c(void) { op(0x0b); g_depth--; }
static void br_to(int construct) { op(0x0c); uleb(B, g_depth - 1 - construct); }
static void brif_to(int construct) { op(0x0d); uleb(B, g_depth - 1 - construct); }
static void gen_expr(Node* e, int want);
static void gen_cond(Node* e);

static void emit_conv(Type* from, Type* to) {
    if (to->kind == T_VOID) return;
    if (to->kind == T_BOOL) { if (is64(from)) { i64c(0); op(0x52); } else { i32c(0); op(0x47); } return; }
    if (is64(to)) { if (!is64(from)) op(from->uns || is_ptr(from) ? 0xad : 0xac); return; }
    if (is64(from)) op(0xa7);
    if (to->size == 1) { if (to->uns) { i32c(0xff); op(0x71); } else op(0xc0); }
    else if (to->size == 2) { if (to->uns) { i32c(0xffff); op(0x71); } else op(0xc1); }
}
static void memarg(int align_log2, int64_t off) { uleb(B, align_log2); uleb(B, (uint64_t)(uint32_t)off); }
static void emit_load(Type* t, int64_t off) {
    if (is64(t)) { op(0x29); memarg(3, off); return; }
    if (t->size == 1) { op(t->uns ? 0x2d : 0x2c); memarg(0, off); }
    else if (t->size == 2) { op(t->uns ? 0x2f : 0x2e); memarg(1, off); }
    else { op(0x28); memarg(2, off); }
}
static void emit_store(Type* t, int64_t off) {
    if (is64(t)) { op(0x37); memarg(3, off); return; }
    if (t->size == 1) { op(0x3a); memarg(0, off); } else if (t->size == 2) { op(0x3b); memarg(1, off); } else { op(0x36); memarg(2, off); }
}
/* push the dynamic part of an address (always pushes exactly one i32) and accumulate the constant */
static int gen_lv_parts(Node* lv, int64_t* off);
static int gen_ptr_parts(Node* p, int64_t* off) {
    if (p->k == N_ADDR) return gen_lv_parts(p->a, off);
    if (p->k == N_CAST && p->flag && p->a->k == N_ADDR) return gen_ptr_parts(p->a, off);
    if (p->k == N_BIN && p->op == OP_ADD && p->b->k == N_NUM && p->ty->kind == T_PTR) { *off += (uint32_t)p->b->val; return gen_ptr_parts(p->a, off); }
    if (p->k == N_BIN && p->op == OP_SUB && p->b->k == N_NUM && p->ty->kind == T_PTR) { *off -= (uint32_t)p->b->val; return gen_ptr_parts(p->a, off); }
    if (p->k == N_CAST && p->flag && p->ty->kind == T_PTR) return gen_ptr_parts(p->a, off);
    if (p->k == N_CAST && p->flag && p->a->ty->kind == T_PTR) return gen_ptr_parts(p->a, off);
    if (p->k == N_NUM) { *off += (uint32_t)p->val; return 0; }
    gen_expr(p, 1); return 1;
}
static int gen_lv_parts(Node* lv, int64_t* off) {
    switch (lv->k) {
    case N_GLOBAL: { Ident* id = lv->sym->id; if (!id->has_addr) fatal("data symbol '%s' has no address", id->name); *off += (int64_t)id->addr; return 0; }
    case N_DEREF: return gen_ptr_parts(lv->a, off);
    case N_MEMBER: *off += lv->val; return gen_lv_parts(lv->a, off);
    default: fatal("unsupported lvalue"); } return 0;
}
static void gen_addr_final(Node* lv, int64_t* off) { if (!gen_lv_parts(lv, off)) i32c(0); }
static void emit_binop(int o, Type* t) {
    int w = is64(t), u = t->uns;
    switch (o) {
    case OP_ADD: op(w ? 0x7c : 0x6a); break; case OP_SUB: op(w ? 0x7d : 0x6b); break; case OP_MUL: op(w ? 0x7e : 0x6c); break;
    case OP_DIV: op(w ? (u ? 0x80 : 0x7f) : (u ? 0x6e : 0x6d)); break; case OP_MOD: op(w ? (u ? 0x82 : 0x81) : (u ? 0x70 : 0x6f)); break;
    case OP_AND: op(w ? 0x83 : 0x71); break; case OP_OR: op(w ? 0x84 : 0x72); break; case OP_XOR: op(w ? 0x85 : 0x73); break;
    case OP_SHL: op(w ? 0x86 : 0x74); break; case OP_SHR: op(w ? (u ? 0x88 : 0x87) : (u ? 0x76 : 0x75)); break;
    case OP_EQ: op(w ? 0x51 : 0x46); break; case OP_NE: op(w ? 0x52 : 0x47); break;
    case OP_LT: op(w ? (u ? 0x54 : 0x53) : (u ? 0x49 : 0x48)); break; case OP_GT: op(w ? (u ? 0x56 : 0x55) : (u ? 0x4b : 0x4a)); break;
    case OP_LE: op(w ? (u ? 0x58 : 0x57) : (u ? 0x4d : 0x4c)); break; case OP_GE: op(w ? (u ? 0x5a : 0x59) : (u ? 0x4f : 0x4e)); break; }
}
static void gen_cond(Node* e) { /* leaves i32 truth value */
    if (e->k == N_BIN && e->op >= OP_EQ) { gen_expr(e, 1); return; }
    if (e->k == N_LNOT) { gen_cond(e->a); op(0x45); return; }
    gen_expr(e, 1);
    if (is64(e->ty)) { i64c(0); op(0x52); }
}
static void call_ref(Sym* s) { op(0x10); /* placeholder */ }
int gbacc_inline = 0;   /* inline small static callees (see try_inline); gbacc CLI: --inline / --no-inline; the converter turns it on */
static int g_no_inline;
static void emit_call_index(Sym* s) { int id = func_id(s); bwrite(P, &(size_t){B->n}, sizeof(size_t)); uleb5(B, (uint32_t)id); s->used = 1; }

/* lvalue access: returns kind describing how to store/load */
typedef struct { int local; int base; int64_t off; Node* lv; } LV; /* local>=0: wasm local; else memory with base local (or -1: base on... ) */
/* Inlining of small static functions (the prelude's helpers): the callee's already generated wasm body is
 * copied into the caller. Arguments (on the stack) are stored into fresh locals, the callee's other locals are
 * remapped, `return` becomes a branch to a wrapping block, and the callee's own call sites are re-registered
 * for patching. Callees with loops, indirect or tail calls, globals or floats are never inlined. */
static uint64_t rd_leb(const uint8_t** pp) { uint64_t v = 0; int sh = 0; for (;;) { uint8_t b = *(*pp)++; v |= (uint64_t)(b & 0x7f) << sh; sh += 7; if (!(b & 0x80)) break; } return v; }
static void cp_leb(const uint8_t** pp, Buf* out) { for (;;) { uint8_t b = *(*pp)++; bput(out, b); if (!(b & 0x80)) break; } }
#define INLINE_MAX_BYTES 200
static int try_inline(Node* e) {
    Sym* cs = e->a->sym;
    if (!cs->is_static || !cs->defined || !cs->defidx1 || cs->ty->variadic) return 0;
    FuncDef* fd = &g_defs[cs->defidx1 - 1];
    if (fd->body.n > INLINE_MAX_BYTES) return 0;
    const uint8_t* p = fd->body.p; const uint8_t* end = p + fd->body.n;
    int np = cs->ty->nparams; int ptype[64]; if (np > 64) return 0;
    { int i = 0; for (Param* q = cs->ty->params; q; q = q->next, i++) ptype[i] = wt(q->ty); }
    int ltype[256]; int nextra = 0;
    uint64_t runs = rd_leb(&p);
    for (uint64_t r = 0; r < runs; r++) { uint64_t c = rd_leb(&p); int t = *p++; for (uint64_t k = 0; k < c; k++) { if (nextra >= 256) return 0; ltype[nextra++] = t; } }
    const uint8_t* code = p;
    /* validate: only the supported ops, no loops / tail / indirect calls / globals */
    int depth = 0; const uint8_t* q = code;
    while (q < end) {
        uint8_t o = *q++;
        if (o == 0x02 || o == 0x04) { q++; depth++; }
        else if (o == 0x03 || o == 0x11 || o == 0x12 || o == 0x13 || o == 0x23 || o == 0x24 || o == 0x3f || o == 0x40 || o == 0x43 || o == 0x44 || o == 0xfc) return 0;
        else if (o == 0x0b) { if (depth == 0) { if (q != end) return 0; break; } depth--; }
        else if (o == 0x0c || o == 0x0d || o == 0x20 || o == 0x21 || o == 0x22) rd_leb(&q);
        else if (o == 0x0e) { uint64_t n = rd_leb(&q); for (uint64_t k = 0; k <= n; k++) rd_leb(&q); }
        else if (o == 0x10) q += 5;
        else if (o >= 0x28 && o <= 0x3e) { rd_leb(&q); rd_leb(&q); }
        else if (o == 0x41 || o == 0x42) rd_leb(&q);
        else if (o == 0x05 || o == 0x0f || o == 0x00 || o == 0x01 || o == 0x1a || o == 0x1b || (o >= 0x45 && o <= 0xc4)) {}
        else return 0;
    }
    if (depth != 0) return 0;
    /* allocate caller locals: params, then the callee's extra locals */
    int base[64 + 256]; int total = np + nextra;
    for (int i = 0; i < np; i++) base[i] = alloc_local(ptype[i]);
    for (int j = 0; j < nextra; j++) base[np + j] = alloc_local(ltype[j]);
    for (int i = np - 1; i >= 0; i--) lset(base[i]);
    for (int j = 0; j < nextra; j++) { op(ltype[j] == 0x7e ? 0x42 : 0x41); sleb(B, 0); lset(base[np + j]); } /* callee locals start zeroed */
    int rt = cs->ty->ret->kind == T_VOID ? 0x40 : wt(cs->ty->ret);
    op(0x02); bput(B, rt);
    depth = 0; q = code;
    while (q < end) {
        uint8_t o = *q++;
        if (o == 0x0b && depth == 0) { op(0x0b); break; }
        if (o == 0x20 || o == 0x21 || o == 0x22) { uint64_t li = rd_leb(&q); op(o); uleb(B, base[li]); continue; }
        if (o == 0x0f) { op(0x0c); uleb(B, depth); continue; }
        if (o == 0x10) { bwrite(P, &(size_t){B->n + 1}, sizeof(size_t)); op(0x10); bwrite(B, q, 5);
            { uint32_t id = 0; for (int k = 4; k >= 0; k--) id = (id << 7) | (q[k] & 0x7f); g_funcsyms[id]->used = 1; } q += 5; continue; }
        bput(B, o);
        if (o == 0x02 || o == 0x04) { bput(B, *q++); depth++; }
        else if (o == 0x0b) depth--;
        else if (o == 0x0c || o == 0x0d) cp_leb(&q, B);
        else if (o == 0x0e) { uint64_t n = rd_leb(&q); uleb(B, n); for (uint64_t k = 0; k <= n; k++) cp_leb(&q, B); }
        else if (o >= 0x28 && o <= 0x3e) { cp_leb(&q, B); cp_leb(&q, B); }
        else if (o == 0x41 || o == 0x42) cp_leb(&q, B);
    }
    for (int j = nextra - 1; j >= 0; j--) release_local(base[np + j], ltype[j]);
    for (int i = np - 1; i >= 0; i--) release_local(base[i], ptype[i]);
    (void)total; return 1;
}
static void gen_call(Node* e, int tail) {
    int n = 0; for (Node* a = e->b; a; a = a->next) { gen_expr(a, 1); n++; }
    Type* ft = e->cty;
    if (e->a->k == N_FUNC) {
        if (!tail && gbacc_inline && !g_no_inline && try_inline(e)) return;
        op(tail ? 0x12 : 0x10); emit_call_index(e->a->sym);
    } else { gen_expr(e->a, 1); op(tail ? 0x13 : 0x11); uleb(B, functype_index(ft)); uleb(B, 0); }
}
static void gen_assign(Node* e, int want) {
    Node* lhs = e->a; Type* lt = lhs->ty;
    int cop = e->op;
    if (lhs->k == N_LOCAL) {
        int idx = lhs->sym->local;
        if (!cop) { gen_expr(e->b, 1); }
        else { lget(idx); Type* ct = e->cty; if (is_ptr(lt)) emit_conv(&ty_uint, ct); else emit_conv(lt, ct); gen_expr(e->b, 1); emit_binop(cop, ct); if (!is_ptr(lt)) emit_conv(ct, lt); }
        if (want) ltee(idx); else lset(idx); return; }
    int64_t off = 0; int dyn = gen_lv_parts(lhs, &off); if (!dyn) i32c(0);
    int basel = -1;
    if (cop && dyn) { basel = alloc_local(0x7f); ltee(basel); }
    if (!cop) gen_expr(e->b, 1);
    else {
        if (basel < 0) i32c(0); else lget(basel);
        emit_load(lt, off); Type* ct = e->cty; if (is_ptr(lt)) emit_conv(&ty_uint, ct); else emit_conv(lt, ct);
        gen_expr(e->b, 1); emit_binop(cop, ct); if (!is_ptr(lt)) emit_conv(ct, lt);
        if (basel >= 0) release_local(basel, 0x7f);
    }
    if (want) { int t = alloc_local(wt(lt)); ltee(t); emit_store(lt, off); lget(t); release_local(t, wt(lt)); }
    else emit_store(lt, off);
}
static void gen_incdec(Node* e, int want) {
    Node* lhs = e->a; Type* lt = lhs->ty; int post = e->flag && want;
    int step = is_ptr(lt) ? (lt->base->size ? lt->base->size : 1) : 1; int64_t d = e->val * step;
    Type* ct = is_ptr(lt) ? &ty_uint : int_promote(lt);
    int vt = wt(ct);
    #define ADDD() do { if (vt == 0x7e) { i64c(d); op(0x7c); } else { i32c((int32_t)d); op(0x6a); } } while (0)
    if (lhs->k == N_LOCAL) {
        int idx = lhs->sym->local;
        lget(idx); int old = -1; if (post) { old = alloc_local(wt(lt)); ltee(old); }
        emit_conv(is_ptr(lt) ? &ty_uint : lt, ct); ADDD(); if (!is_ptr(lt)) emit_conv(ct, lt);
        if (want && !post) ltee(idx); else lset(idx);
        if (post) { lget(old); release_local(old, wt(lt)); } return; }
    int64_t off = 0; int dyn = gen_lv_parts(lhs, &off); if (!dyn) i32c(0);
    int basel = -1; if (dyn) { basel = alloc_local(0x7f); ltee(basel); }
    if (basel < 0) i32c(0); else lget(basel);
    emit_load(lt, off); int old = -1; if (post) { old = alloc_local(wt(lt)); ltee(old); }
    emit_conv(is_ptr(lt) ? &ty_uint : lt, ct); ADDD(); if (!is_ptr(lt)) emit_conv(ct, lt);
    if (want && !post) { int t = alloc_local(wt(lt)); ltee(t); emit_store(lt, off); lget(t); release_local(t, wt(lt)); }
    else { emit_store(lt, off); if (post) { lget(old); release_local(old, wt(lt)); } }
    if (basel >= 0) release_local(basel, 0x7f);
    #undef ADDD
}
static void gen_expr(Node* e, int want) {
    switch (e->k) {
    case N_NUM: if (!want) return; if (is64(e->ty)) i64c(e->val); else i32c((int32_t)e->val); return;
    case N_LOCAL: if (!want) return; lget(e->sym->local); return;
    case N_GLOBAL: case N_DEREF: case N_MEMBER: { if (!is_scalar(e->ty)) fatal("aggregate used as value");
        int64_t off = 0; gen_addr_final(e, &off); emit_load(e->ty, off); if (!want) op(0x1a); return; }
    case N_FUNC: fatal("function used as a value");
    case N_ADDR: { if (e->a->k == N_FUNC) fatal("function address unsupported"); int64_t off = 0; int dyn = gen_lv_parts(e->a, &off);
        if (dyn) { if (off) { i32c((int32_t)off); op(0x6a); } } else i32c((int32_t)off); if (!want) op(0x1a); return; }
    case N_CAST: if (e->ty->kind == T_VOID && e->a->ty->kind == T_VOID) { gen_expr(e->a, 0); return; } gen_expr(e->a, want || e->ty->kind == T_VOID ? 1 : 0); if (e->ty->kind == T_VOID) { if (want) fatal("void value used"); op(0x1a); return; }
        if (want) emit_conv(e->a->ty, e->ty); else if (0) {} return;
    case N_BIN: {
        if (e->op >= OP_EQ) { gen_expr(e->a, 1); gen_expr(e->b, 1); emit_binop(e->op, e->cty); if (!want) op(0x1a); return; }
        gen_expr(e->a, 1); gen_expr(e->b, 1); emit_binop(e->op, e->cty); if (!want) op(0x1a); return; }
    case N_NEG: if (is64(e->ty)) { i64c(0); gen_expr(e->a, 1); op(0x7d); } else { i32c(0); gen_expr(e->a, 1); op(0x6b); } if (!want) op(0x1a); return;
    case N_BNOT: gen_expr(e->a, 1); if (is64(e->ty)) { i64c(-1); op(0x85); } else { i32c(-1); op(0x73); } if (!want) op(0x1a); return;
    case N_LNOT: gen_cond(e->a); op(0x45); if (!want) op(0x1a); return;
    case N_LAND: gen_cond(e->a); open_c(0x04, 0x7f); gen_cond(e->b); op(0x05); i32c(0); end_c(); if (!want) op(0x1a); return;
    case N_LOR: gen_cond(e->a); open_c(0x04, 0x7f); i32c(1); op(0x05); gen_cond(e->b); end_c(); if (!want) op(0x1a); return;
    case N_COND: gen_cond(e->a);
        if (e->ty->kind == T_VOID) { open_c(0x04, 0x40); gen_expr(e->b, 0); op(0x05); gen_expr(e->c, 0); end_c(); return; }
        open_c(0x04, wt(e->ty)); gen_expr(e->b, 1); op(0x05); gen_expr(e->c, 1); end_c(); if (!want) op(0x1a); return;
    case N_COMMA: gen_expr(e->a, 0); gen_expr(e->b, want); return;
    case N_ASSIGN: gen_assign(e, want); return;
    case N_INCDEC: gen_incdec(e, want); return;
    case N_CALL: gen_call(e, 0); if (e->ty->kind != T_VOID && !want) op(0x1a); return;
    default: fatal("internal: expression node %d", e->k); }
}

/* statements */
static int g_has_resume_loop;
static void gen_stmt(Node* s);
static void gen_list(Node* s) { for (; s; s = s->next) gen_stmt(s); }
static int find_target(int kind) { for (int i = g_ntargets - 1; i >= 0; i--) if (g_targets[i].kind == kind || (kind == 2 && g_targets[i].kind == 3)) return g_targets[i].depth; fatal("break/continue outside loop"); return 0; }
static void push_target(int depth, int kind) { if (g_ntargets == 256) fatal("loop nesting too deep"); g_targets[g_ntargets].depth = depth; g_targets[g_ntargets++].kind = kind; }

static int g_swcases_n;
typedef struct { int64_t v; int seg; } SwCase;
static void gen_switch(Node* s) {
    Node* body = s->b; if (body->k != N_BLOCK) fatal("switch body must be a block");
    /* collect case labels at top level of body */
    int cap = 8, nc = 0, ndef = -1, nseg = 0; SwCase* cases = malloc(cap * sizeof *cases);
    for (Node* x = body->a; x; x = x->next) {
        if (x->k == N_CASE) { nseg++; if (nc == cap) { cap *= 2; cases = realloc(cases, cap * sizeof *cases); } cases[nc].v = x->val; cases[nc++].seg = nseg; }
        else if (x->k == N_DEFAULT) { nseg++; ndef = nseg; } }
    int tmp = alloc_local(0x7f);
    gen_expr(s->a, 1); lset(tmp);
    int swc = g_depth; open_c(0x02, 0x40); /* $sw */
    int* segc = malloc((size_t)(nseg + 1) * sizeof(int));
    for (int i = nseg; i >= 1; i--) { segc[i] = g_depth; open_c(0x02, 0x40); }
    segc[0] = g_depth; open_c(0x02, 0x40);
    /* dispatch */
    int64_t mn = 0, mx = 0; for (int i = 0; i < nc; i++) { if (i == 0 || cases[i].v < mn) mn = cases[i].v; if (i == 0 || cases[i].v > mx) mx = cases[i].v; }
    int dense = nc >= 4 && (mx - mn) < 4 * (int64_t)nc + 16;
    if (dense) {
        int range = (int)(mx - mn) + 1; int* tab = malloc(range * sizeof(int));
        int defd = ndef > 0 ? segc[ndef] : swc;
        for (int i = 0; i < range; i++) tab[i] = defd;
        for (int i = nc - 1; i >= 0; i--) tab[cases[i].v - mn] = segc[cases[i].seg];
        lget(tmp); if (mn) { i32c((int32_t)mn); op(0x6b); }
        op(0x0e); uleb(B, range); for (int i = 0; i < range; i++) uleb(B, g_depth - 1 - tab[i]); uleb(B, g_depth - 1 - defd);
        free(tab);
    } else {
        for (int i = 0; i < nc; i++) { lget(tmp); i32c((int32_t)cases[i].v); op(0x46); brif_to(segc[cases[i].seg]); }
        if (ndef > 0) br_to(segc[ndef]); else br_to(swc);
    }
    end_c(); /* c_0 */
    push_target(swc, 1);
    int seg = 0;
    for (Node* x = body->a; x; x = x->next) {
        if (x->k == N_CASE || x->k == N_DEFAULT) { seg++; end_c(); }
        else gen_stmt(x); }
    g_ntargets--;
    end_c(); /* $sw */
    free(cases); free(segc); release_local(tmp, 0x7f);
}
static void gen_stmt(Node* s) {
    switch (s->k) {
    case N_NULL: return;
    case N_EXPR: gen_expr(s->a, 0); return;
    case N_BLOCK: gen_list(s->a); return;
    case N_IF: gen_cond(s->a); open_c(0x04, 0x40); gen_stmt(s->b); if (s->c) { op(0x05); gen_stmt(s->c); } end_c(); return;
    case N_WHILE: { int brk = g_depth; open_c(0x02, 0x40); int lp = g_depth; open_c(0x03, 0x40);
        gen_cond(s->a); op(0x45); brif_to(brk); push_target(brk, 1); push_target(lp, 2); gen_stmt(s->b); g_ntargets -= 2; br_to(lp); end_c(); end_c(); return; }
    case N_DO: { int brk = g_depth; open_c(0x02, 0x40); int lp = g_depth; open_c(0x03, 0x40); int cont = g_depth; open_c(0x02, 0x40);
        push_target(brk, 1); push_target(cont, 2); gen_stmt(s->b); g_ntargets -= 2; end_c(); gen_cond(s->a); brif_to(lp); end_c(); end_c(); return; }
    case N_FOR: { if (s->c) gen_stmt(s->c); int brk = g_depth; open_c(0x02, 0x40); int lp = g_depth; open_c(0x03, 0x40);
        if (s->a) { gen_cond(s->a); op(0x45); brif_to(brk); }
        int cont = g_depth; open_c(0x02, 0x40); push_target(brk, 1); push_target(cont, 2); gen_stmt(s->b); g_ntargets -= 2; end_c();
        if (s->d) gen_stmt(s->d); br_to(lp); end_c(); end_c(); return; }
    case N_RETURN:
        if (s->a) { if (s->flag) { gen_call(s->a, 1); return; } gen_expr(s->a, s->a->ty->kind != T_VOID); }
        op(0x0f); return;
    case N_BREAK: br_to(find_target(1)); return;
    case N_CONTINUE: br_to(find_target(2)); return;
    case N_SWITCH: gen_switch(s); return;
    case N_CASE: case N_DEFAULT: fatal("case label outside switch top level");
    case N_GOTO: {
        Ident* id = s->label; if (id->label_epoch != g_label_epoch) fatal("undefined label '%s'", id->name);
        int k = id->label;
        if (!g_use_loop || k > s->val) { br_to(g_labeldepth[k]); return; } /* forward: val = source segment */
        i32c(k); lset(g_st_local); br_to(g_loopdepth); return; }
    case N_LABEL: fatal("internal: label");
    default: fatal("internal: statement node %d", s->k); }
}

static void gen_function(Sym* fs, Node* body, Ident** pnames, int nparams) {
    (void)pnames; (void)nparams;
    FuncDef* fd = &g_defs[g_ndefs]; memset(fd, 0, sizeof *fd); fd->sym = fs;
    B = &fd->body; P = &fd->patches; g_depth = 0; g_ntargets = 0;
    /* labels: top-level N_LABEL statements in body->a */
    int nl = 0; for (Node* x = body->a; x; x = x->next) if (x->k == N_LABEL) nl++;
    g_use_loop = 0; g_nfree[0] = g_nfree[1] = 0;
    for (int i = 0; i < g_ngotos; i++) { Ident* id = g_gotos[i]->label; if (id->label_epoch != g_label_epoch) { g_curline = g_gotos[i]->line; fatal("goto undefined label '%s'", id->name); }
        g_gotos[i]->val = g_goto_seg[i]; if (id->label <= g_goto_seg[i]) g_use_loop = 1; }
    g_labeldepth = malloc((nl + 2) * sizeof(int));
    g_st_local = -1;
    if (g_use_loop) { g_st_local = alloc_local(0x7f); g_loopdepth = g_depth; open_c(0x03, 0x40); }
    for (int k = nl; k >= 1; k--) { g_labeldepth[k] = g_depth; open_c(0x02, 0x40); }
    if (g_use_loop && nl) { int d0 = g_depth; open_c(0x02, 0x40); /* B_0: dispatch */
        lget(g_st_local); op(0x0e); uleb(B, nl + 1);
        uleb(B, 0); for (int k = 1; k <= nl; k++) uleb(B, g_depth - 1 - g_labeldepth[k]); uleb(B, 0);
        (void)d0; end_c(); }
    for (Node* x = body->a; x; ) {
        if (x->k == N_LABEL) { end_c(); gen_stmt(x->a); }
        else gen_stmt(x);
        x = x->next; }
    if (g_use_loop) end_c();
    if (fs->ty->ret->kind != T_VOID) op(0x00);
    op(0x0b); free(g_labeldepth);
    /* locals prefix */
    Buf loc = {0}; { /* run-length encode */
        size_t n = g_localtypes.n; int runs = 0; for (size_t i = 0; i < n; ) { size_t j = i; while (j < n && g_localtypes.p[j] == g_localtypes.p[i]) j++; runs++; i = j; }
        uleb(&loc, runs); for (size_t i = 0; i < n; ) { size_t j = i; while (j < n && g_localtypes.p[j] == g_localtypes.p[i]) j++; uleb(&loc, j - i); bput(&loc, g_localtypes.p[i]); i = j; } }
    /* shift patch offsets by loc.n */
    Buf nb = {0}; bwrite(&nb, loc.p, loc.n); bwrite(&nb, fd->body.p, fd->body.n);
    size_t* pp = (size_t*)fd->patches.p; for (size_t i = 0; i < fd->patches.n / sizeof(size_t); i++) pp[i] += loc.n;
    free(fd->body.p); fd->body = nb; free(loc.p);
    g_ndefs++; fs->defidx1 = g_ndefs;
}

/* ------------------------------------------------------------------ top level */
static void parse_toplevel(void) {
    while (CUR.kind != TK_EOF) {
        int td, st, ex, in; g_curline = CUR.line;
        if (eat_p(';')) continue;
        Type* base = parse_declspec(&td, &st, &ex, &in);
        if (eat_p(';')) continue;
        int first = 1;
        do {
            Ident* name = 0; g_pnames_valid = 0; memset(g_pnames, 0, sizeof g_pnames);
            Type* t = parse_declarator(base, &name);
            if (!name) fatal("declarator without name");
            if (td) { Sym* s = new_sym(S_TYPEDEF, name, t); bind(s); first = 0; continue; }
            if (t->kind == T_FUNC) {
                Sym* s = name->sym && name->sym->kind == S_FUNC ? name->sym : 0;
                if (!s) { s = new_sym(S_FUNC, name, t); s->is_static = st; bind(s); }
                else s->ty = is_p('{') ? t : s->ty;
                if (is_p('{') && first) {
                    if (s->defined) fatal("redefinition of '%s'", name->name);
                    s->defined = 1; s->is_static = st; s->ty = t;
                    /* function body */
                    Ident* pn[64]; memcpy(pn, g_pnames, sizeof pn);
                    Buf* savedB = B; (void)savedB;
                    g_localtypes.n = 0; g_nfree[0] = g_nfree[1] = 0; g_nparams = t->nparams; g_label_epoch++; g_ngotos = 0; g_cur_seg = 0; g_depth_blocks = 0; g_cur_ret = t->ret;
                    push_scope(); Scope* fscope = g_scope;
                    int i = 0; for (Param* p = t->params; p; p = p->next, i++) {
                        if (!pn[i]) { continue; }
                        Sym* ps = new_sym(S_LOCAL, pn[i], p->ty); ps->local = i; bind(ps); }
                    expect_p('{'); push_scope(); g_depth_blocks = 1;
                    Node* body = nn(N_BLOCK, &ty_void); body->a = parse_block_body();
                    g_depth_blocks = 0; pop_scope(); g_scope = fscope; pop_scope();
                    /* inline candidate: static inline with a single return/expression statement */
                    if (g_ndefs == g_capdefs) { g_capdefs = g_capdefs ? g_capdefs * 2 : 64; g_defs = realloc(g_defs, g_capdefs * sizeof(FuncDef)); }
                    g_curfile = "codegen"; gen_function(s, body, pn, t->nparams);
                    arena_free(&FA); g_scope = 0;
                    goto next_decl;
                }
                first = 0; continue;
            }
            /* variable */
            if (!ex && !st) { /* tentative definitions are not supported: no data in generated modules */ }
            { Sym* s = new_sym(S_GLOBAL, name, t); if (!name->sym || name->sym->kind != S_GLOBAL) bind(s); }
            if (eat_p('=')) fatal("initialized global '%s': generated modules have no data", name->name);
            first = 0;
        } while (eat_p(','));
        expect_p(';');
        next_decl:;
    }
}

static void parse_addrs(const char* text) {
    if (!text) return;
    const char* p = text;
    while (*p) {
        while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t') p++;
        const char* s = p; while (*p && *p != ' ' && *p != '\t' && *p != '\n') p++;
        if (p == s) break; Ident* id = intern(s, (int)(p - s));
        while (*p == ' ' || *p == '\t') p++;
        char* e; id->addr = strtoull(p, &e, 0); id->has_addr = 1; p = e;
    }
}
static void add_builtin_types(void) {
    struct { const char* n; Type* t; } tt[] = { {"uint8_t", &ty_uchar}, {"int8_t", &ty_char}, {"uint16_t", &ty_ushort}, {"int16_t", &ty_short}, {"uint32_t", &ty_uint}, {"int32_t", &ty_int},
        {"uint64_t", &ty_ullong}, {"int64_t", &ty_llong}, {"uintptr_t", &ty_uint}, {"intptr_t", &ty_int}, {"size_t", &ty_uint}, {"ptrdiff_t", &ty_int}, {"bool", &ty_bool} };
    for (unsigned i = 0; i < sizeof tt / sizeof *tt; i++) bind(new_sym(S_TYPEDEF, intern(tt[i].n, (int)strlen(tt[i].n)), tt[i].t));
    Sym* t = new_sym(S_CONST, intern("true", 4), &ty_int); t->cval = 1; bind(t);
    Sym* f = new_sym(S_CONST, intern("false", 5), &ty_int); f->cval = 0; bind(f);
}

#ifndef GBACC_NO_SJLJ
static jmp_buf g_jb; static int g_jb_active;
void gbacc_abort(void) { if (g_jb_active) longjmp(g_jb, 1); exit(1); }
#else
/* wasm32-wasip1 has no setjmp without exception handling: a compile error ends the process
 * (the converter exits non-zero; the diagnostic has already been printed by fatal()). */
static int g_jb_active;
void gbacc_abort(void) { if (g_err) fprintf(stderr, "gbacc: %s\n", g_err); exit(1); }
#endif

static unsigned g_slot_addr;
static void write_module(Buf* out) {
    /* assign function indices: imports first (used, undefined), then definitions */
    int nimp = 0; int* index = calloc(g_nfuncsyms + 1, sizeof(int));
    for (int i = 0; i < g_nfuncsyms; i++) { Sym* s = g_funcsyms[i]; if (!s->defined) { index[i] = nimp++; } }
    /* definitions are indexed in definition order; map sym -> def idx */
    int* defidx = calloc(g_nfuncsyms + 1, sizeof(int)); for (int i = 0; i < g_nfuncsyms; i++) defidx[i] = -1;
    /* functions defined but never referenced still need a place: they are not in g_funcsyms. Index them after. */
    for (int d = 0; d < g_ndefs; d++) { Sym* s = g_defs[d].sym; if (s->fid) defidx[s->fid - 1] = d; }
    for (int i = 0; i < g_nfuncsyms; i++) if (g_funcsyms[i]->defined) index[i] = nimp + defidx[i];
    /* patch call sites */
    for (int d = 0; d < g_ndefs; d++) { FuncDef* fd = &g_defs[d]; size_t* pp = (size_t*)fd->patches.p;
        for (size_t i = 0; i < fd->patches.n / sizeof(size_t); i++) { uint8_t* at = fd->body.p + pp[i]; uint32_t id = 0; for (int k = 4; k >= 0; k--) id = (id << 7) | (at[k] & 0x7f); patch5(at, index[id]); } }
    static const uint8_t hdr[8] = {0, 'a', 's', 'm', 1, 0, 0, 0}; bwrite(out, hdr, 8);
    Buf sec;
    /* types: ensure every function type is interned */
    for (int d = 0; d < g_ndefs; d++) functype_index(g_defs[d].sym->ty);
    for (int i = 0; i < g_nfuncsyms; i++) functype_index(g_funcsyms[i]->ty);
    memset(&sec, 0, sizeof sec); uleb(&sec, g_nftypes);
    for (int i = 0; i < g_nftypes; i++) { const char* k = g_ftypes[i]; bput(&sec, 0x60); int c = (int)(strchr(k, ':') - k); uleb(&sec, c);
        for (int j = 0; j < c; j++) bput(&sec, k[j] == 'I' ? 0x7e : 0x7f);
        char r = k[c + 1]; if (r == 'v') uleb(&sec, 0); else { uleb(&sec, 1); bput(&sec, r == 'I' ? 0x7e : 0x7f); } }
    bput(out, 1); uleb(out, sec.n); bwrite(out, sec.p, sec.n); free(sec.p);
    /* imports */
    memset(&sec, 0, sizeof sec); uleb(&sec, nimp + 2);
    uleb(&sec, 3); bwrite(&sec, "env", 3); uleb(&sec, 6); bwrite(&sec, "memory", 6); bput(&sec, 2); bput(&sec, 0); uleb(&sec, 0);
    uleb(&sec, 3); bwrite(&sec, "env", 3); uleb(&sec, 5); bwrite(&sec, "table", 5); bput(&sec, 1); bput(&sec, 0x70); bput(&sec, 0); uleb(&sec, 0);
    for (int i = 0; i < g_nfuncsyms; i++) if (!g_funcsyms[i]->defined) { Sym* s = g_funcsyms[i]; char nm[300]; int n = snprintf(nm, sizeof nm, "jit_%s", s->id->name);
        uleb(&sec, 3); bwrite(&sec, "env", 3); uleb(&sec, n); bwrite(&sec, nm, n); bput(&sec, 0); uleb(&sec, functype_index(s->ty)); }
    bput(out, 2); uleb(out, sec.n); bwrite(out, sec.p, sec.n); free(sec.p);
    /* functions */
    memset(&sec, 0, sizeof sec); uleb(&sec, g_ndefs); for (int d = 0; d < g_ndefs; d++) uleb(&sec, functype_index(g_defs[d].sym->ty));
    bput(out, 3); uleb(out, sec.n); bwrite(out, sec.p, sec.n); free(sec.p);
    /* exports */
    memset(&sec, 0, sizeof sec); int nexp = 0; for (int d = 0; d < g_ndefs; d++) if (!g_defs[d].sym->is_static) nexp++;
    uleb(&sec, nexp);
    for (int d = 0; d < g_ndefs; d++) if (!g_defs[d].sym->is_static) { Ident* id = g_defs[d].sym->id; uleb(&sec, id->len); bwrite(&sec, id->name, id->len); bput(&sec, 0); uleb(&sec, nimp + d); }
    bput(out, 7); uleb(out, sec.n); bwrite(out, sec.p, sec.n); free(sec.p);
    /* code */
    memset(&sec, 0, sizeof sec); uleb(&sec, g_ndefs); size_t total = 0;
    for (int d = 0; d < g_ndefs; d++) { uleb(&sec, g_defs[d].body.n); bwrite(&sec, g_defs[d].body.p, g_defs[d].body.n); total += g_defs[d].body.n; }
    bput(out, 10); uleb(out, sec.n); bwrite(out, sec.p, sec.n); free(sec.p);
    gbacc_last_stats = (gbacc_stats){ (unsigned)g_ndefs, (unsigned)nimp, (unsigned)nexp, (unsigned)total };
    free(index); free(defidx);
}


/* ------------------------------------------------------------------ split output (multi-module)
 * A large cartridge does not fit one module (SPEC 21.6: a module is at most 4 MB and a code_load takes
 * at most 256 exports), so the functions are cut into windows of `per_module` consecutive entries of the
 * caller's function order. Each window becomes its own module that exports exactly its functions. A call
 * to a function defined in another window goes through a small stub inside the module that does
 * `return_call_indirect` on the table slot the runtime keeps at `slot_addr + 4 * function_index`
 * (filled in by the loader after each vh_code_load). */
static void write_part(Buf* out, unsigned part, unsigned per, size_t* total_body, unsigned* nown_out, unsigned* nstub_out) {
    int nimp = 0; int* index = calloc(g_nfuncsyms + 1, sizeof(int));
    for (int i = 0; i < g_nfuncsyms; i++) if (!g_funcsyms[i]->defined) index[i] = nimp++;
    int* defidx = calloc(g_nfuncsyms + 1, sizeof(int)); for (int i = 0; i < g_nfuncsyms; i++) defidx[i] = -1;
    for (int d = 0; d < g_ndefs; d++) { Sym* sy = g_defs[d].sym; if (sy->fid) defidx[sy->fid - 1] = d; }
    int* own = malloc((g_ndefs + 1) * sizeof(int)); int nown = 0;
    unsigned lo = part * per, hi = lo + per;
    for (int d = 0; d < g_ndefs; d++) { int g1 = g_defs[d].sym->id->gid1; /* statics (the prelude's inline helpers) are copied into every module */
        if (g_defs[d].sym->is_static || (g1 && (unsigned)(g1 - 1) >= lo && (unsigned)(g1 - 1) < hi)) own[nown++] = d; }
    int* ownpos = malloc((g_ndefs + 1) * sizeof(int)); for (int d = 0; d < g_ndefs; d++) ownpos[d] = -1;
    for (int k = 0; k < nown; k++) ownpos[own[k]] = k;
    for (int i = 0; i < g_nfuncsyms; i++) if (g_funcsyms[i]->defined) { int d = defidx[i]; index[i] = d >= 0 && ownpos[d] >= 0 ? nimp + ownpos[d] : -1; }
    /* stubs for the callees outside this window, in first-use order */
    int* stubsym = malloc((g_nfuncsyms + 1) * sizeof(int)); int nstub = 0;
    for (int k = 0; k < nown; k++) { FuncDef* fd = &g_defs[own[k]]; size_t* pp = (size_t*)fd->patches.p;
        for (size_t i = 0; i < fd->patches.n / sizeof(size_t); i++) { uint8_t* at = fd->body.p + pp[i]; uint32_t id = 0; for (int q = 4; q >= 0; q--) id = (id << 7) | (at[q] & 0x7f);
            if (index[id] == -1) { index[id] = nimp + nown + nstub; stubsym[nstub++] = (int)id; } } }
    static const uint8_t hdr[8] = {0, 'a', 's', 'm', 1, 0, 0, 0}; bwrite(out, hdr, 8);
    Buf sec;
    for (int k = 0; k < nown; k++) functype_index(g_defs[own[k]].sym->ty);
    for (int i = 0; i < g_nfuncsyms; i++) functype_index(g_funcsyms[i]->ty);
    memset(&sec, 0, sizeof sec); uleb(&sec, g_nftypes);
    for (int i = 0; i < g_nftypes; i++) { const char* kk = g_ftypes[i]; bput(&sec, 0x60); int c = (int)(strchr(kk, ':') - kk); uleb(&sec, c);
        for (int j = 0; j < c; j++) bput(&sec, kk[j] == 'I' ? 0x7e : 0x7f);
        char r = kk[c + 1]; if (r == 'v') uleb(&sec, 0); else { uleb(&sec, 1); bput(&sec, r == 'I' ? 0x7e : 0x7f); } }
    bput(out, 1); uleb(out, sec.n); bwrite(out, sec.p, sec.n); free(sec.p);
    memset(&sec, 0, sizeof sec); uleb(&sec, nimp + 2);
    uleb(&sec, 3); bwrite(&sec, "env", 3); uleb(&sec, 6); bwrite(&sec, "memory", 6); bput(&sec, 2); bput(&sec, 0); uleb(&sec, 0);
    uleb(&sec, 3); bwrite(&sec, "env", 3); uleb(&sec, 5); bwrite(&sec, "table", 5); bput(&sec, 1); bput(&sec, 0x70); bput(&sec, 0); uleb(&sec, 0);
    for (int i = 0; i < g_nfuncsyms; i++) if (!g_funcsyms[i]->defined) { Sym* sy = g_funcsyms[i]; char nm[300]; int n = snprintf(nm, sizeof nm, "jit_%s", sy->id->name);
        uleb(&sec, 3); bwrite(&sec, "env", 3); uleb(&sec, n); bwrite(&sec, nm, n); bput(&sec, 0); uleb(&sec, functype_index(sy->ty)); }
    bput(out, 2); uleb(out, sec.n); bwrite(out, sec.p, sec.n); free(sec.p);
    memset(&sec, 0, sizeof sec); uleb(&sec, nown + nstub);
    for (int k = 0; k < nown; k++) uleb(&sec, functype_index(g_defs[own[k]].sym->ty));
    for (int k = 0; k < nstub; k++) uleb(&sec, functype_index(g_funcsyms[stubsym[k]]->ty));
    bput(out, 3); uleb(out, sec.n); bwrite(out, sec.p, sec.n); free(sec.p);
    memset(&sec, 0, sizeof sec); int nexp = 0; for (int k = 0; k < nown; k++) if (!g_defs[own[k]].sym->is_static) nexp++;
    uleb(&sec, nexp);
    for (int k = 0; k < nown; k++) if (!g_defs[own[k]].sym->is_static) { Ident* id = g_defs[own[k]].sym->id; uleb(&sec, id->len); bwrite(&sec, id->name, id->len); bput(&sec, 0); uleb(&sec, nimp + k); }
    bput(out, 7); uleb(out, sec.n); bwrite(out, sec.p, sec.n); free(sec.p);
    memset(&sec, 0, sizeof sec); uleb(&sec, nown + nstub); size_t total = 0;
    for (int k = 0; k < nown; k++) { FuncDef* fd = &g_defs[own[k]];
        Buf cp = {0}; bwrite(&cp, fd->body.p, fd->body.n);
        size_t* pp = (size_t*)fd->patches.p;
        for (size_t i = 0; i < fd->patches.n / sizeof(size_t); i++) { uint8_t* at = cp.p + pp[i]; uint32_t id = 0; for (int q = 4; q >= 0; q--) id = (id << 7) | (at[q] & 0x7f); patch5(at, index[id]); }
        uleb(&sec, cp.n); bwrite(&sec, cp.p, cp.n); total += cp.n; free(cp.p); }
    for (int k = 0; k < nstub; k++) { Sym* cs = g_funcsyms[stubsym[k]]; int g1 = cs->id->gid1;
        Buf b = {0}; bput(&b, 0); bput(&b, 0x41); sleb(&b, (int32_t)(g_slot_addr + 4u * (unsigned)(g1 - 1))); bput(&b, 0x28); bput(&b, 2); bput(&b, 0);
        bput(&b, 0x13); uleb(&b, functype_index(cs->ty)); bput(&b, 0); bput(&b, 0x0b);
        uleb(&sec, b.n); bwrite(&sec, b.p, b.n); total += b.n; free(b.p); }
    bput(out, 10); uleb(out, sec.n); bwrite(out, sec.p, sec.n); free(sec.p);
    *total_body = total; *nown_out = nown; *nstub_out = nstub;
    free(index); free(defidx); free(own); free(ownpos); free(stubsym);
}

int gbacc_compile(const gbacc_source* srcs, int nsrcs, const char* sym_addrs, uint8_t** out, size_t* out_len, char* err, size_t errlen) {
    g_err = err; g_errlen = errlen; if (err && errlen) err[0] = 0;
    g_srcs = srcs; g_nsrc = nsrcs; g_si = 0; g_nla = 0; g_atbol = 1; g_scope = 0;
    memset(idtab, 0, sizeof idtab); g_ndefs = 0; g_nfuncsyms = 0; g_nftypes = 0; g_label_epoch = 0;
    if (nsrcs <= 0) return 1;
    g_jb_active = 1;
#ifndef GBACC_NO_SJLJ
    if (setjmp(g_jb)) { g_jb_active = 0; return 1; }
#endif
    src_open(); add_builtin_types(); parse_addrs(sym_addrs);
    parse_toplevel();
    Buf o = {0}; write_module(&o);
    g_jb_active = 0; *out = o.p; *out_len = o.n; return 0;
}

/* Split compile: see write_part. fn_names[i] is the name of function i of the caller's table (its slot is
 * slot_addr + 4 * i); every defined function must be listed. */
int gbacc_compile_split(const gbacc_source* srcs, int nsrcs, const char* sym_addrs, const char* const* fn_names, unsigned nfn,
                        unsigned per_module, unsigned slot_addr, gbacc_module** mods_out, unsigned* nmods_out, char* err, size_t errlen) {
    g_err = err; g_errlen = errlen; if (err && errlen) err[0] = 0;
    g_srcs = srcs; g_nsrc = nsrcs; g_si = 0; g_nla = 0; g_atbol = 1; g_scope = 0;
    memset(idtab, 0, sizeof idtab); g_ndefs = 0; g_nfuncsyms = 0; g_nftypes = 0; g_label_epoch = 0;
    if (nsrcs <= 0 || per_module == 0) return 1;
    g_jb_active = 1; g_slot_addr = slot_addr;
#ifndef GBACC_NO_SJLJ
    if (setjmp(g_jb)) { g_jb_active = 0; return 1; }
#endif
    src_open(); add_builtin_types(); parse_addrs(sym_addrs);
    for (unsigned i = 0; i < nfn; i++) intern(fn_names[i], (int)strlen(fn_names[i]))->gid1 = (int)i + 1;
    parse_toplevel();
    for (int d = 0; d < g_ndefs; d++) if (!g_defs[d].sym->id->gid1 && !g_defs[d].sym->is_static) { g_curline = 0; fatal("function '%s' is not in the function order", g_defs[d].sym->id->name); }
    unsigned nmods = (nfn + per_module - 1) / per_module;
    gbacc_module* mods = calloc(nmods ? nmods : 1, sizeof *mods);
    unsigned fns = 0, imps = 0, exps = 0; size_t body = 0;
    for (unsigned m = 0; m < nmods; m++) {
        Buf o = {0}; size_t tb = 0; unsigned nown = 0, nstub = 0; write_part(&o, m, per_module, &tb, &nown, &nstub);
        mods[m].wasm = o.p; mods[m].len = o.n; mods[m].first = m * per_module; mods[m].count = nown; mods[m].stubs = nstub;
        fns += nown; body += tb; exps += nown; }
    gbacc_last_stats = (gbacc_stats){ fns, 0, exps, (unsigned)body };
    g_jb_active = 0; *mods_out = mods; *nmods_out = nmods; return 0;
}
