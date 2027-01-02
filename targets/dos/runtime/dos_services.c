#include "dos_services.h"
#include "dos_console.h"
#include "dos_assets.h"

#include <string.h>

enum {
    GDT = 0x500, LDT = 0x800, PSP = 0x600, ENVIRONMENT = 0x700, STK_ENTRY = 0x5c0,
    PSP_SELECTOR = 0x24, ENVIRONMENT_SELECTOR = 0x2c,
    CODE_SELECTOR = 0x08, FLAT_TIMER_STUB = 0x580, FLAT_TICK_STUB = 0x587
};

/* Default protected-mode handlers of INT 08h (EOI; iretd) and INT 1Ch (iretd), for programs that chain. */
static const uint8_t flat_timer_stubs[] = { 0x50, 0xb0, 0x20, 0xe6, 0x20, 0x58, 0xcf, 0xcf };

static void descriptor(const DosX86Bus *bus, unsigned address, uint32_t base,
                       uint32_t limit, uint8_t access, uint8_t flags) {
    bus->write(bus->context, address, limit);
    bus->write(bus->context, address + 1, limit >> 8);
    bus->write(bus->context, address + 2, base);
    bus->write(bus->context, address + 3, base >> 8);
    bus->write(bus->context, address + 4, base >> 16);
    bus->write(bus->context, address + 5, access);
    bus->write(bus->context, address + 6, flags | ((limit >> 16) & 15));
    bus->write(bus->context, address + 7, base >> 24);
}

enum { LDT_ENTRIES = 128, VGA_BASE = 0xa0000, VGA_BYTES = 64000 };

static void setup_write(void *context, uint32_t at, uint8_t byte) {
    ((uint8_t *)context)[at] = byte;
}

static void set_word(DosX86 *cpu, unsigned reg, uint16_t value) {
    cpu->reg[reg] = (cpu->reg[reg] & 0xffff0000u) | value;
}

static uint32_t register_pair(const DosX86 *cpu, unsigned hi, unsigned lo) {
    return (cpu->reg[hi] << 16) | (cpu->reg[lo] & 0xffff);
}

static void set_pair(DosX86 *cpu, unsigned hi, unsigned lo, uint32_t value) {
    set_word(cpu, hi, value >> 16);
    set_word(cpu, lo, value);
}

static bool dpmi_result(DosX86 *cpu, uint16_t error) {
    if (error) {
        set_word(cpu, X86_EAX, error);
        cpu->eflags |= 1;
    } else cpu->eflags &= ~1u;
    return true;
}

static bool range_free(const DosServices *services, unsigned ignore, uint32_t base, uint32_t size) {
    for (unsigned i = 0; i < DOS_MEMORY_BLOCKS; ++i) {
        DosMemoryBlock block = services->heap[i];
        if (i != ignore && block.size && base < block.base + block.size && block.base < base + size)
            return false;
    }
    return true;
}

static bool dpmi_memory(DosServices *services, DosX86 *cpu, unsigned fn) {
    uint32_t size = register_pair(cpu, X86_EBX, X86_ECX);
    uint32_t handle = register_pair(cpu, X86_ESI, X86_EDI);
    if (fn == 0x501) {
        unsigned slot = 0;
        while (slot < DOS_MEMORY_BLOCKS && services->heap[slot].size) ++slot;
        if (slot == DOS_MEMORY_BLOCKS) return dpmi_result(cpu, 0x8011);
        uint32_t capacity = services->heap_end - services->heap_start;
        if (!size || size > capacity) return dpmi_result(cpu, 0x8012);
        size = (size + 0xfff) & ~0xfffu;
        for (uint32_t start = services->heap_start; start <= services->heap_end - size; start += 0x1000) {
            if (!range_free(services, slot, start, size)) continue;
            services->heap[slot] = (DosMemoryBlock){ start, size };
            set_pair(cpu, X86_EBX, X86_ECX, start);
            set_pair(cpu, X86_ESI, X86_EDI, slot + 1);
            return dpmi_result(cpu, 0);
        }
        return dpmi_result(cpu, 0x8012);
    }
    if (!handle || handle > DOS_MEMORY_BLOCKS || !services->heap[handle - 1].size)
        return dpmi_result(cpu, 0x8023);
    DosMemoryBlock *block = &services->heap[handle - 1];
    if (fn == 0x502) {
        *block = (DosMemoryBlock){0};
        return dpmi_result(cpu, 0);
    }
    if (!size || size > services->heap_end - block->base) return dpmi_result(cpu, 0x8012);
    size = (size + 0xfff) & ~0xfffu;
    if (!range_free(services, handle - 1, block->base, size)) return dpmi_result(cpu, 0x8012);
    block->size = size;
    set_pair(cpu, X86_EBX, X86_ECX, block->base);
    return dpmi_result(cpu, 0);
}

static uint16_t read_word(const DosX86Bus *bus, uint32_t at) {
    return bus->read(bus->context, at) | ((uint16_t)bus->read(bus->context, at + 1) << 8);
}

static void write_word(const DosX86Bus *bus, uint32_t at, uint16_t value) {
    bus->write(bus->context, at, value);
    bus->write(bus->context, at + 1, value >> 8);
}

#if defined(__GNUC__)
__attribute__((noinline))
#endif
static void clock_chunk(const DosX86Bus *bus) {
    DosServices *services = bus->device;
    if (!services || !bus->write) return;

    enum { CHUNK_MILLIHZ = DOS_VGA_MILLIHZ * 4 };
    services->stk.sample_fraction += DOS_AUDIO_RATE * 1000;
    unsigned samples = services->stk.sample_fraction / CHUNK_MILLIHZ;
    services->stk.sample_fraction %= CHUNK_MILLIHZ;
    if (services->stk_present || bus->audio) dos_stk_mix(&services->stk, bus, samples);

    // Scale 1193182 Hz / 65536 by 1000 and cancel a factor of eight.
    const uint32_t bios_period = (uint32_t)CHUNK_MILLIHZ * 8192u;
    services->bios_fraction += 149147750u;
    if (services->bios_fraction < bios_period) return;
    services->bios_fraction -= bios_period;
    uint32_t ticks = read_word(bus, 0x46c) | ((uint32_t)read_word(bus, 0x46e) << 16);
    if (++ticks >= 0x1800b0) {
        ticks = 0;
        bus->write(bus->context, 0x470, 1);
    }
    write_word(bus, 0x46c, ticks);
    write_word(bus, 0x46e, ticks >> 16);
}

