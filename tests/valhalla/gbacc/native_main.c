#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef struct { uint32_t R[16]; uint32_t cpsr; unsigned long long cyc; uint8_t b[8]; uint16_t h[4]; int16_t s[4]; int8_t sb[4]; } St;
St st; uint32_t counter, hooked; void (*hook)(uint32_t);
uint32_t helper(uint32_t x) { return x * 3u + 1u; }
static void hk(uint32_t x) { counter += x * 2u; }
uint32_t t_arith(uint32_t, uint32_t), t_mem(uint32_t, uint32_t), t_flow(uint32_t), t_dense(uint32_t), t_call(uint32_t), t_tail_run(uint32_t);
int main(void) {
    uint32_t seeds[] = {0, 1, 2, 3, 5, 7, 0x80, 0x81, 0x85, 0xffffffffu, 0x80000000u, 12345u, 99999u, 0x7fffffffu};
    int n = sizeof seeds / sizeof *seeds; hook = hk;
    for (int i = 0; i < n; i++) for (int j = 0; j < n; j++) {
        printf("%08x ", t_arith(seeds[i], seeds[j])); printf("%08x ", t_mem(seeds[i], seeds[j]));
        if (j < 8) { printf("%08x ", t_flow(seeds[i] + j)); printf("%08x ", t_dense(seeds[i] % 20 + j)); printf("%08x ", t_call(seeds[i] + j)); }
        printf("\n"); }
    printf("%08x\n", t_tail_run(1000));
    for (int i = 0; i < 16; i++) printf("%x ", st.R[i]); printf("%x\n", st.cpsr);
    return 0; }
