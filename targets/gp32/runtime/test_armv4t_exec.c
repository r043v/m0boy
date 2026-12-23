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

static int register_list_test(Armv4tModel model)
{
    // Store opcodes with r1 as base. Toggle L to exercise the matching load.
    static const struct {
        uint32_t op;
        unsigned address, words, base_slot, stored_base, final_base;
    } cases[] = {
        {0xe8a10006, 256, 2, 0, 256, 264}, // STMIA r1!, {r1,r2}
        {0xe9a10007, 260, 3, 1, 268, 268}, // STMIB r1!, {r0-r2}
        {0xe8210003, 252, 2, 1, 248, 248}, // STMDA r1!, {r0,r1}
        {0xe9210007, 244, 3, 1, 244, 244}, // STMDB r1!, {r0-r2}
        {0xe8810003, 256, 2, 1, 256, 256}, // STMIA without writeback
        {0xc106,     256, 2, 0, 256, 264},
        {0xc107,     256, 3, 1, 268, 268},
        {0xc103,     256, 2, 1, 264, 264},
        // Empty lists transfer PC once but adjust the base by 16 words.
        {0xe8a10000, 256, 1, 0,  44, 320},
        {0xe9210000, 192, 1, 0,  44, 192},
        {0xc100,     256, 1, 0,  38, 320},
    };
    for (unsigned i = 0; i < sizeof cases / sizeof *cases; ++i) {
        Memory mem = {0};
        Armv4tBus bus = {&mem, access_memory, NULL, NULL, 0};
        Armv4tState cpu;
        uint32_t op = cases[i].op;
        int thumb = op <= UINT16_MAX;
        int empty = cases[i].words == 1;
        unsigned slot = cases[i].address + 4 * cases[i].base_slot;
        armv4t_reset(&cpu, model, 0);
        cpu.r[15] = 32;
        if (thumb) cpu.cpsr |= A4_T;
        cpu.r[1] = 256;
        Armv4tExit result = thumb ? armv4t_run_thumb(&cpu, &bus, armv4t_thumb(op)) :
                                   armv4t_run_arm(&cpu, &bus, armv4t_arm(op));
        CHECK(result == A4_NEXT && cpu.r[1] == cases[i].final_base);
        CHECK(mem.writes == cases[i].words && !mem.reads);
        uint32_t value = 0;
        CHECK(access_memory(&mem, slot, 4, 0, &value) && value == cases[i].stored_base);
        value = 128;
        CHECK(access_memory(&mem, slot, 4, A4_WRITE, &value));
        mem.reads = mem.writes = 0;
        cpu.r[1] = 256;
        result = thumb ? armv4t_run_thumb(&cpu, &bus, armv4t_thumb(op | 0x800)) :
                         armv4t_run_arm(&cpu, &bus, armv4t_arm(op | 0x100000));
        CHECK(mem.reads == cases[i].words && !mem.writes);
        CHECK(result == (empty ? A4_REDIRECT : A4_NEXT));
        CHECK(cpu.r[1] == (empty ? cases[i].final_base : 128));
        CHECK(!empty || cpu.r[15] == 128);
        CHECK(!!(cpu.cpsr & A4_T) == thumb);
    }
    return 0;
}

static int empty_stack_test(Armv4tModel model)
{
    Memory mem = {0};
    Armv4tBus bus = {&mem, access_memory, NULL, NULL, 0};
    Armv4tState cpu;
    armv4t_reset(&cpu, model, 0);
    cpu.cpsr |= A4_T;
    cpu.r[15] = 32;
    cpu.r[13] = 256;
    cpu.r[14] = 99;
    CHECK(armv4t_run_thumb(&cpu, &bus, armv4t_thumb(0xb400)) == A4_NEXT);
    CHECK(cpu.r[13] == 192 && mem.writes == 1 && !mem.reads);
    uint32_t word = 0;
    CHECK(access_memory(&mem, 192, 4, 0, &word) && word == 38); /* pc + 6 */
    word = 130;
    CHECK(access_memory(&mem, 192, 4, A4_WRITE, &word));
    CHECK(armv4t_run_thumb(&cpu, &bus, armv4t_thumb(0xbc00)) == A4_REDIRECT);
    CHECK(mem.reads == 2 && mem.writes == 2 && cpu.r[13] == 256);
    CHECK(cpu.r[15] == 130 && cpu.r[14] == 99 && (cpu.cpsr & A4_T));

    /* cmpp r0, r0: with r15 as destination, comparisons restore the status. */
    armv4t_reset(&cpu, model, 0);
    cpu.r[15] = 64;
    CHECK(armv4t_bank(cpu.cpsr));
    cpu.spsr[armv4t_bank(cpu.cpsr)] = A4_N | 0x1f;
    CHECK(armv4t_run_arm(&cpu, &bus, armv4t_arm(0xe150f000)) == A4_NEXT);
    CHECK(cpu.cpsr == (A4_N | 0x1f) && cpu.r[15] == 68);
    CHECK(armv4t_run_arm(&cpu, &bus, armv4t_arm(0xe150f000)) == A4_NEXT);
    CHECK((cpu.cpsr & 0x1f) == 0x1f && (cpu.cpsr & A4_Z));
    return 0;
}