/* Called after every instruction: only the test, so no frame is set up. */
void dos_services_clock(const DosX86Bus *bus, const DosX86 *cpu) {
    if (cpu->ticks & (DOS_AUDIO_CHUNK_STEPS - 1)) return;
    clock_chunk(bus);
}

static bool dpmi_real_interrupt(const DosX86Bus *bus, DosX86 *cpu) {
    uint8_t vector = cpu->reg[X86_EBX];
    const DosX86Segment *es = &cpu->seg[X86_ES];
    uint32_t offset = cpu->reg[X86_EDI];
    if (!bus->write || !es->selector || offset > es->limit || es->limit - offset < 49)
        return dpmi_result(cpu, 0x8025);
    if ((uint16_t)cpu->reg[X86_ECX] != 0) return false;
    uint32_t frame = es->base + offset;
    uint16_t ax = read_word(bus, frame + 0x1c);
    uint16_t flags = read_word(bus, frame + 0x20);
    if (vector != 0x21 || ax != 0x6300) return false;
    // The HLE DOS personality has no double-byte character set support.
    write_word(bus, frame + 0x1c, 1);
    write_word(bus, frame + 0x20, flags | 1);
    return dpmi_result(cpu, 0);
}

static bool conventional_memory(const DosX86Bus *bus, DosX86 *cpu, bool allocate) {
    DosServices *services = bus->device;
    const unsigned slots = sizeof services->conventional / sizeof services->conventional[0];
    const unsigned first_slot = 64;
    if (!bus->write) return false;
    if (!allocate) {
        unsigned selector = (uint16_t)cpu->reg[X86_EDX];
        unsigned slot = (selector >> 3) - first_slot;
        if ((selector & 7) != 7 || slot >= slots || !services->conventional[slot].size)
            return dpmi_result(cpu, 0x8022);
        services->conventional[slot] = (DosMemoryBlock){0};
        descriptor(bus, cpu->ldtr_base + (selector & 0xfff8), 0, 0, 0, 0);
        return dpmi_result(cpu, 0);
    }
    unsigned slot = 0;
    while (slot < slots && services->conventional[slot].size) ++slot;
    uint32_t size = (uint32_t)(uint16_t)cpu->reg[X86_EBX] << 4;
    if (!size || slot == slots) return dpmi_result(cpu, 0x8011);
    uint32_t at = services->conventional_start, largest = 0;
    while (at < VGA_BASE) {
        uint32_t end = VGA_BASE, skip = at;
        for (unsigned i = 0; i < slots; ++i) {
            DosMemoryBlock block = services->conventional[i];
            if (!block.size) continue;
            if (block.base <= at && block.base + block.size > skip) skip = block.base + block.size;
            else if (block.base > at && block.base < end) end = block.base;
        }
        if (skip > at) { at = skip; continue; }
        if (end - at > largest) largest = end - at;
        if (size <= end - at) {
            unsigned index = first_slot + slot;
            services->conventional[slot] = (DosMemoryBlock){ at, size };
            descriptor(bus, cpu->ldtr_base + index * 8, at, size - 1, 0xf3, 0);
            set_word(cpu, X86_EAX, at >> 4);
            set_word(cpu, X86_EDX, index * 8 + 7);
            return dpmi_result(cpu, 0);
        }
        at = end;
    }
    set_word(cpu, X86_EBX, largest >> 4);
    return dpmi_result(cpu, 8);
}

static bool dos_dpmi(const DosX86Bus *bus, DosX86 *cpu) {
    DosServices *services = bus->device;
    switch ((uint16_t)cpu->reg[X86_EAX]) {
    case 0x0002: {
        uint32_t base = (uint32_t)(uint16_t)cpu->reg[X86_EBX] << 4;
        if (!bus->write || base > 0xf0000) return dpmi_result(cpu, 0x8025);
        unsigned free_slot = 0;
        for (unsigned i = 6; i < 64; ++i) {
            uint32_t at = cpu->ldtr_base + i * 8;
            uint8_t access = bus->read(bus->context, at + 5);
            if (!access && !free_slot) free_slot = i;
            if (access != 0xf3) continue;
            uint32_t mapped = read_word(bus, at + 2) |
                ((uint32_t)bus->read(bus->context, at + 4) << 16);
            if (mapped == base) {
                set_word(cpu, X86_EAX, i * 8 + 7);
                return dpmi_result(cpu, 0);
            }
        }
        if (!free_slot) return dpmi_result(cpu, 0x8011);
        descriptor(bus, cpu->ldtr_base + free_slot * 8, base, 0xffff, 0xf3, 0);
        set_word(cpu, X86_EAX, free_slot * 8 + 7);
        return dpmi_result(cpu, 0);
    }
    case 0x0006: {
        uint16_t selector = cpu->reg[X86_EBX] & 0xfffc;
        bool local = selector & 4;
        unsigned limit = local ? cpu->ldtr_limit : cpu->gdtr_limit;
        unsigned offset = selector & 0xfff8;
        if (!selector || offset + 7 > limit) return dpmi_result(cpu, 0x8022);
        uint32_t at = (local ? cpu->ldtr_base : cpu->gdtr_base) + offset;
        if ((bus->read(bus->context, at + 5) & 0x90) != 0x90) return dpmi_result(cpu, 0x8022);
        uint32_t base = bus->read(bus->context, at + 2) |
            ((uint32_t)bus->read(bus->context, at + 3) << 8) |
            ((uint32_t)bus->read(bus->context, at + 4) << 16) |
            ((uint32_t)bus->read(bus->context, at + 7) << 24);
        set_pair(cpu, X86_ECX, X86_EDX, base);
        return dpmi_result(cpu, 0);
    }
    case 0x0100: return conventional_memory(bus, cpu, true);
    case 0x0101: return conventional_memory(bus, cpu, false);
    case 0x0200: {
        uint32_t target = services->real_vector[cpu->reg[X86_EBX] & 255];
        set_pair(cpu, X86_ECX, X86_EDX, target);
        return dpmi_result(cpu, 0);
    }
    case 0x0201:
        services->real_vector[cpu->reg[X86_EBX] & 255] = register_pair(cpu, X86_ECX, X86_EDX);
        return dpmi_result(cpu, 0);
    case 0x0204: {
        unsigned vector = cpu->reg[X86_EBX] & 255;
        set_word(cpu, X86_ECX, services->interrupt_selector[vector]);
        cpu->reg[X86_EDX] = services->interrupt_offset[vector];
        return dpmi_result(cpu, 0);
    }
    case 0x0205: {
        unsigned vector = cpu->reg[X86_EBX] & 255;
        services->interrupt_selector[vector] = cpu->reg[X86_ECX];
        services->interrupt_offset[vector] = cpu->reg[X86_EDX];
        return dpmi_result(cpu, 0);
    }
    case 0x0400:
        set_word(cpu, X86_EAX, 0x005a); // DPMI 0.90.
        set_word(cpu, X86_EBX, 0x0001); // 32-bit host, no virtual memory.
        set_word(cpu, X86_ECX, (cpu->reg[X86_ECX] & 0xff00) | 3);
        set_word(cpu, X86_EDX, 0x0870); // Default master and slave PIC bases.
        return dpmi_result(cpu, 0);
    case 0x0300: return dpmi_real_interrupt(bus, cpu);
    case 0x0600: case 0x0601: case 0x0602: case 0x0603:
        return dpmi_result(cpu, 0); // The HLE host has no paging.
    case 0x0501: case 0x0502: case 0x0503:
        return dpmi_memory(services, cpu, (uint16_t)cpu->reg[X86_EAX]);
    default:
        return false;
    }
}

