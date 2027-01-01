#include "dos_services.h"

#include <stdio.h>
#include <string.h>

static uint8_t read_byte(void *context, uint32_t linear) {
    const uint8_t *ram = context;
    return linear < 256 ? ram[linear] : 0;
}

static void write_byte(void *context, uint32_t linear, uint8_t byte) {
    uint8_t *ram = context;
    if (linear < 256) ram[linear] = byte;
}

static int test_flat_bus(void) {
    uint8_t ram[256] = {
        0x89, 0x5c, 0x48, 0x04, // MOV [EAX+ECX*2+4],EBX
        0x8a, 0x64, 0x48, 0x05, // MOV AH,[EAX+ECX*2+5]
        0x67, 0x8d, 0x06, 0x34, 0x12, // LEA EAX,[1234h] in 16-bit addressing
        0xe8, 0x02, 0, 0, 0, // CALL subroutine
        0xeb, 0x02, // JMP past subroutine
        0x40, 0xc3, // INC EAX; RET
        0xf3, 0xa4, // REP MOVSB
        0xd1, 0xe0, // SHL EAX,1
        0xf7, 0xf3, // DIV EBX
        0xcd, 0x21, // INT 21h
        [0x90] = 9, 8, 7
    };
    DosX86 cpu;
    dos_x86_init_flat(&cpu, 0, 0xf0);
    cpu.reg[X86_EAX] = 0x70;
    cpu.reg[X86_ECX] = 2;
    cpu.reg[X86_EBX] = 0x1234abcd;
    DosServices services = {0};
    const DosX86Bus bus = {
        .read = read_byte, .write = write_byte, .interrupt = dos_services_interrupt,
        .context = ram, .device = &services
    };
    unsigned length;
    if (dos_x86_execute(&cpu, &bus, &length) != DOS_X86_OK || length != 4 ||
        memcmp(ram + 0x78, (uint8_t[]){0xcd, 0xab, 0x34, 0x12}, 4)) return 1;
    if (dos_x86_execute(&cpu, &bus, NULL) != DOS_X86_OK || cpu.reg[X86_EAX] != 0xab70)
        return 2;
    for (unsigned i = 0; i < 5; ++i)
        if (dos_x86_execute(&cpu, &bus, NULL) != DOS_X86_OK) return 3;
    if (cpu.reg[X86_EAX] != 0x1235 || cpu.reg[X86_ESP] != 0xf0 || cpu.eip != 22)
        return 4;
    cpu.reg[X86_ECX] = 3;
    cpu.reg[X86_ESI] = 0x90;
    cpu.reg[X86_EDI] = 0xa0;
    for (unsigned i = 0; i < 3; ++i)
        if (dos_x86_execute(&cpu, &bus, &length) != DOS_X86_OK || length != 2 ||
            cpu.eip != (i == 2 ? 24 : 22)) return 5;
    if (memcmp(ram + 0x90, ram + 0xa0, 3) || cpu.reg[X86_ECX] ||
        cpu.reg[X86_ESI] != 0x93 || cpu.reg[X86_EDI] != 0xa3) return 6;
    if (dos_x86_execute(&cpu, &bus, NULL) != DOS_X86_OK || cpu.reg[X86_EAX] != 0x246a)
        return 7;
    cpu.reg[X86_EBX] = 0;
    if (dos_x86_execute(&cpu, &bus, NULL) != DOS_X86_DIVIDE_ERROR || cpu.eip != 26)
        return 8;
    cpu.eip = 28;
    cpu.reg[X86_EAX] = 0x3000;
    if (dos_x86_execute(&cpu, &bus, NULL) != DOS_X86_OK || cpu.reg[X86_EAX] != 5)
        return 9;

    memcpy(ram, (uint8_t[]){0xc7, 0x05, 0xfe, 0, 0, 0, 1, 2, 3, 4}, 10);
    dos_x86_init_flat(&cpu, 0, 0xf0);
    cpu.seg[X86_DS].limit = 255;
    if (dos_x86_execute(&cpu, &bus, &length) != DOS_X86_SEGMENT_FAULT ||
        length != 10 || cpu.eip != 0 || ram[254] || ram[255]) return 10;
    return 0;
}

static int test_x87(void) {
    uint8_t ram[256] = {
        0xdf, 0x05, 0x40, 0, 0, 0, // FILD word [40h]
        0xd9, 0xe8, // FLD1
        0xde, 0xc1, // FADDP ST(1),ST(0)
        0xdf, 0x1d, 0x42, 0, 0, 0, // FISTP word [42h]
        [0x40] = 0xf8, 0xff
    };
    DosX86 cpu;
    dos_x86_init_flat(&cpu, 0, 0xf0);
    const DosX86Bus bus = { .read = read_byte, .write = write_byte, .context = ram };
    for (unsigned i = 0; i < 4; ++i)
        if (dos_x86_execute(&cpu, &bus, NULL) != DOS_X86_OK) return 1;
    return ram[0x42] != 0xf9 || ram[0x43] != 0xff || cpu.x87_tags != 0xffff;
}

