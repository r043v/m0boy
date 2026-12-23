#include "../../common/runtime/armv4t_bus.h"
#include <stdio.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); return 1; } } while (0)

typedef struct { uint8_t bytes[512]; unsigned fetches, reads, writes; } Memory;
static int access_memory(void *ctx, uint32_t addr, unsigned size, unsigned flags, uint32_t *v)
{
    Memory *mem = ctx;
    if (addr >= sizeof mem->bytes) return 0;
    addr &= ~(size - 1);
    if (flags & A4_WRITE) {
        ++mem->writes;
        for (unsigned i = 0; i < size; ++i) mem->bytes[addr+i] = (uint8_t)(*v >> (8*i));
    } else {
        if (flags & A4_FETCH) ++mem->fetches;
        else ++mem->reads;
        *v = 0;
        for (unsigned i = 0; i < size; ++i) *v |= (uint32_t)mem->bytes[addr+i] << (8*i);
    }
    return 1;
}

static int exercise(Armv4tModel model)
{
    Memory mem = {0};
    Armv4tBus bus = {&mem, access_memory, NULL, NULL, 0};
    Armv4tState cpu;
    armv4t_reset(&cpu, model, 0);
    cpu.r[13] = 512;
    uint32_t program[] = {
        0xe3a00021, 0xe3a01080, 0xe3a02007, 0xe5812000, // r0=33, r1=128, r2=7, store
        0xe12fff10, 0, 0, 0,                         // BX r0
        0x3302680b, 0x2400b508, 0xbc103409, 0x47282540, // LDR, ADD, PUSH, MOV, ADD, POP, MOV, BX
    };
    for (unsigned i = 0; i < sizeof program / sizeof *program; ++i)
        access_memory(&mem, i*4, 4, A4_WRITE, &program[i]);
    Memory other = mem;
    Armv4tBus direct = {&other, access_memory, NULL, NULL, 0};
    Armv4tState result = cpu;
    for (unsigned i = 0; i < 13; ++i) {
        uint32_t pc = cpu.r[15];
        CHECK(pc < sizeof program);
        uint32_t w = program[pc/4];
        Armv4tExit x = armv4t_step(&cpu, &bus);
        Armv4tExit y = result.cpsr & A4_T ?
            armv4t_run_thumb(&result, &direct, armv4t_thumb((uint16_t)(w >> ((pc & 2) * 8)))) :
            armv4t_run_arm(&result, &direct, armv4t_arm(w));
        CHECK(x == y && !memcmp(&cpu, &result, sizeof cpu));
        CHECK(!memcmp(mem.bytes, other.bytes, sizeof mem.bytes));
    }
    CHECK(cpu.r[15] == 64 && !(cpu.cpsr & A4_T) && cpu.r[4] == 9 && cpu.r[13] == 508);
    CHECK(mem.fetches == 13 && other.fetches == 0 && mem.reads == 2);
    CHECK(armv4t_run_arm(&cpu, &bus, armv4t_arm(0xe5916001)) == A4_NEXT);
    CHECK(cpu.r[6] == 0x07000000);
    cpu.r[1] = 512;
    cpu.cpsr &= ~A4_Z;
    CHECK(armv4t_run_arm(&cpu, &bus, armv4t_arm(0x04916004)) == A4_NEXT);
    CHECK(armv4t_run_arm(&cpu, &bus, armv4t_arm(0xe4916004)) == A4_TRAP);
    CHECK(cpu.r[1] == (model == ARMV4T_ARM7TDMI ? 516u : 512u) && cpu.r[15] == 16 && cpu.r[14] == 80);
    armv4t_restore(&cpu, 512);
    CHECK(armv4t_step(&cpu, &bus) == A4_TRAP && cpu.r[14] == 516 && cpu.r[15] == 12);
    armv4t_restore(&cpu, 64);
    armv4t_exchange(&cpu, 65);
    CHECK(armv4t_run_thumb(&cpu, &bus, armv4t_thumb(0xf000)) == A4_NEXT && cpu.r[14] == 68);
    CHECK(armv4t_run_thumb(&cpu, &bus, armv4t_thumb(0xf802)) == A4_REDIRECT);
    CHECK(cpu.r[15] == 72 && cpu.r[14] == 69);
    CHECK(armv4t_run_thumb(&cpu, &bus, armv4t_thumb(0xdf01)) == A4_TRAP);
    CHECK(cpu.r[15] == 8 && cpu.r[14] == 74 && !(cpu.cpsr & A4_T));
    CHECK(armv4t_run_arm(&cpu, &bus, armv4t_arm(0xe1b0f00e)) == A4_REDIRECT);
    CHECK(cpu.r[15] == 74 && (cpu.cpsr & A4_T));
    armv4t_exchange(&cpu, 64);
    cpu.r[2] = 5;
    cpu.r[3] = 0xffffffff;
    armv4t_run_arm(&cpu, &bus, armv4t_arm(0xe0c14293));
    CHECK(cpu.r[1] == UINT32_MAX && cpu.r[4] == 0xfffffffbu);
    for (unsigned h = 0; h <= 65535; ++h) {
        armv4t_reset(&cpu, model, 0);
        cpu.cpsr |= A4_T;
        CHECK(armv4t_run_thumb(&cpu, &bus, armv4t_thumb(h)) <= A4_TRAP);
    }
    uint32_t w = 17;
    for (unsigned i = 0; i < 250000; ++i) {
        w = w * 1664525u + 1013904223u;
        armv4t_reset(&cpu, model, 0);
        CHECK(armv4t_run_arm(&cpu, &bus, armv4t_arm((w & 0x0fffffffu) | 0xe0000000u)) <= A4_TRAP);
    }
    return 0;
}