static bool video_bios(const DosX86Bus *bus, DosX86 *cpu) {
    DosServices *services = bus->device;
    uint16_t ax = cpu->reg[X86_EAX];
    if ((ax & 0x7f) == 0x13 && (ax >> 8) == 0 && bus->write) {
        services->video_mode = 0x13;
        if (!(ax & 0x80))
            for (unsigned i = 0; i < VGA_BYTES; ++i) bus->write(bus->context, VGA_BASE + i, 0);
        return true;
    }
    if ((ax & 0xff7f) == 3) {
        services->video_mode = 3;
        if (!(ax & 0x80) && bus->write) {
            const DosConsole screen = { bus->read, bus->write, bus->context };
            dos_console_clear(&screen);
        }
        return true;
    }
    if ((ax >> 8) == 15) {
        set_word(cpu, X86_EAX, ((services->video_mode == 0x13 ? 40 : 80) << 8) | services->video_mode);
        cpu->reg[X86_EBX] &= ~0xff00u;
        return true;
    }
    return false;
}

/* Default handlers of the real-mode vectors a program may chain to: INT 08h runs INT 1Ch and ends the
 * interrupt, INT 1Ch returns. */
static const uint8_t timer_stub[] = {
    0x50, 0x1e, 0x31, 0xc0, 0x8e, 0xd8, 0x9c, 0xff, 0x1e, 0x70, 0x00, /* pushf; call far [0:70h] */
    0x1f, 0xb0, 0x20, 0xe6, 0x20, 0x58, 0xcf,                         /* EOI; iret */
    0xcf,                                                             /* INT 1Ch */
};
enum { TIMER_STUB_SEGMENT = 0xf000, TIMER_STUB_OFFSET = 0x1c00, TIMER_STUB_TICK = 18 };

void dos_services_timer_vectors(uint8_t *ram) {
    memcpy(ram + (TIMER_STUB_SEGMENT << 4) + TIMER_STUB_OFFSET, timer_stub, sizeof timer_stub);
    const uint16_t stubs[2][2] = { { 8, TIMER_STUB_OFFSET }, { 0x1c, TIMER_STUB_OFFSET + TIMER_STUB_TICK } };
    for (unsigned i = 0; i < 2; ++i) {
        uint8_t *vector = ram + stubs[i][0] * 4u;
        vector[0] = (uint8_t)stubs[i][1];
        vector[1] = (uint8_t)(stubs[i][1] >> 8);
        vector[2] = (uint8_t)TIMER_STUB_SEGMENT;
        vector[3] = (uint8_t)(TIMER_STUB_SEGMENT >> 8);
    }
}

bool dos_services_timer_hooked(const uint8_t *ram) {
    const uint8_t want8[4] = { TIMER_STUB_OFFSET & 255, TIMER_STUB_OFFSET >> 8, TIMER_STUB_SEGMENT & 255, TIMER_STUB_SEGMENT >> 8 };
    const uint8_t want1c[4] = { (TIMER_STUB_OFFSET + TIMER_STUB_TICK) & 255, (TIMER_STUB_OFFSET + TIMER_STUB_TICK) >> 8,
                                TIMER_STUB_SEGMENT & 255, TIMER_STUB_SEGMENT >> 8 };
    return memcmp(ram + 8 * 4, want8, 4) || memcmp(ram + 0x1c * 4, want1c, 4);
}

static bool vector_is(const DosX86Bus *bus, unsigned vector, uint16_t offset) {
    const uint8_t want[4] = { (uint8_t)offset, (uint8_t)(offset >> 8), (uint8_t)TIMER_STUB_SEGMENT,
                              (uint8_t)(TIMER_STUB_SEGMENT >> 8) };
    for (unsigned i = 0; i < 4; ++i)
        if (bus->read(bus->context, vector * 4u + i) != want[i]) return false;
    return true;
}

static uint32_t timer_period(const DosServices *services) {
    const uint64_t reload = services->pit_reload ? services->pit_reload : 65536u;
    const uint64_t per_second = (uint64_t)DOS_FRAME_STEPS * DOS_VGA_MILLIHZ / 1000u;
    const uint32_t period = (uint32_t)(reload * per_second / 1193182u);
    return period < 1024u ? 1024u : period; /* a handler must have room to run between two ticks */
}

