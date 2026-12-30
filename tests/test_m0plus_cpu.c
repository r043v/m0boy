/* the checks are asserts: kept in a release build */
#undef NDEBUG
#include "m0_cpu.h"
#include "m0_machine.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    uint8_t flash[64];
    uint8_t ram[256];
    uint32_t elapsed;
} Board;
static uint32_t read_bus(void *context, uint32_t address, unsigned width) {
    Board *b = context;
    const uint8_t *p = 0;
    if (address >= 0x4000 && address + width <= 0x4000 + sizeof b->flash)
        p = b->flash + address - 0x4000;
    if (address >= 0x20000000 && address + width <= 0x20000000 + sizeof b->ram)
        p = b->ram + address - 0x20000000;
    assert(p);
    uint32_t value = 0;
    for (unsigned i = 0; i < width; ++i) value |= (uint32_t)p[i] << (8 * i);
    return value;
}
static void write_bus(void *context, uint32_t address, uint32_t value, unsigned width) {
    Board *b = context;
    assert(address >= 0x20000000 && address + width <= 0x20000100);
    uint8_t *p = b->ram + address - 0x20000000;
    for (unsigned i = 0; i < width; ++i) p[i] = (uint8_t)(value >> (8 * i));
}
static void event(void *context, M0Cpu *cpu, uint32_t cycles) {
    Board *b = context;
    b->elapsed += cycles;
    assert(b->elapsed == cpu->cycles);
}
static void half(Board *b, unsigned offset, uint16_t op) {
    b->flash[offset] = (uint8_t)op;
    b->flash[offset + 1] = (uint8_t)(op >> 8);
}
static void word(Board *b, unsigned offset, uint32_t value) {
    half(b, offset, (uint16_t)value);
    half(b, offset + 2, (uint16_t)(value >> 16));
}
int main(void) {
    Board b = {0}; M0Cpu m;
    word(&b, 0, 0x200000fc); word(&b, 4, 0x4009);
    half(&b, 8, 0x2005);  /* movs r0, #5 */
    half(&b, 10, 0x2103); /* movs r1, #3 */
    half(&b, 12, 0x1840); /* adds r0, r0, r1 */
    half(&b, 14, 0x3002); /* adds r0, #2 */
    half(&b, 16, 0x9000); /* str r0, [sp] */
    half(&b, 18, 0x9a00); /* ldr r2, [sp] */
    half(&b, 20, 0x2a0a); /* cmp r2, #10 */
    half(&b, 22, 0xd101); /* bne failure */
    half(&b, 24, 0xe7fe); /* b self */
    half(&b, 28, 0xbe00); /* failure: bkpt */
    m0_cpu_reset(&m, &b, read_bus, write_bus, event, 0x4000);
    assert(!m.fault && m.r[13] == 0x200000fc && m.r[15] == 0x4008);
    for (unsigned i = 0; i < 9; ++i) m0_cpu_step(&m);
    assert(!m.fault && m.r[0] == 10 && m.r[2] == 10 && m.z);
    assert(m.r[15] == 0x4018 && read_bus(&b, 0x200000fc, 4) == 10);
    m0_cpu_step(&m);
    assert(m.r[15] == 0x4018 && b.elapsed == m.cycles);
    /* SVC stacks the interrupted state, executes the vector, and returns
     * through BX LR. The handler changes saved r0 in its stack frame. */
    half(&b, 32, 0xdf00);
    word(&b, 44, 0x4031);
    half(&b, 48, 0x204d); /* movs r0, #77 */
    half(&b, 50, 0x9000); /* str r0, [sp] */
    half(&b, 52, 0x4770); /* bx lr */
    m0_cpu_reset(&m, &b, read_bus, write_bus, 0, 0x4000);
    m.r[15] = 0x4020;
    for (unsigned i = 0; i < 4; ++i) m0_cpu_step(&m);
    assert(!m.fault && m.exception == 0 && m.r[15] == 0x4022 &&
           m.r[13] == 0x200000fc && m.r[0] == 77);
    {
        uint8_t image[128] = {0};
        M0Machine machine;
        image[1] = 0x01; image[3] = 0x20; /* stack = 0x20000100 */
        image[4] = 9; image[5] = 0x40;   /* reset = 0x4009 */
        image[60] = 0x41; image[61] = 0x40; /* SysTick vector = 0x4041 */
        image[8] = 0x00; image[9] = 0xbf; /* NOP */
        image[64] = 0x2a; image[65] = 0x20; /* MOVS r0,#42 */
        image[66] = 0x00; image[67] = 0x90; /* STR r0,[sp] */
        image[68] = 0x70; image[69] = 0x47; /* BX LR */
        m0_machine_init(&machine, image, sizeof image, 0x4000, 0x20000000);
        m0_machine_write(&machine, 0xe000ed04, 1u << 26, 4);
        m0_cpu_step(&machine.cpu);
        assert(machine.cpu.exception == 15 && machine.cpu.r[15] == 0x4040);
        for (unsigned i = 0; i < 3; ++i) m0_cpu_step(&machine.cpu);
        assert(!machine.cpu.fault && machine.cpu.exception == 0 &&
               machine.cpu.r[0] == 42 && machine.cpu.r[15] == 0x400a);
    }
    {
        /* POP {r4, pc} that returns from an exception unstacks the frame
         * from the SP it leaves, not from the one it started with. */
        uint8_t image[128] = {0};
        M0Machine machine;
        image[1] = 0x01; image[3] = 0x20;
        image[4] = 9; image[5] = 0x40;
        image[60] = 0x41; image[61] = 0x40;                 /* SysTick vector = 0x4041 */
        image[8] = 0x21; image[9] = 0x20;                   /* MOVS r0,#33 */
        image[10] = 0x00; image[11] = 0xbf;                 /* NOP: resumes here */
        image[64] = 0x10; image[65] = 0xb5;                 /* PUSH {r4, lr} */
        image[66] = 0x10; image[67] = 0xbd;                 /* POP {r4, pc} */
        m0_machine_init(&machine, image, sizeof image, 0x4000, 0x20000000);
        m0_cpu_step(&machine.cpu);
        m0_machine_write(&machine, 0xe000ed04, 1u << 26, 4);
        m0_cpu_step(&machine.cpu);                          /* NOP, then the SysTick entry */
        assert(machine.cpu.exception == 15 && machine.cpu.r[15] == 0x4040);
        m0_cpu_step(&machine.cpu); m0_cpu_step(&machine.cpu);
        assert(!machine.cpu.fault && machine.cpu.exception == 0 && machine.cpu.r[0] == 33 &&
               machine.cpu.r[13] == 0x20000100 && machine.cpu.r[15] == 0x400c);
    }
    {
        /* Translated blocks put cycles on the clock before the machine ticks
         * them: SysTick's VAL read must count them, across a reload too. */
        uint8_t image[64] = {0};
        M0Machine machine;
        image[1] = 0x01; image[3] = 0x20; image[4] = 9; image[5] = 0x40;
        m0_machine_init(&machine, image, sizeof image, 0x4000, 0x20000000);
        m0_machine_write(&machine, 0xe000e014, 999, 4);
        m0_machine_write(&machine, 0xe000e018, 0, 4);
        m0_machine_write(&machine, 0xe000e010, 1, 4);
        machine.cpu.cycles += 10;
        assert(m0_machine_read(&machine, 0xe000e018, 4) == 990);
        machine.cpu.cycles += 990;                          /* exactly one period: reaches 0 */
        assert(m0_machine_read(&machine, 0xe000e018, 4) == 0);
        machine.cpu.cycles += 5;
        assert(m0_machine_read(&machine, 0xe000e018, 4) == 995);
        m0_machine_tick(&machine, &machine.cpu, 0);
        assert(machine.systick_val == 995);
    }
    {
        /* NVIC and SCB as ARMv6-M has them: two priority bits, byte writes keep their neighbours, PendSV (14)
         * before SysTick (15) at equal priority, CPUID, and SVC under PRIMASK escalates to HardFault. */
        static uint8_t image[128];
        M0Machine machine;
        image[1] = 0x01; image[3] = 0x20; image[4] = 9; image[5] = 0x40;
        image[8] = 0x00; image[9] = 0xdf;                   /* svc 0 */
        image[12] = 0x21; image[13] = 0x40;                 /* HardFault vector */
        image[44] = 0x31; image[45] = 0x40;                 /* SVCall vector */
        m0_machine_init(&machine, image, sizeof image, 0x4000, 0x20000000);
        machine.cpu.r[13] = 0x20000100;
        assert(m0_machine_read(&machine, 0xe000ed00, 4) == 0x410cc601u);
        m0_machine_write(&machine, 0xe000e400, 0xffffffffu, 4);
        assert(m0_machine_read(&machine, 0xe000e400, 4) == 0xc0c0c0c0u);
        m0_machine_write(&machine, 0xe000ed20, 0xc0400000u, 4);
        m0_machine_write(&machine, 0xe000ed23, 0x80, 1);    /* SysTick's byte only */
        assert(m0_machine_read(&machine, 0xe000ed20, 4) == 0x80400000u);
        m0_machine_write(&machine, 0xe000ed1f, 0xff, 1);    /* SHPR2: SVCall */
        assert(m0_machine_read(&machine, 0xe000ed1c, 4) == 0xc0000000u);
        m0_machine_write(&machine, 0xe000ed20, 0, 4);
        m0_machine_write(&machine, 0xe000ed04, (1u << 28) | (1u << 26), 4);
        assert(((m0_machine_read(&machine, 0xe000ed04, 4) >> 12) & 0x1ffu) == 14);   /* VECTPENDING */
        assert(m0_machine_pending_exception(&machine) == 14);
        machine.pendsv_pending = machine.systick_pending = 0;
        machine.cpu.primask = 1;
        machine.cpu.r[15] = 0x4008;
        m0_cpu_step(&machine.cpu);
        assert(!machine.cpu.fault && machine.cpu.exception == 3 && machine.cpu.r[15] == 0x4020);
    }
    {
        /* CBZ/CBNZ are ARMv7-M: reserved encodings on ARMv6-M */
        static uint8_t image[16];
        static const uint8_t op[] = {0x00, 0xb1, 0x00, 0xb9};
        for (unsigned i = 0; i < 2; ++i) {
            M0Machine machine;
            image[8] = op[2 * i]; image[9] = op[2 * i + 1];
            m0_machine_init(&machine, image, sizeof image, 0x4000, 0x20000000);
            machine.cpu.r[15] = 0x4008;
            m0_cpu_step(&machine.cpu);
            assert(machine.cpu.fault);
        }
    }
    puts("M0+ CPU basic bus/branch parity OK");
    return 0;
}