static int transfer_test(Armv4tModel model)
{
    Memory mem = {0};
    Armv4tBus bus = {&mem, access_memory, NULL, NULL, 0};
    Armv4tState cpu;
    for (unsigned i = 0; i < 4; ++i) {
        /* LDMIA r1{!}, {r0,r1,r2}: fault after loading the base. */
        armv4t_reset(&cpu, model, 0);
        cpu.r[15] = 32;
        cpu.r[1] = 504;
        cpu.r[2] = 99;
        mem.bytes[504] = 7;
        mem.bytes[508] = 8;
        Armv4tExit result;
        if (i == 3) {
            cpu.cpsr |= A4_T;
            result = armv4t_run_thumb(&cpu, &bus, armv4t_thumb(0xc907));
        } else {
            uint32_t op = i == 0 ? 0xe8910007 : i == 1 ? 0xe8b10007 : 0xe8a10007;
            result = armv4t_run_arm(&cpu, &bus, armv4t_arm(op));
        }
        CHECK(result == A4_TRAP && cpu.r[15] == 16 && cpu.r[14] == 40);
        CHECK(cpu.r[1] == (i && model == ARMV4T_ARM7TDMI ? 516u : 504u));
        CHECK(cpu.r[2] == 99);
        if (i == 2) CHECK(mem.writes == 2);
        else CHECK(cpu.r[0] == 7);
    }
    /* STR r0, [sp, #-4]! must never update the Abort stack. */
    armv4t_reset(&cpu, model, 0);
    cpu.r[13] = 516;
    CHECK(armv4t_run_arm(&cpu, &bus, armv4t_arm(0xe52d0004)) == A4_TRAP);
    CHECK(cpu.r[13] == 0);
    armv4t_restore(&cpu, 0);
    CHECK(cpu.r[13] == (model == ARMV4T_ARM7TDMI ? 512u : 516u));
    /* STR, STRT and STM store the instruction address plus twelve. */
    const uint32_t stores[] = {0xe581f000, 0xe4a1f004, 0xe8818000};
    for (unsigned i = 0; i < 3; ++i) {
        armv4t_reset(&cpu, model, 0);
        cpu.r[15] = 32;
        cpu.r[1] = 128;
        uint32_t value = 0;
        mem.bytes[128] = 0;
        CHECK(armv4t_run_arm(&cpu, &bus, armv4t_arm(stores[i])) == A4_NEXT);
        CHECK(access_memory(&mem, 128, 4, 0, &value) && value == 44);
    }
    return 0;
}

int main(void)
{
    return transfer_test(ARMV4T_ARM920T) || transfer_test(ARMV4T_ARM7TDMI) ||
           exercise(ARMV4T_ARM7TDMI) || exercise(ARMV4T_ARM920T);
}