static bool flat_hooked(const DosServices *services, unsigned vector) {
    return services->interrupt_selector[vector] != CODE_SELECTOR ||
           services->interrupt_offset[vector] != (vector == 8 ? FLAT_TIMER_STUB : FLAT_TICK_STUB);
}

void dos_services_timer(const DosX86Bus *bus, DosX86 *cpu) {
    DosServices *services = bus->device;
    if (!services) return;
    if (!services->timer_next) services->timer_next = cpu->ticks + timer_period(services);
    const bool due = (int32_t)(cpu->ticks - services->timer_next) >= 0;
    if (!due && !services->timer_pending) return;
    if (due) {
        services->timer_next += timer_period(services);
        if (!services->timer_next) services->timer_next = 1;
        services->timer_pending = services->real_mode ?
            !vector_is(bus, 8, TIMER_STUB_OFFSET) || !vector_is(bus, 0x1c, TIMER_STUB_OFFSET + TIMER_STUB_TICK) :
            flat_hooked(services, 8) || flat_hooked(services, 0x1c);
    }
    if (!services->timer_pending || services->timer_irq || cpu->halted || !(cpu->eflags & 0x200)) return;
    if (services->real_mode) {
        const uint16_t offset = (uint16_t)(bus->read(bus->context, 32) | bus->read(bus->context, 33) << 8);
        const uint16_t segment = (uint16_t)(bus->read(bus->context, 34) | bus->read(bus->context, 35) << 8);
        if (dos_x86_irq(cpu, bus, segment, offset) != DOS_X86_OK) return;
        services->timer_irq = true;
    } else {
        /* a program that only hooks INT 1Ch gets its handler, which ends no interrupt */
        const unsigned vector = flat_hooked(services, 8) ? 8 : 0x1c;
        if (dos_x86_irq(cpu, bus, services->interrupt_selector[vector], services->interrupt_offset[vector]) != DOS_X86_OK)
            return;
        services->timer_irq = vector == 8;
    }
    services->timer_pending = false;
}

uint64_t dos_services_timer_slice(const DosServices *services, const DosX86 *cpu, uint64_t slice) {
    if (services->timer_pending) return 1;
    const int32_t left = (int32_t)(services->timer_next - cpu->ticks);
    return left > 0 && (uint64_t)left < slice ? (uint64_t)left : slice;
}

bool dos_services_port(const DosX86Bus *bus, const DosX86 *cpu, uint16_t port, unsigned width, bool output, uint32_t *value) {
    DosServices *services = bus->device;
    if (!services || width != 1) return false;
    switch (port) {
    case 0x20:
        if (!output || *value != 0x20) return false;
        if (services->timer_irq) services->timer_irq = false; /* IRQ0 has priority over the keyboard */
        else services->keyboard_irq = false;
        return true;
    case 0x40:
        if (!output) return false;
        if (services->pit_byte) services->pit_reload = (uint16_t)(services->pit_low | (*value & 255) << 8);
        else services->pit_low = (uint8_t)*value;
        services->pit_byte ^= 1;
        return true;
    case 0x43:
        if (!output || (*value & 0xf0) != 0x30) return false; /* channel 0, both bytes */
        services->pit_byte = 0;
        return true;
    case 0x60:
        if (output) return false;
        *value = services->keyboard_data;
        services->keyboard_full = false;
        return true;
    case 0x61:
        if (output) services->keyboard_control = *value;
        else *value = services->keyboard_control;
        return true;
    case 0x64:
        if (output) return false;
        *value = services->keyboard_full;
        return true;
    case 0x3c7:
        if (!output) return false;
        services->dac_read = *value;
        services->dac_read_component = 0;
        return true;
    case 0x3c8:
        if (output) {
            services->dac_write = *value;
            services->dac_write_component = 0;
        } else *value = services->dac_write;
        return true;
    case 0x3c9:
        if (output) {
            services->dac[services->dac_write][services->dac_write_component++] = *value & 63;
            if (services->dac_write_component == 3) { services->dac_write_component = 0; ++services->dac_write; }
        } else {
            *value = services->dac[services->dac_read][services->dac_read_component++];
            if (services->dac_read_component == 3) { services->dac_read_component = 0; ++services->dac_read; }
        }
        return true;
    case 0x3da:
        if (output) return false;
        unsigned phase = (cpu->ticks & (DOS_FRAME_STEPS - 1)) * 449u / DOS_FRAME_STEPS;
        // VGA mode 13h uses 449 scanlines with vertical sync on lines 412–413.
        *value = (phase >= 412 && phase < 414 ? 8 : 0) |
            (phase >= 400 || ((cpu->ticks * 449u) & (DOS_FRAME_STEPS - 1)) >= DOS_FRAME_STEPS * 4 / 5 ? 1 : 0);
        return true;
    default:
        return false;
    }
}

static bool dos_result(DosX86 *cpu, uint16_t error) {
    if (error) set_word(cpu, X86_EAX, error);
    cpu->eflags = (cpu->eflags & ~1u) | (error != 0);
    return true;
}

static bool asset_name(const DosX86Bus *bus, const DosX86 *cpu, char name[13]) {
    uint32_t offset = cpu->reg[X86_EDX];
    const DosX86Segment *ds = &cpu->seg[X86_DS];
    if (!ds->selector || offset > ds->limit) return false;
    const DosServices *services = bus->device;
    if (services->real_mode) { /* C:, root and ./ prefixes name the program directory */
        if ((bus->read(bus->context, ds->base + offset) | 32) == 'c' &&
            bus->read(bus->context, ds->base + offset + 1) == ':') offset += 2;
        if (bus->read(bus->context, ds->base + offset) == '\\') ++offset;
        if (bus->read(bus->context, ds->base + offset) == '.' &&
            bus->read(bus->context, ds->base + offset + 1) == '\\') offset += 2;
        if (offset > ds->limit) return false;
    }
    for (unsigned i = 0; i < 13 && i <= ds->limit - offset; ++i) {
        uint8_t ch = bus->read(bus->context, ds->base + offset + i);
        name[i] = ch;
        if (!ch) return i && strcmp(name, ".") && strcmp(name, "..");
        if (ch < 32 || ch >= 127 || strchr("/\\:*?<>|", ch)) return false;
    }
    return false;
}