static int test_keyboard_irq(void) {
    uint8_t ram[256] = {
        [0x10] = 0x90,
        [0x20] = 0xe4, 0x60, 0x88, 0xc3, 0xb0, 0x20, 0xe6, 0x20, 0xcf,
        [0x68] = 0xff, 0xff, 0, 0, 0, 0x9a, 0xcf, 0
    };
    DosX86 cpu;
    dos_x86_init_flat(&cpu, 0x10, 0xf0);
    cpu.gdtr_base = 0x60;
    cpu.gdtr_limit = 15;
    DosServices services = {0};
    services.interrupt_selector[9] = 8;
    services.interrupt_offset[9] = 0x20;
    const DosX86Bus bus = {
        .read = read_byte, .write = write_byte, .port = dos_services_port,
        .context = ram, .device = &services
    };
    if (!dos_services_key(&bus, &cpu, 0x39) || cpu.eip != 0x20 ||
        (cpu.eflags & 0x200) || cpu.reg[X86_ESP] != 0xe4) return 1;
    if (dos_services_key(&bus, &cpu, 0xb9)) return 2;
    for (unsigned i = 0; i < 5; ++i)
        if (dos_x86_execute(&cpu, &bus, NULL) != DOS_X86_OK) return 3;
    return cpu.eip != 0x10 || cpu.eflags != 0x202 || cpu.reg[X86_ESP] != 0xf0 ||
        cpu.reg[X86_EBX] != 0x39 || services.keyboard_irq || services.keyboard_full;
}

static unsigned audio_frames, audible_frames;

static void capture_audio(void *context, const int16_t *samples, unsigned frames) {
    (void)context;
    audio_frames += frames;
    for (unsigned i = 0; i < frames; ++i)
        audible_frames += samples[2 * i] != 0 || samples[2 * i + 1] != 0;
}

static int test_clock_audio(void) {
    uint8_t ram[256] = {
        [0x02] = 0x10, // Argument points to descriptor 0000:0010.
        [0x10] = 0x40, [0x14] = 1, // Descriptor points to the song, played once.
        [0x40] = 'D','i','a','m','o','n','d','W','a','r','e',' ','M','u','s','i','c',
        [0x58] = 13, [0x5c] = 3, [0x60] = 52, [0x64] = 63, [0x6c] = 1,
        [0x74] = 1, 1, 0, 0, 0xf0, 0xf0, 0x07, 0x07, 0, 0, 1,
        [0x7f] = 0, 3, 0, 0, 0, 0, 0, 127, 0x44, 0x12, 72, 2, 0,
    };
    DosServices services = { .stk = { .ram_size = sizeof ram, .volume = 255,
        .music_volume = 255, .music_divisor = 16384 } };
    DosX86 cpu = {0};
    const DosX86Bus bus = { .read = read_byte, .write = write_byte,
        .audio = capture_audio, .context = ram, .device = &services };
    cpu.reg[X86_EBX] = (18u << 16) | 0x6969;
    if (!dos_stk_call(&services.stk, &bus, &cpu) || cpu.reg[X86_ECX] != 1) return 1;
    for (unsigned i = 1; i <= 40; ++i) {
        cpu.ticks = i * DOS_AUDIO_CHUNK_STEPS;
        dos_services_clock(&bus, &cpu);
    }
    if (audio_frames != 10u * DOS_AUDIO_RATE * 1000 / DOS_VGA_MILLIHZ ||
        !audible_frames || !services.stk.music.active) return 2;
    uint32_t status;
    cpu.ticks = DOS_FRAME_STEPS * 413 / 449;
    if (!dos_services_port(&bus, &cpu, 0x3da, 1, false, &status) || !(status & 8)) return 3;
    cpu.ticks = DOS_FRAME_STEPS;
    if (!dos_services_port(&bus, &cpu, 0x3da, 1, false, &status) || status) return 4;
    cpu.reg[X86_EBX] = (20u << 16) | 0x6969;
    if (!dos_stk_call(&services.stk, &bus, &cpu) || cpu.reg[X86_ECX] != 1) return 5;
    audible_frames = 0;
    dos_stk_mix(&services.stk, &bus, 256);
    if (audible_frames) return 6;

    // Signed 8-bit, mono PCM at 8 kHz, with two frames and one playback.
    memset(ram + 0x40, 0, sizeof ram - 0x40);
    memcpy(ram + 0x40, "DiamondWare Digitized\n", 23);
    ram[0x60] = 0x40;
    ram[0x61] = 0x1f;
    ram[0x62] = 1;
    ram[0x63] = 8;
    ram[0x66] = ram[0x6a] = 2;
    ram[0x6e] = 50;
    ram[0x72] = 0x80;
    ram[0x73] = 0x7f;
    cpu.reg[X86_EBX] = (8u << 16) | 0x6969;
    if (!dos_stk_call(&services.stk, &bus, &cpu) || cpu.reg[X86_ECX] != 1) return 7;
    dos_stk_mix(&services.stk, &bus, 256);
    return audible_frames != 12 || services.stk.voices[0].id != 0;
}