typedef struct { unsigned count, address[4], flags[4]; uint32_t data[4]; } FaultBus;

static int fault_second(void *ctx, uint32_t addr, unsigned size, unsigned flags, uint32_t *v)
{
    FaultBus *trace = ctx;
    unsigned i = trace->count++;
    if (i >= 4 || size != 4) return 0;
    trace->address[i] = addr;
    trace->flags[i] = flags;
    if (!(flags & A4_WRITE)) *v = 80 + i;
    trace->data[i] = *v;
    return i != 1;
}

static int middle_abort_test(Armv4tModel model)
{
    for (unsigned store = 0; store < 2; ++store) {
        FaultBus trace = {0};
        Armv4tBus bus = {&trace, fault_second, NULL, NULL, 0};
        Armv4tState cpu;
        armv4t_reset(&cpu, model, 0);
        cpu.r[15] = 32;
        cpu.r[0] = 10;
        cpu.r[1] = 11;
        cpu.r[2] = 12;
        cpu.r[3] = 256;
        // STMIA/LDMIA r3!, {r0,r1,r2,pc}
        uint32_t op = store ? 0xe8a38007 : 0xe8b38007;
        CHECK(armv4t_run_arm(&cpu, &bus, armv4t_arm(op)) == A4_TRAP);
        CHECK(trace.count == (model == ARMV4T_ARM7TDMI ? 4u : 2u));
        for (unsigned i = 0; i < trace.count; ++i) {
            CHECK(trace.address[i] == 256 + 4*i);
            CHECK(trace.flags[i] == ((store ? A4_WRITE : 0) | (i ? A4_SEQUENTIAL : 0)));
            if (store) CHECK(trace.data[i] == (i == 3 ? 44 : 10+i));
        }
        CHECK(cpu.r[0] == (store ? 10 : 80) && cpu.r[1] == 11 && cpu.r[2] == 12);
        CHECK(cpu.r[3] == (model == ARMV4T_ARM7TDMI ? 272 : 256));
        CHECK(cpu.r[15] == 16 && cpu.r[14] == 40);
    }
    return 0;
}

static int fiq_abort_test(Armv4tModel model)
{
    for (unsigned pc = 0; pc < 2; ++pc) {
        FaultBus trace = {0};
        Armv4tBus bus = {&trace, fault_second, NULL, NULL, 0};
        Armv4tState cpu;
        armv4t_reset(&cpu, model, 0);
        cpu.r[8] = 18;
        cpu.r[9] = 19;
        armv4t_status(&cpu, A4_FIQ | A4_I | A4_F);
        cpu.spsr[armv4t_bank(A4_FIQ)] = A4_USR | A4_T;
        cpu.r[8] = 28;
        cpu.r[9] = 29;
        cpu.r[13] = 256;
        cpu.r[15] = 32;
        // LDMIA sp, {r8,r9,r10}^ or LDMIA sp!, {r8,r9,pc}^
        uint32_t op = pc ? 0xe8fd8300 : 0xe8dd0700;
        CHECK(armv4t_run_arm(&cpu, &bus, armv4t_arm(op)) == A4_TRAP);
        CHECK(cpu.r[15] == 16 && cpu.r[14] == 40 && (cpu.cpsr & 31) == A4_ABT);
        CHECK(cpu.r[8] == (pc ? 18 : 80) && cpu.r[9] == 19);
        armv4t_restore(&cpu, 32);
        CHECK(cpu.cpsr == (A4_FIQ | A4_I | A4_F));
        CHECK(cpu.r[8] == (pc ? 80 : 28) && cpu.r[9] == 29);
        CHECK(cpu.r[13] == (pc && model == ARMV4T_ARM7TDMI ? 268 : 256));
        CHECK(cpu.spsr[armv4t_bank(A4_FIQ)] == (A4_USR | A4_T));
    }
    return 0;
}

int main(void)
{
    return fiq_abort_test(ARMV4T_ARM920T) || fiq_abort_test(ARMV4T_ARM7TDMI) ||
           empty_stack_test(ARMV4T_ARM920T) || empty_stack_test(ARMV4T_ARM7TDMI) ||
           middle_abort_test(ARMV4T_ARM920T) || middle_abort_test(ARMV4T_ARM7TDMI) ||
           register_list_test(ARMV4T_ARM920T) || register_list_test(ARMV4T_ARM7TDMI) ||
           transfer_test(ARMV4T_ARM920T) || transfer_test(ARMV4T_ARM7TDMI) ||
           exercise(ARMV4T_ARM7TDMI) || exercise(ARMV4T_ARM920T);
}