static bool open_asset(const DosX86Bus *bus, DosX86 *cpu) {
    DosServices *services = bus->device;
    char name[13] = {0};
    if (!bus->program_path || !asset_name(bus, cpu, name)) return dos_result(cpu, 2);
    if (cpu->reg[X86_EAX] & 7) return dos_result(cpu, 5);
    unsigned i = 0;
    while (i < DOS_FILES && services->files[i].name[0]) ++i;
    if (i == DOS_FILES) return dos_result(cpu, 4);
    int32_t size = dos_asset_read(bus->program_path, name, 0, NULL, 0);
    if (size < 0) return dos_result(cpu, 2);
    services->files[i] = (DosFile){ .size = (uint32_t)size };
    memcpy(services->files[i].name, name, sizeof name);
    set_word(cpu, X86_EAX, i + 5);
    return dos_result(cpu, 0);
}

static bool asset_call(const DosX86Bus *bus, DosX86 *cpu, unsigned function) {
    DosServices *services = bus->device;
    uint16_t handle = cpu->reg[X86_EBX];
    if (function == 0x44) {
        if ((cpu->reg[X86_EAX] & 255) != 0) return false;
        if (handle < 5) { set_word(cpu, X86_EDX, 0x80); return dos_result(cpu, 0); }
    }
    unsigned index = handle - 5u;
    if (index >= DOS_FILES || !services->files[index].name[0]) return dos_result(cpu, 6);
    DosFile *file = &services->files[index];
    if (function == 0x3e) {
        *file = (DosFile){0};
    } else if (function == 0x42) {
        unsigned origin = cpu->reg[X86_EAX] & 255;
        if (origin > 2) return dos_result(cpu, 1);
        int64_t base = origin == 0 ? 0 : origin == 1 ? file->offset : file->size;
        int64_t offset = base + (int32_t)register_pair(cpu, X86_ECX, X86_EDX);
        if (offset < 0 || offset > INT32_MAX) return dos_result(cpu, 1);
        file->offset = offset;
        set_pair(cpu, X86_EDX, X86_EAX, file->offset);
    } else if (function == 0x44) {
        set_word(cpu, X86_EDX, 0);
    } else {
        const DosX86Segment *ds = &cpu->seg[X86_DS];
        uint32_t offset = cpu->reg[X86_EDX], count = cpu->reg[X86_ECX];
        if (file->offset >= file->size) count = 0;
        else if (count > file->size - file->offset) count = file->size - file->offset;
        if (count && (!ds->selector || offset > ds->limit || count - 1 > ds->limit - offset))
            return dos_result(cpu, 5);
        if (!bus->program_path || !bus->write) return false;
        uint8_t buffer[4096];
        uint32_t read = 0;
        while (read < count) {
            unsigned request = count - read < sizeof buffer ? count - read : sizeof buffer;
            int32_t bytes = dos_asset_read(bus->program_path, file->name, file->offset + read, buffer, request);
            if (bytes < 0 && !read) return dos_result(cpu, 5);
            if (bytes <= 0) break;
            for (int32_t i = 0; i < bytes; ++i)
                bus->write(bus->context, ds->base + offset + read + i, buffer[i]);
            read += bytes;
        }
        file->offset += read;
        cpu->reg[X86_EAX] = read;
    }
    return dos_result(cpu, 0);
}

bool dos_services_key(const DosX86Bus *bus, DosX86 *cpu, uint8_t scan_code) {
    DosServices *services = bus->device;
    if (!services) return false;
    uint16_t selector = services->interrupt_selector[9];
    if (!selector) return true;
    if (services->keyboard_irq || services->keyboard_full || !(cpu->eflags & 0x200)) return false;
    if (dos_x86_irq(cpu, bus, selector, services->interrupt_offset[9]) != DOS_X86_OK) return false;
    services->keyboard_data = scan_code;
    services->keyboard_full = true;
    services->keyboard_irq = true;
    return true;
}

static uint16_t clamp_coordinate(uint16_t value, uint16_t low, uint16_t high) {
    return value < low ? low : value > high ? high : value;
}

void dos_services_mouse(DosServices *services, uint16_t x, uint16_t y, uint16_t buttons) {
    services->mouse_x = clamp_coordinate(x, services->mouse_min_x, services->mouse_max_x);
    services->mouse_y = clamp_coordinate(y, services->mouse_min_y, services->mouse_max_y);
    services->mouse_buttons = buttons & 7;
}

static bool mouse_bios(DosServices *services, DosX86 *cpu) {
    switch ((uint16_t)cpu->reg[X86_EAX]) {
    case 0:
        services->mouse_min_x = services->mouse_min_y = 0;
        services->mouse_max_x = 639;
        services->mouse_max_y = 199;
        services->mouse_visibility = -1;
        dos_services_mouse(services, 320, 100, services->mouse_buttons);
        set_word(cpu, X86_EAX, 0xffff);
        set_word(cpu, X86_EBX, 2);
        return true;
    case 1:
        if (services->mouse_visibility < 0) ++services->mouse_visibility;
        return true;
    case 2:
        if (services->mouse_visibility > INT16_MIN) --services->mouse_visibility;
        return true;
    case 3:
        set_word(cpu, X86_EBX, services->mouse_buttons);
        set_word(cpu, X86_ECX, services->mouse_x);
        set_word(cpu, X86_EDX, services->mouse_y);
        return true;
    case 4:
        dos_services_mouse(services, cpu->reg[X86_ECX], cpu->reg[X86_EDX], services->mouse_buttons);
        return true;
    case 7: case 8: {
        uint16_t low = cpu->reg[X86_ECX], high = cpu->reg[X86_EDX];
        if (low > high) { uint16_t first = low; low = high; high = first; }
        if ((uint16_t)cpu->reg[X86_EAX] == 7) {
            services->mouse_min_x = low;
            services->mouse_max_x = high;
        } else {
            services->mouse_min_y = low;
            services->mouse_max_y = high;
        }
        dos_services_mouse(services, services->mouse_x, services->mouse_y, services->mouse_buttons);
        return true;
    }
    default:
        return false;
    }
}