static int test_alias(void) {
    uint8_t ram[64] = { 0xf6, 0xc8, 0x01, 0xf7, 0xc8, 0x00, 0x00, 0x00, 0x80 }; /* test al,1 ; test eax,80000000h */
    DosX86 cpu;
    dos_x86_init_flat(&cpu, 0, 0x40);
    const DosX86Bus bus = { .read = read_byte, .write = write_byte, .context = ram };
    cpu.reg[X86_EAX] = 0x80000000u;
    if (dos_x86_execute(&cpu, &bus, NULL) != DOS_X86_OK || cpu.eip != 3 || !(cpu.eflags & 0x40)) return 1;
    return dos_x86_execute(&cpu, &bus, NULL) != DOS_X86_OK || cpu.eip != 9 || (cpu.eflags & 0x40) != 0 ||
        !(cpu.eflags & 0x80);
}

int main(void) {
    if (test_alias()) return 90;
    int audio_result = test_clock_audio();
    if (audio_result) {
        fprintf(stderr, "DOS audio/clock test failed (%d)\n", audio_result);
        return 1;
    }
    int bus_result = test_flat_bus();
    int x87_result = test_x87(), keyboard_result = test_keyboard_irq();
    if (bus_result || x87_result || keyboard_result) {
        fprintf(stderr, "Flat CPU test failed (bus %d, x87 %d, keyboard %d)\n",
                bus_result, x87_result, keyboard_result);
        return 1;
    }
    uint8_t ram[256] = {
        0xfa,                         // CLI
        0x0f, 0x01, 0x16, 0x50, 0,   // LGDT [0050h]
        0x0f, 0x22, 0xc0,             // MOV CR0,EAX
        0xea, 0x20, 0, 8, 0,          // JMP 0008:0020
        [0x20] = 0xb8, 0x78, 0x56, 0x34, 0x12, // MOV EAX,12345678h
        0x66, 0xb8, 0xcd, 0xab,       // MOV AX,ABCDh
        0xcc,                         // Deliberately unsupported
        [0x50] = 15, 0, 0x60, 0, 0, 0,
        [0x68] = 0xff, 0xff, 0, 0, 0, 0x9a, 0xcf, 0
    };
    DosX86 cpu;
    dos_x86_init(&cpu, 0, 0, 0, 0xfffe, 0);
    cpu.reg[X86_EAX] = 0x11;
    for (unsigned i = 0; i < 6; ++i)
        if (dos_x86_step(&cpu, read_byte, ram) != DOS_X86_OK) {
            fprintf(stderr, "transition failed at step %u\n", i);
            return 1;
        }
    if (!cpu.seg[X86_CS].default32 || cpu.reg[X86_EAX] != 0x1234abcd ||
        cpu.eip != 0x29 || dos_x86_step(&cpu, read_byte, ram) != DOS_X86_UNSUPPORTED ||
        cpu.eip != 0x29) return 1;

    dos_x86_init_flat(&cpu, 0x40, 0x80);
    ram[0x40] = 0xeb;
    ram[0x41] = 0x06;
    ram[0x48] = 0xf4;
    if (dos_x86_step(&cpu, read_byte, ram) != DOS_X86_OK || cpu.eip != 0x48 ||
        dos_x86_step(&cpu, read_byte, ram) != DOS_X86_OK ||
        dos_x86_step(&cpu, read_byte, ram) != DOS_X86_HALTED) return 1;
    const uint8_t and_code[] = { 0x83, 0xe4, 0xfc, 0x66, 0x83, 0xe4, 0 };
    memcpy(ram, and_code, sizeof and_code);
    dos_x86_init_flat(&cpu, 0, 0x8000000f);
    cpu.eflags = 0x202 | 0x800 | 1;
    if (dos_x86_step(&cpu, read_byte, ram) != DOS_X86_OK || cpu.eip != 3 ||
        cpu.reg[X86_ESP] != 0x8000000c || cpu.eflags != 0x286) return 1;
    if (dos_x86_step(&cpu, read_byte, ram) != DOS_X86_OK || cpu.eip != 7 ||
        cpu.reg[X86_ESP] != 0x80000000 || cpu.eflags != 0x246) return 1;
    return 0;
}
