#include "../../common/runtime/armv4t_alu.h"
#include <stdio.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); return 1; } } while (0)

int main(void)
{
    static const uint32_t values[] = {0, 1, 2, 0x7ffffffe, 0x7fffffff, 0x80000000,
                                      0x80000001, 0xfffffffe, 0xffffffff, 0x956123ab};
    for (unsigned f = 0; f < 16; ++f) {
        int n = f >> 3, z = f >> 2 & 1, c = f >> 1 & 1, v = f & 1;
        int expected[] = {z,!z,c,!c,n,!n,v,!v,c && !z,!c || z,n == v,n != v,
                          !z && n == v,z || n != v,1,0};
        for (unsigned i = 0; i < 16; ++i) CHECK(armv4t_pass(i, f << 28) == expected[i]);
    }
    for (unsigned i = 0; i < sizeof values / sizeof *values; ++i)
    for (unsigned c = 0; c < 2; ++c) {
        uint32_t x = values[i];
        for (unsigned type = 0; type <= A4_ROR; ++type) {
            uint32_t value = x, carry = c;
            for (unsigned n = 0; n < 256; ++n) {
                Armv4tShift s = armv4t_shift(x, type, n, c * A4_C);
                CHECK(s.value == value && s.carry == carry * A4_C);
                carry = type == A4_LSL ? value >> 31 : value & 1;
                if (type == A4_LSL) value <<= 1;
                else value = (value >> 1) | (type == A4_ASR ? value & A4_N :
                                             type == A4_ROR ? carry << 31 : 0);
            }
        }
        Armv4tShift rr = armv4t_shift(x, A4_RRX, 0, c * A4_C);
        CHECK(rr.value == (x >> 1 | c << 31) && rr.carry == (x & 1) * A4_C);
        for (unsigned j = 0; j < sizeof values / sizeof *values; ++j) {
            uint32_t y = values[j];
            Armv4tShift rhs = {y, 0};
            for (int sub = 0; sub <= 1; ++sub) {
                Armv4tResult r = armv4t_alu(sub ? A4_SBC : A4_ADC, x, rhs, c * A4_C);
                int64_t a = (int32_t)x, b = (int32_t)y;
                int64_t signed_result = sub ? a - b + c - 1 : a + b + c;
                int64_t unsigned_result = sub ? (int64_t)x - y + c - 1 : (int64_t)x + y + c;
                CHECK(r.value == (uint32_t)unsigned_result);
                CHECK(!!(r.nzcv & A4_V) == (signed_result < INT32_MIN || signed_result > INT32_MAX));
                CHECK(!!(r.nzcv & A4_C) == (sub ? unsigned_result >= 0 : unsigned_result > UINT32_MAX));
                CHECK(!!(r.nzcv & A4_N) == (r.value > INT32_MAX));
                CHECK(!!(r.nzcv & A4_Z) == !r.value);
            }
        }
    }
    return 0;
}
