/* Test program for gbacc: the same file is compiled by clang (native) and by gbacc (wasm in node);
 * results must match. Uses only the subset the emitter produces. */
#include <stdint.h>
typedef struct { uint32_t R[16]; uint32_t cpsr; unsigned long long cyc; uint8_t b[8]; uint16_t h[4]; int16_t s[4]; int8_t sb[4]; } St;
extern St st;
extern uint32_t helper(uint32_t);
extern void (*hook)(uint32_t);
extern uint32_t hooked;
extern uint32_t counter;
static inline uint32_t cflag(void) { return (st.cpsr & (1u << 29)) ? 1u : 0u; }

uint32_t t_arith(uint32_t a, uint32_t b) {
    int32_t x = (int32_t)a, y = (int32_t)b;
    uint32_t r = a * 3u + (b ^ 0x55u) - (a >> 3) + (a << 2);
    r += (uint32_t)(x >> 5) + (uint32_t)(y / 7) + (b ? a / b : 0) + (b ? a % b : 0);
    r ^= (x < y) + (a < b) * 2 + (x <= y) * 4 + (a >= b) * 8;
    r += (uint32_t)((int64_t)x * (int64_t)y >> 17);
    r += (uint32_t)(((uint64_t)a * b) >> 32);
    r += (uint8_t)a + (int8_t)b + (uint16_t)(a >> 4) + (int16_t)(b >> 4);
    return r;
}
uint32_t t_mem(uint32_t a, uint32_t b) {
    st.R[a & 15u] = b;
    st.R[(a + 1u) & 15u] += a;
    st.R[3] -= 1u;
    st.h[a & 3u] = (uint16_t)b;
    st.s[b & 3u] = (int16_t)a;
    st.sb[a & 3u] = (int8_t)b;
    st.b[b & 7u] = (uint8_t)(a >> 3);
    st.cyc += a;
    st.cyc = st.cyc * 3ull + b;
    st.R[5]++; ++st.R[6]; st.R[7]--; st.b[1]++;
    uint32_t i = st.R[2]++;
    uint32_t j = ++st.R[2];
    uint32_t sum = i + j;
    for (int k = 0; k < 16; k++) sum += st.R[k] * (uint32_t)(k + 1);
    sum += st.h[a & 3u] + st.s[b & 3u] + st.sb[a & 3u] + st.b[b & 7u] + (uint32_t)st.cyc + (uint32_t)(st.cyc >> 32);
    uint32_t* p = &st.R[4];
    sum += p[1] + *p;
    return sum + cflag();
}
uint32_t t_flow(uint32_t n) {
    uint32_t acc = 0u, i = 0u;
    uint32_t _blk = 0u;
    if (n & 0x80u) { n &= 0x7fu; goto L_skip; }
    switch (n & 7u) {
    case 0: acc += 100u; break;
    case 1: acc += 1u;
    case 2: acc += 2u; break;
    case 3: case 4: acc += 30u; break;
    case 7: acc += 7u; goto L_back;
    default: acc += 55u; break;
    }
L_loop:
    acc += i * 3u + _blk;
    i++;
    if (i < 10u) goto L_loop;
    if (acc & 1u) goto L_odd;
    acc ^= 0x1234u;
L_odd:
    acc += 1u;
L_skip:
    acc = acc * 5u + 1u;
L_back:
    while (n) { acc += n; n >>= 1; if (acc > 100000u) break; if (n & 1u) continue; acc ^= 1u; }
    do { acc += 3u; } while (acc & 3u);
    return acc;
}
uint32_t t_dense(uint32_t v) {
    uint32_t r = 0;
    switch (v) { case 10: r = 1; break; case 11: r = 2; break; case 12: r = 3; break; case 13: r = 4; break; case 15: r = 6; break; default: r = 99; }
    return r;
}
uint32_t t_call(uint32_t a) {
    uint32_t r = helper(a) + helper(helper(a));
    if (a & 1u) { hooked = a; if (hook) hook(a); }
    counter += (a > 5u && a < 100u) || (a == 3u && !(a & 4u));
    r += (a > 3u) ? helper(2u) : 7u;
    return r + counter + hooked;
}
void t_tail(uint32_t n) {
    if (n == 0u) return;
    counter += 1u;
    __attribute__((musttail)) return t_tail(n - 1u);
}
uint32_t t_tail_run(uint32_t n) { counter = 0; t_tail(n); return counter; }