/* The DOS calls that differ without an extender.  Memory is a single
 * upward allocator: freed blocks are not reused. */
static bool asset_name(const DosX86Bus *bus, const DosX86 *cpu, char name[13]);

/* Real-mode arena: blocks keep one paragraph between them for the MCB. */
static unsigned block_capacity(const DosServices *services, unsigned segment) {
    unsigned end = DOS_MZ_END;
    for (unsigned i = 0; i < 32; ++i) {
        const unsigned next = services->blocks[i].segment;
        if (next > segment && next <= end) end = next - 1;
    }
    return end - segment;
}

static bool real_memory(DosServices *services, DosX86 *cpu, unsigned function) {
    const unsigned request = cpu->reg[X86_EBX] & 0xffff;
    if (function == 0x48) {
        unsigned largest = 0, selected = DOS_MZ_END, free_slot = 32;
        for (unsigned i = 0; i < 32; ++i) {
            if (!services->blocks[i].segment) {
                if (free_slot == 32) free_slot = i;
                continue;
            }
            const unsigned start = services->blocks[i].segment + services->blocks[i].paragraphs + 1u;
            if (start >= DOS_MZ_END) continue;
            unsigned capacity = block_capacity(services, start - 1);
            if (!capacity) continue;
            --capacity;
            if (capacity > largest) largest = capacity;
            if (capacity >= request && start < selected) selected = start;
        }
        if (free_slot == 32 || selected == DOS_MZ_END) {
            set_word(cpu, X86_EBX, (uint16_t)(free_slot < 32 ? largest : 0));
            return dos_result(cpu, 8);
        }
        services->blocks[free_slot].segment = (uint16_t)selected;
        services->blocks[free_slot].paragraphs = (uint16_t)request;
        set_word(cpu, X86_EAX, (uint16_t)selected);
        cpu->eflags &= ~1u;
        return true;
    }
    const unsigned segment = cpu->seg[X86_ES].selector;
    unsigned i = 0;
    while (i < 32 && (!services->blocks[i].segment || services->blocks[i].segment != segment)) ++i;
    if (i == 32 || (function == 0x49 && segment == DOS_MZ_PSP)) return dos_result(cpu, 9);
    if (function == 0x49) {
        services->blocks[i].segment = services->blocks[i].paragraphs = 0;
    } else {
        const unsigned capacity = block_capacity(services, segment);
        if (request > capacity) {
            set_word(cpu, X86_EBX, (uint16_t)capacity);
            return dos_result(cpu, 8);
        }
        services->blocks[i].paragraphs = (uint16_t)request;
    }
    cpu->eflags &= ~1u;
    return true;
}

static bool fcb_character(uint8_t c) {
    return c > ' ' && !strchr("\"/\\[]:;|=,+<>.", c);
}

/* INT 21h AH=29h: parse DS:SI into the FCB at ES:DI. */
static uint8_t parse_fcb(const DosX86Bus *bus, DosX86 *cpu, uint8_t options) {
    const uint32_t ds = cpu->seg[X86_DS].base, es = cpu->seg[X86_ES].base;
    const uint16_t di = (uint16_t)cpu->reg[X86_EDI];
    uint16_t si = (uint16_t)cpu->reg[X86_ESI];
#define FCB_IN(at) bus->read(bus->context, ds + (uint16_t)(at))
#define FCB_OUT(at, v) bus->write(bus->context, es + (uint16_t)(at), (uint8_t)(v))
    uint8_t c = FCB_IN(si), status = 0;
    if ((options & 1) && c && strchr(":.;,=+", c)) c = FCB_IN(++si);
    for (unsigned i = 0; i <= UINT16_MAX && (c == ' ' || c == '\t'); ++i) c = FCB_IN(++si);
    int drive = 0;
    if (fcb_character(c) && FCB_IN(si + 1) == ':') {
        drive = (c >= 'a' && c <= 'z' ? c - 32 : c) - 'A' + 1;
        if (drive != 3) status = 0xff;
        si += 2;
        c = FCB_IN(si);
    }
    if (drive || !(options & 2)) FCB_OUT(di, drive);
    for (unsigned field = 0; field < 2; ++field) {
        const unsigned width = field ? 3 : 8;
        unsigned cursor = 0;
        uint8_t name[8];
        memset(name, ' ', sizeof name);
        for (unsigned i = 0; i <= UINT16_MAX && fcb_character(c); ++i) {
            if (c == '?') status |= 1;
            if (c == '*') {
                status |= 1;
                while (cursor < width) name[cursor++] = '?';
            } else if (cursor < width) name[cursor++] = (uint8_t)(c >= 'a' && c <= 'z' ? c - 32 : c);
            c = FCB_IN(++si);
        }
        if (cursor || !(options & (4u << field)))
            for (unsigned i = 0; i < width; ++i) FCB_OUT(di + 1 + field * 8 + i, name[i]);
        if (!field && c == '.') c = FCB_IN(++si);
    }
    for (unsigned i = 12; i < 16; ++i) FCB_OUT(di + i, 0);
#undef FCB_IN
#undef FCB_OUT
    set_word(cpu, X86_ESI, si);
    return status;
}

static bool real_dos(const DosX86Bus *bus, DosX86 *cpu, bool *handled) {
    DosServices *services = bus->device;
    const unsigned function = (cpu->reg[X86_EAX] >> 8) & 255, number = cpu->reg[X86_EAX] & 255;
    const uint32_t vector = number * 4u;
    *handled = true;
    switch (function) {
    case 0x00: case 0x4c:
        cpu->halted = true;
        return true;
    case 0x19:
        set_word(cpu, X86_EAX, (uint16_t)((cpu->reg[X86_EAX] & 0xff00u) | 2));
        return true;
    case 0x25: {
        const uint16_t offset = (uint16_t)cpu->reg[X86_EDX], segment = cpu->seg[X86_DS].selector;
        bus->write(bus->context, vector, (uint8_t)offset);
        bus->write(bus->context, vector + 1, (uint8_t)(offset >> 8));
        bus->write(bus->context, vector + 2, (uint8_t)segment);
        bus->write(bus->context, vector + 3, (uint8_t)(segment >> 8));
        services->interrupt_selector[number] = segment;
        services->interrupt_offset[number] = offset;
        return true;
    }
    case 0x35: {
        const uint16_t offset = (uint16_t)(bus->read(bus->context, vector) | (bus->read(bus->context, vector + 1) << 8));
        const uint16_t segment = (uint16_t)(bus->read(bus->context, vector + 2) | (bus->read(bus->context, vector + 3) << 8));
        if (dos_x86_load_segment(cpu, bus, X86_ES, segment) != DOS_X86_OK) return false;
        set_word(cpu, X86_EBX, offset);
        return true;
    }
    case 0x1a:
        services->dta_segment = cpu->seg[X86_DS].selector;
        services->dta_offset = (uint16_t)cpu->reg[X86_EDX];
        return true;
    case 0x29:
        set_word(cpu, X86_EAX, (uint16_t)((cpu->reg[X86_EAX] & 0xff00u) | parse_fcb(bus, cpu, (uint8_t)number)));
        return true;
    case 0x2f:
        if (dos_x86_load_segment(cpu, bus, X86_ES, services->dta_segment) != DOS_X86_OK) return false;
        set_word(cpu, X86_EBX, services->dta_offset);
        return true;
    case 0x43: {
        char name[13] = {0};
        if (number) {
            *handled = false;
            return false;
        }
        if (!bus->program_path || !asset_name(bus, cpu, name) ||
            dos_asset_read(bus->program_path, name, 0, NULL, 0) < 0) return dos_result(cpu, 2);
        set_word(cpu, X86_ECX, 0x20);
        cpu->eflags &= ~1u;
        return true;
    }
    case 0x44: {
        const unsigned index = (cpu->reg[X86_EBX] & 0xffff) - 5u;
        if (number || index >= DOS_FILES || !services->files[index].name[0]) {
            *handled = false;
            return false;
        }
        set_word(cpu, X86_EDX, 2); /* disk file on C: */
        cpu->eflags &= ~1u;
        set_word(cpu, X86_EAX, 2);
        return true;
    }
    case 0x47: {
        const unsigned drive = cpu->reg[X86_EDX] & 255;
        if (drive && drive != 3) return dos_result(cpu, 15);
        bus->write(bus->context, cpu->seg[X86_DS].base + (cpu->reg[X86_ESI] & 0xffff), 0);
        cpu->eflags &= ~1u;
        set_word(cpu, X86_EAX, 0x0100);
        return true;
    }
    case 0x48: case 0x49: case 0x4a:
        return real_memory(services, cpu, function);
    default:
        *handled = false;
        return false;
    }
}

void dos_services_start_real(DosServices *services, DosX86 *cpu, uint8_t *ram, const DosMzEntry *entry, const char *path) {
    const char *name = path;
    for (const char *p = path; *p; ++p)
        if (*p == '/' || *p == '\\') name = p + 1;
    size_t name_length = strlen(name);
    if (name_length > 64) name_length = 64;
    memset(services, 0, sizeof *services);
    services->real_mode = true;
    services->video_mode = 3;
    services->conventional_start = (uint32_t)entry->end << 4;
    services->blocks[0].segment = DOS_MZ_PSP;
    services->blocks[0].paragraphs = (uint16_t)(entry->end - DOS_MZ_PSP);
    services->dta_segment = DOS_MZ_PSP;
    services->dta_offset = 0x80;
    dos_x86_init(cpu, entry->cs, entry->ip, entry->ss, entry->sp, DOS_MZ_PSP);
    uint8_t *psp = ram + (DOS_MZ_PSP << 4), *env = ram + ((DOS_MZ_PSP - 0x20) << 4);
    dos_services_timer_vectors(ram);
    services->interrupt_selector[8] = services->interrupt_selector[0x1c] = TIMER_STUB_SEGMENT;
    services->interrupt_offset[8] = TIMER_STUB_OFFSET;
    services->interrupt_offset[0x1c] = TIMER_STUB_OFFSET + TIMER_STUB_TICK;
    psp[0] = 0xcd;
    psp[1] = 0x20;
    psp[2] = (uint8_t)entry->end;
    psp[3] = (uint8_t)(entry->end >> 8);
    psp[0x2c] = (uint8_t)(DOS_MZ_PSP - 0x20);
    psp[0x2d] = (uint8_t)((DOS_MZ_PSP - 0x20) >> 8);
    psp[0x81] = 0x0d;
    env[2] = 1;
    memcpy(env + 4, "C:\\", 3);
    memcpy(env + 7, name, name_length);
}

static bool extended_memory(const DosX86Bus *bus, DosX86 *cpu, uint8_t vector) {
    DosServices *services = bus->device;
    DosMemextRegs r = { (uint16_t)cpu->reg[X86_EAX], (uint16_t)cpu->reg[X86_EBX], (uint16_t)cpu->reg[X86_ECX],
                        (uint16_t)cpu->reg[X86_EDX], (uint16_t)cpu->reg[X86_ESI], cpu->seg[X86_DS].selector,
                        cpu->seg[X86_ES].selector, cpu->seg[X86_CS].selector };
    const DosMemextHost host = { .ram = bus->direct };
    const uint16_t es = r.es;
    if (!bus->direct || !dos_memext_interrupt(&services->memext, &host, vector, &r)) return false;
    if (r.es != es && dos_x86_load_segment(cpu, bus, X86_ES, r.es) != DOS_X86_OK) return false;
    set_word(cpu, X86_EAX, r.ax);
    set_word(cpu, X86_EBX, r.bx);
    set_word(cpu, X86_EDX, r.dx);
    return true;
}

bool dos_services_interrupt(const DosX86Bus *bus, DosX86 *cpu, uint8_t vector) {
    DosServices *services = bus->device;
    if (!services) return false;
    if (vector == 0x60 && services->stk_present) return dos_stk_call(&services->stk, bus, cpu);
    if (vector == 0x10) return video_bios(bus, cpu);
    if (vector == 0x33) return mouse_bios(services, cpu);
    if (vector == 0x31) return !services->real_mode && dos_dpmi(bus, cpu);
    if (services->real_mode && vector == 0x20) { cpu->halted = true; return true; }
    if (services->real_mode && extended_memory(bus, cpu, vector)) return true;
    if (vector != 0x21) return false;
    if (bus->write) {
        const DosConsole screen = { bus->read, bus->write, bus->context };
        const uint8_t function = (cpu->reg[X86_EAX] >> 8) & 255;
        const uint32_t offset = services->real_mode ? cpu->reg[X86_EDX] & 0xffff : cpu->reg[X86_EDX];
        const uint32_t count = services->real_mode ? cpu->reg[X86_ECX] & 0xffff : cpu->reg[X86_ECX];
        uint32_t ax = cpu->reg[X86_EAX];
        if (dos_console_call(&screen, services->video_mode == 3, function, (uint16_t)cpu->reg[X86_EBX], count,
                             cpu->seg[X86_DS].base + offset, (uint8_t)cpu->reg[X86_EDX], &ax)) {
            cpu->reg[X86_EAX] = ax;
            if (function == 0x40) cpu->eflags &= ~1u;
            return true;
        }
    }
    if (services->real_mode) {
        bool handled;
        const bool done = real_dos(bus, cpu, &handled);
        if (handled) return done;
    }
    switch ((cpu->reg[X86_EAX] >> 8) & 255) {
    case 0x25: {
        unsigned number = cpu->reg[X86_EAX] & 255;
        services->interrupt_selector[number] = cpu->seg[X86_DS].selector;
        services->interrupt_offset[number] = cpu->reg[X86_EDX];
        return true;
    }
    case 0x35: {
        unsigned number = cpu->reg[X86_EAX] & 255;
        uint16_t selector = services->interrupt_selector[number];
        if (dos_x86_load_segment(cpu, bus, X86_ES, selector) != DOS_X86_OK) return false;
        cpu->reg[X86_EBX] = services->interrupt_offset[number];
        return true;
    }
    case 0x30:
        cpu->reg[X86_EAX] = (cpu->reg[X86_EAX] & 0xffff0000u) | 5;
        cpu->reg[X86_EBX] = (cpu->reg[X86_EBX] & 0xffff0000u) | 0xff00;
        cpu->reg[X86_ECX] &= 0xffff0000u;
        return true;
    case 0x3d: return open_asset(bus, cpu);
    case 0x3e: case 0x3f: case 0x42: case 0x44:
        return asset_call(bus, cpu, (cpu->reg[X86_EAX] >> 8) & 255);
    case 0x3c: case 0x40:
        return dos_result(cpu, 5);
    case 0xff:
        if ((uint16_t)cpu->reg[X86_EAX] != 0xff00) return false;
        cpu->reg[X86_EAX] |= 255;
        return true;
    case 0x4c:
        cpu->halted = true;
        return true;
    default:
        return false;
    }
}

bool dos_services_start(DosServices *services, DosX86 *cpu, uint8_t *ram, uint32_t ram_size, const DosLeEntry *entry, const char *path) {
    const char *name = path;
    for (const char *p = path; *p; ++p)
        if (*p == '/' || *p == '\\') name = p + 1;
    size_t name_length = strlen(name);
    if (ram_size < 0x100000 || name_length > 251 || entry->first_object < LDT + LDT_ENTRIES * 8) return false;

    memset(services, 0, sizeof *services);
    dos_x86_init_flat(cpu, entry->entry, entry->stack);
    cpu->gdtr_base = GDT;
    cpu->gdtr_limit = 23;
    cpu->ldtr_base = LDT;
    cpu->ldtr_limit = LDT_ENTRIES * 8 - 1;
    services->video_mode = 3;
    services->stk.ram_size = ram_size;
    services->stk_present = dos_asset_read(path, "STKRUN.EXE", 0, NULL, 0) >= 0;
    if (services->stk_present) {
        services->real_vector[0x60] = STK_ENTRY;
        memcpy(ram + STK_ENTRY + 2, "STK", 3);
    }
    services->conventional_start = entry->object_end < VGA_BASE ?
        (entry->object_end + 15) & ~15u : VGA_BASE;
    services->heap_end = ram_size >= 0x101000 ? ram_size & ~0xfffu : 0xa0000;
    uint32_t first = entry->object_end;
    if (ram_size == 0x100000 && services->stk_present) {
        first = 0xc0000;
        services->heap_end = ram_size;
    } else if (ram_size == 0x100000) {
        services->conventional_start = VGA_BASE;
    }
    if (ram_size >= 0x101000 && first < 0x100000) first = 0x100000;
    services->heap_start = first < services->heap_end ? (first + 0xfff) & ~0xfffu : services->heap_end;

    const DosX86Bus setup = { .write = setup_write, .context = ram };
    descriptor(&setup, GDT + 8, 0, 0xfffff, 0x9a, 0xc0);
    descriptor(&setup, GDT + 16, 0, 0xfffff, 0x92, 0xc0);
    descriptor(&setup, LDT + 16, 0, 0xfffff, 0xf2, 0xc0);
    descriptor(&setup, LDT + 32, PSP, 255, 0x92, 0x40);
    descriptor(&setup, LDT + 40, ENVIRONMENT, 255, 0x92, 0x40);
    cpu->seg[X86_ES] = (DosX86Segment){ PSP_SELECTOR, PSP, 255, true };
    cpu->seg[X86_FS] = cpu->seg[X86_GS] = (DosX86Segment){0};

    memcpy(ram + FLAT_TIMER_STUB, flat_timer_stubs, sizeof flat_timer_stubs);
    services->interrupt_selector[8] = services->interrupt_selector[0x1c] = CODE_SELECTOR;
    services->interrupt_offset[8] = FLAT_TIMER_STUB;
    services->interrupt_offset[0x1c] = FLAT_TICK_STUB;

    ram[PSP] = 0xcd;
    ram[PSP + 1] = 0x20;
    ram[PSP + 0x2c] = ENVIRONMENT_SELECTOR;
    ram[PSP + 0x81] = 0x0d;
    ram[ENVIRONMENT + 2] = 1;
    memcpy(ram + ENVIRONMENT + 4, name, name_length + 1);
    return true;
}
