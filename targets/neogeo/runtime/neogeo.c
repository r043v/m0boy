#include "neogeo.h"

#define MD_EXT_BUS
#define MD_THREAD_LOCAL _Thread_local
#define md_trace ng_md_trace
#include "md_trace.h"

#include <string.h>
#include <stdlib.h>

struct NgMachine {
    NgRoms rom;
    NgState state;
    MdFull main;
    z80_t sound;
    NgObserve observe;
    void *user;
    uint32_t exec_offset;
    NgDomain exec_domain;
    uint8_t zfetch;
};



void ng_md_reset(MdFull *cpu);
void ng_md_run(MdFull *cpu, uint32_t cycles);

enum { VBLANK_RELOAD = 240 * NG_LINE_CYCLES + 574,
       VBLANK_IRQ = 240 * NG_LINE_CYCLES + 652, WATCHDOG = 1622015 };

static void emit(NgMachine *m, NgEventKind kind, NgDevice device, NgDomain domain,
                 uint32_t address, uint32_t offset, uint32_t size, uint32_t value)
{
    if (!m->observe) return;
    uint64_t cycle = device == NG_SOUND ? m->state.zcycle * 3 : m->state.cycle;
    const NgEvent e = {kind, device, domain, address, offset, value, size, cycle};
    m->observe(m->user, &e);
}

NgDomain ng_main_rom(const NgMachine *m, uint32_t a, uint32_t *offset)
{
    if ((a < 0x80 && !(m->state.sys & 2)) || (a >= 0xc00000 && a < 0xd00000)) {
        *offset = a & 0x1ffff;
        return NG_BIOS;
    }
    if (a < 0x100000) {
        *offset = a;
        return NG_P;
    }
    if (a >= 0x200000 && a < 0x300000) {
        *offset = m->state.p_bank + (a & 0xfffff);
        return NG_P;
    }
    return NG_NONE;
}

NgDomain ng_sound_rom(const NgMachine *m, uint16_t a, uint32_t *offset)
{
    if (a < 0x8000) {
        *offset = a;
        return (m->state.sys & 0x20) || !m->rom.sm1.size ? NG_M : NG_SM1;
    }
    if (a >= 0xf800) return NG_NONE;
    unsigned window = a < 0xc000 ? 3 : a < 0xe000 ? 2 : a < 0xf000 ? 1 : 0;
    unsigned bits = 11 + window;
    *offset = (((unsigned)m->state.m_bank[window] << bits) | (a & ((1u << bits) - 1))) % m->rom.m.size;
    return NG_M;
}

static uint8_t rom_byte(NgRom rom, uint32_t off)
{
    return off < rom.size ? rom.bytes[off] : 0xff;
}

static uint16_t video_read(const NgState *s, unsigned reg)
{
    switch (reg) {
    case 0: case 2: return s->vread;
    case 4: return s->vmod;
    case 6: {
        unsigned y = (unsigned)(s->cycle / NG_LINE_CYCLES % NG_LINES) + 0x100;
        if (y >= 0x200) y -= 0x108;
        return (uint16_t)(y << 7 | (s->anim & 7));
    }
    default: return 0xffff;
    }
}

static uint32_t main_read(const NgMachine *m, uint32_t a, unsigned n,
                          NgDomain *domain, uint32_t *off)
{
    const NgState *s = &m->state;
    *off = a;
    *domain = ng_main_rom(m, a, off);
    const uint8_t *ram = NULL;
    NgRom rom = {0};
    uint16_t io = 0xffff;
    switch (*domain) {
    case NG_P: rom = m->rom.p; break;
    case NG_BIOS: rom = m->rom.bios; break;
    default:
        if ((a >> 20) == 1) {
            *domain = NG_WRAM;
            *off = a & 0xffff;
            ram = s->wram;
        } else if ((a >> 20) == 0xd) {
            *domain = NG_SRAM;
            *off = a & 0xffff;
            ram = s->sram;
        } else if ((a >> 22) == 1) {
            *domain = NG_PALETTE;
            *off = (a & 0x1fff) | ((s->sys & 0x80) ? 0x2000 : 0);
            io = s->palette[*off >> 13][(*off & 0x1fff) >> 1];
        } else if ((a >> 20) == 3) {
            *domain = NG_IO;
            switch (a & 0xfe0000) {
            case 0x300000:
                io = (uint16_t)((uint8_t)~s->input.p1 << 8 |
                                ((a & 0x80) ? (s->input.test ? 0x7f : 0xff) : s->input.dips));
                break;
            case 0x320000: {
                unsigned pulse = s->rtc_half_period
                    ? 1u ^ (unsigned)((s->cycle - s->rtc_pulse_origin) / s->rtc_half_period & 1) : 0;
                unsigned data = s->rtc_command == 1 ? s->rtc_shift & 1 :
                    1u ^ (unsigned)((s->cycle - s->rtc_data_origin) / 6000000 & 1);
                io = (uint16_t)(s->sound_reply << 8 | data << 7 | pulse << 6 | (0x3f & ~s->input.coins));
                break;
            }
            case 0x340000: io = (uint16_t)((uint8_t)~s->input.p2 << 8 | 0xff); break;
            case 0x380000: io = (uint16_t)((uint8_t)~s->input.starts << 8 | 0xff); break;
            case 0x3c0000: io = video_read(s, a & 14); break;
            }
        }
        break;
    }
    if (rom.bytes) return n == 1 ? rom_byte(rom, *off) :
                                  rom_byte(rom, *off) << 8 | rom_byte(rom, *off + 1);
    if (ram) return n == 1 ? ram[*off] : ram[*off] << 8 | ram[(*off + 1) & 0xffff];
    return n == 2 ? io : (io >> ((a & 1) ? 0 : 8)) & 0xff;
}

uint16_t ng_peek16(const NgMachine *m, uint32_t a)
{
    NgDomain domain;
    uint32_t off;
    return (uint16_t)main_read(m, a & 0xffffff, 2, &domain, &off);
}

static uint32_t main_read_cb(void *user, uint32_t a, unsigned n)
{
    NgMachine *m = user;
    NgDomain domain;
    uint32_t off;
    uint32_t value = main_read(m, a, n, &domain, &off);
    if (!md_trace.quiet) emit(m, NG_READ, NG_MAIN, domain, a, off, n, value);
    return value;
}

static void raster_reload(NgState *s)
{
    s->raster_at = (s->cycle & ~(uint64_t)1) + 2 * ((uint64_t)s->timer_reload + 1);
}

static void video_write(NgMachine *m, unsigned reg, uint16_t value)
{
    NgState *s = &m->state;
    switch (reg) {
    case 0:
        s->vaddr = value & ((value & 0x8000) ? 0x87ff : 0x7fff);
        s->vread = s->vram[s->vaddr];
        break;
    case 2:
        s->vram[s->vaddr] = value;
        emit(m, NG_WRITE, NG_VIDEO, NG_VRAM, s->vaddr, 2u * s->vaddr, 2, value);
        s->vaddr = (uint16_t)((s->vaddr & 0x8000) | ((s->vaddr + s->vmod) & 0x7fff));
        if (s->vaddr & 0x8000) s->vaddr &= 0x87ff;
        s->vread = s->vram[s->vaddr];
        break;
    case 4: s->vmod = value; break;
    case 6: s->vmode = value; break;
    case 8: s->timer_reload = (s->timer_reload & 0xffff) | ((uint32_t)value << 16); break;
    case 10:
        s->timer_reload = (s->timer_reload & 0xffff0000) | value;
        if (s->vmode & 0x20) raster_reload(s);
        break;
    case 12:
        s->irq &= (uint8_t)~value;
        break;
    }
}

static void sound_latch(NgMachine *m, uint8_t value)
{
    NgState *s = &m->state;
    if (s->nmi_enable && !s->sound_pending) m->sound.nmi = 1;
    s->sound_pending = 1;
    s->sound_command = value;
}

static unsigned bcd(unsigned value) { return value / 10 * 16 + value % 10; }

static uint64_t rtc_date(const NgState *s)
{
    uint64_t seconds = s->rtc_epoch + s->cycle / 12000000;
    unsigned days = (unsigned)(seconds / 86400);
    unsigned weekday = (days + 6) % 7; /* 2000-01-01 was Saturday. */
    unsigned year = 2000, month = 1;
    static const unsigned month_days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    for (;;) {
        unsigned leap = !(year % 4) && (year % 100 || !(year % 400));
        unsigned length = month_days[month - 1] + (month == 2 && leap);
        if (days < length) break;
        days -= length;
        if (++month == 13) { month = 1; ++year; }
    }
    return (uint64_t)bcd(year % 100) << 40 | (uint64_t)(month << 4 | weekday) << 32 |
           (uint64_t)bcd(days + 1) << 24 | bcd(seconds / 3600 % 24) << 16 |
           bcd(seconds / 60 % 60) << 8 | bcd(seconds % 60);
}

static void rtc_write(NgState *s, unsigned pins)
{
    static const uint32_t half_period[] = {
        93750, 23437, 2929, 1464, 6000000, 60000000, 180000000, 360000000
    };
    if (!(s->rtc_pins & 2) && (pins & 2)) {
        if (s->rtc_command == 1) s->rtc_shift = (s->rtc_shift >> 1) | (uint64_t)(s->rtc_serial & 1) << 47;
        s->rtc_serial = (uint8_t)((s->rtc_serial >> 1) | ((pins & 1) << 3));
    }
    if (!(s->rtc_pins & 4) && (pins & 4)) {
        unsigned command = s->rtc_serial;
        s->rtc_command = (uint8_t)command;
        if (!command || command == 3) s->rtc_data_origin = s->cycle;
        if (command == 3) s->rtc_shift = rtc_date(s);
        if (command >= 4 && command <= 11) {
            s->rtc_half_period = half_period[command - 4];
            s->rtc_pulse_origin = s->cycle;
        } else if (command == 0 && !s->rtc_half_period) {
            s->rtc_half_period = half_period[0];
            s->rtc_pulse_origin = s->cycle;
        }
    }
    s->rtc_pins = (uint8_t)pins;
}

static void main_write_cb(void *user, uint32_t a, unsigned n, uint32_t value)
{
    NgMachine *m = user;
    NgState *s = &m->state;
    NgDomain domain = NG_NONE;
    uint32_t off = a;
    unsigned byte = value & 0xff;
    if ((a >> 20) == 1 || (a >> 20) == 0xd) {
        uint8_t *ram = (a >> 20) == 1 ? s->wram : s->sram;
        domain = ram == s->wram ? NG_WRAM : NG_SRAM;
        off = a & 0xffff;
        if (domain == NG_WRAM || (s->sys & 0x40)) {
            if (n == 2) ram[off] = (uint8_t)(value >> 8);
            ram[(off + n - 1) & 0xffff] = (uint8_t)byte;
        }
    } else if ((a >> 22) == 1) {
        domain = NG_PALETTE;
        off = (a & 0x1fff) | ((s->sys & 0x80) ? 0x2000 : 0);
        uint16_t *p = &s->palette[off >> 13][(off & 0x1fff) >> 1];
        *p = n == 2 ? value : (a & 1) ? (*p & 0xff00) | byte : (*p & 0xff) | (byte << 8);
    } else if (a >= 0x2ffff0 && a < 0x300000) {
        off = s->p_bank;
        s->p_bank = (1 + (value & 7)) * 0x100000;
        if (s->p_bank >= m->rom.p.size) s->p_bank = m->rom.p.size > 0x100000 ? 0x100000 : 0;
        if (s->p_bank != off) emit(m, NG_BANK, NG_MAIN, NG_P, a, off, 0, s->p_bank);
        domain = NG_IO;
        off = a;
    } else if ((a >> 20) == 3) {
        domain = NG_IO;
        switch (a & 0xfe0000) {
        case 0x300000:
            if (n == 2 || (a & 1)) s->watchdog_at = s->cycle + WATCHDOG;
            break;
        case 0x320000:
            if (!(a & 1)) sound_latch(m, (uint8_t)(n == 2 ? value >> 8 : value));
            break;
        case 0x380000:
            if (n == 2 || (a & 1)) {
                unsigned reg = (a & 0xfe) >> 1;
                s->board_io[reg] = (uint8_t)byte;
                if (reg == 0x28) rtc_write(s, byte);
            }
            break;
        case 0x3a0000:
            if (n == 2 || (a & 1)) {
                unsigned bit = 1u << ((a >> 1) & 7);
                uint8_t old = s->sys;
                s->sys = (uint8_t)((s->sys & ~bit) | ((a & 16) ? bit : 0));
                if ((old ^ s->sys) & bit) {
                    NgDomain target = bit == 2 ? NG_P : bit == 0x20 ? NG_M : bit == 0x80 ? NG_PALETTE : NG_IO;
                    emit(m, NG_BANK, NG_BOARD, target, a, old, 0, s->sys);
                }
            }
            break;
        case 0x3c0000:
            if (!(a & 1)) video_write(m, a & 14, (uint16_t)(n == 2 ? value : byte * 0x101));
            break;
        }
    }
    emit(m, NG_WRITE, NG_MAIN, domain, a, off, n, value);
}

static unsigned main_irq(void *user)
{
    const NgMachine *m = user;
    unsigned irq = m->state.irq;
    return irq & 1 ? 3 : irq & 2 ? 2 : irq & 4 ? 1 : 0;
}

static void main_ack(void *user, unsigned level)
{
    NgMachine *m = user;
    emit(m, NG_IRQ, NG_MAIN, NG_IO, m->main.pc, 0, 0, level);
}

static void main_start(void *user, MdFull *cpu, uint32_t pc, uint16_t opcode)
{
    NgMachine *m = user;
    (void)cpu;
    (void)opcode;
    m->exec_offset = pc;
    m->exec_domain = ng_main_rom(m, pc & 0xffffff, &m->exec_offset);
    if (m->exec_domain == NG_NONE && (pc & 0xf00000) == 0x100000) {
        m->exec_domain = NG_WRAM;
        m->exec_offset = pc & 0xffff;
    }
}

static void main_end(void *user, MdFull *cpu, uint32_t pc, uint32_t next)
{
    NgMachine *m = user;
    (void)next;
    emit(m, NG_EXEC, NG_MAIN, m->exec_domain, pc, m->exec_offset, 2 + md_trace.fetched, cpu->last_opcode);
}

static uint8_t sound_read(void *user, uint16_t a)
{
    NgMachine *m = user;
    uint32_t off = a;
    NgDomain d = ng_sound_rom(m, a, &off);
    uint8_t v;
    if (d == NG_NONE) {
        d = NG_ZRAM;
        off = a & 0x7ff;
        v = m->state.zram[off];
    } else v = rom_byte(d == NG_M ? m->rom.m : m->rom.sm1, off);
    if (!m->zfetch) emit(m, NG_READ, NG_SOUND, d, a, off, 1, v);
    return v;
}

static void sound_write(void *user, uint16_t a, uint8_t v)
{
    NgMachine *m = user;
    if (a >= 0xf800) m->state.zram[a & 0x7ff] = v;
    emit(m, NG_WRITE, NG_SOUND, a >= 0xf800 ? NG_ZRAM : NG_NONE, a, a & 0x7ff, 1, v);
}

static uint8_t sound_in(void *user, uint16_t a)
{
    NgMachine *m = user;
    NgState *s = &m->state;
    unsigned port = a & 0xff;
    unsigned v = 0xff;
    if (port == 0) v = s->sound_command;
    else if (port == 4) v = s->ym_status & 3;
    else if (port == 6) v = s->ym_status & 0xfc;
    else if ((port & 0x8c) == 8) {
        unsigned index = port & 3;
        uint8_t old = s->m_bank[index];
        s->m_bank[index] = (uint8_t)(a >> 8);
        if (old != s->m_bank[index]) emit(m, NG_BANK, NG_SOUND, NG_M, a, old, 0, s->m_bank[index]);
        v = 0;
    }
    emit(m, NG_READ, NG_SOUND, NG_ZPORT, a, port, 1, v);
    return (uint8_t)v;
}

static unsigned ym_period(const NgState *s, unsigned i)
{
    const uint8_t *r = s->ym_regs[0];
    return i ? (256u - r[0x26]) * 1728u : (1024u - (r[0x24] * 4u | (r[0x25] & 3))) * 108u;
}

static void sound_out(void *user, uint16_t a, uint8_t v)
{
    NgMachine *m = user;
    NgState *s = &m->state;
    unsigned port = a & 0xff;
    switch (port) {
    case 0: s->sound_pending = 0; break;
    case 4: case 6: s->ym_addr[(port - 4) >> 1] = v; break;
    case 5: case 7: {
        unsigned bank = (port - 5) >> 1;
        unsigned reg = s->ym_addr[bank];
        uint8_t old = s->ym_regs[bank][reg];
        s->ym_regs[bank][reg] = v;
        if (!bank && reg == 0x27) {
            s->ym_status &= (uint8_t)~((v >> 4) & 3);
            for (unsigned i = 0; i < 2; ++i) {
                unsigned bit = 1u << i;
                if (!(v & bit)) s->ym_at[i] = 0;
                else if (!(old & bit)) s->ym_at[i] = s->zcycle * 3 + ym_period(s, i);
            }
        }
        break;
    }
    case 8:
        if (!s->nmi_enable && s->sound_pending) m->sound.nmi = 1;
        s->nmi_enable = 1;
        break;
    case 0x18: s->nmi_enable = 0; break;
    case 0x0c: s->sound_reply = v; break;
    }
    emit(m, NG_WRITE, NG_SOUND, NG_ZPORT, a, port, 1, v);
}

static void sound_step(NgMachine *m)
{
    z80_t *c = &m->sound;
    NgState *s = &m->state;
    for (unsigned i = 0; i < 2; ++i) {
        if (s->ym_at[i] && s->zcycle * 3 >= s->ym_at[i]) {
            if (s->ym_regs[0][0x27] & (4u << i)) s->ym_status |= (uint8_t)(1u << i);
            s->ym_at[i] += ym_period(s, i);
        }
    }
    c->irq = !!(s->ym_status & 3);
    int irq = c->nmi ? 2 : c->irq && c->iff1 && !c->ei_delay;
    unsigned cycles = z80_service(c);
    if (irq && cycles) emit(m, NG_IRQ, NG_SOUND, NG_ZPORT, c->pc, 0, 0, (uint32_t)irq);
    if (!cycles && !c->fault) {
        uint16_t pc = c->pc;
        z80_decoded_t d;
        m->zfetch = 1;
        int ok = z80_decode(c, &d);
        m->zfetch = 0;
        if (!ok) { c->fault = 1; return; }
        uint32_t off = pc;
        NgDomain domain = ng_sound_rom(m, pc, &off);
        if (domain == NG_NONE) { domain = NG_ZRAM; off = pc & 0x7ff; }
        emit(m, NG_EXEC, NG_SOUND, domain, pc, off, d.length, d.opcode);
        cycles = z80_execute_decoded(c, &d);
        z80_finish(c, cycles);
    }
    s->zcycle += cycles;
}

void ng_reset(NgMachine *m)
{
    NgState *s = &m->state;
    s->sys = 0x20;
    s->p_bank = m->rom.p.size > 0x100000 ? 0x100000 : 0;
    s->m_bank[0] = 0x1e;
    s->m_bank[1] = 0x0e;
    s->m_bank[2] = 6;
    s->m_bank[3] = 2;
    s->nmi_enable = s->sound_pending = s->sound_command = s->sound_reply = 0;
    s->ym_status = 0;
    memset(s->ym_regs, 0, sizeof s->ym_regs);
    memset(s->ym_addr, 0, sizeof s->ym_addr);
    s->ym_at[0] = s->ym_at[1] = 0;
    s->irq = 1;
    s->raster_at = 0;
    s->zcycle = s->cycle / 3;
    s->watchdog_at = s->cycle + WATCHDOG;
    z80_reset(&m->sound);
    ng_md_reset(&m->main);
    emit(m, NG_RESET, NG_BOARD, NG_NONE, m->main.pc, 0, 0, 0);
}

static int ng_init(NgMachine *m, const NgRoms *rom)
{
    if (!rom->p.bytes || rom->p.size < 0x80 || !rom->bios.bytes || rom->bios.size < 0x80 ||
        !rom->m.bytes || !rom->m.size) return 0;
    memset(m, 0, sizeof *m);
    m->rom = *rom;
    m->main.ext_rd = main_read_cb;
    m->main.ext_wr = main_write_cb;
    m->main.ext_level = main_irq;
    m->main.ext_ack = main_ack;
    m->main.ext_user = m;
    m->sound.user = m;
    m->sound.read = sound_read;
    m->sound.write = sound_write;
    m->sound.in = sound_in;
    m->sound.out = sound_out;
    m->state.input.dips = 0xff;
    m->state.rtc_epoch = 315619200; /* 2010-01-01 */
    ng_reset(m);
    return 1;
}

NgMachine *ng_create(const NgRoms *rom)
{
    NgMachine *m = malloc(sizeof *m);
    if (m && !ng_init(m, rom)) {
        free(m);
        return NULL;
    }
    return m;
}

void ng_destroy(NgMachine *m) { free(m); }
void ng_observe(NgMachine *m, NgObserve observe, void *user)
{
    m->observe = observe;
    m->user = user;
}
NgState *ng_state(NgMachine *m) { return &m->state; }

void ng_main_state(const NgMachine *m, NgMainState *cpu)
{
    const MdFull *c = &m->main;
    memset(cpu, 0, sizeof *cpu);
    memcpy(cpu->d, c->d, sizeof cpu->d);
    memcpy(cpu->a, c->a, sizeof cpu->a);
    cpu->pc = c->pc & 0xffffff;
    cpu->usp = c->usp;
    cpu->cycles = c->cycles;
    cpu->instructions = c->instructions;
    cpu->sr = c->sr;
    cpu->opcode = c->last_opcode;
    cpu->stopped = c->stopped;
    cpu->fault = c->fault;
}

const z80_t *ng_sound_state(const NgMachine *m) { return &m->sound; }

void ng_save(const NgMachine *m, NgSnapshot *out)
{
    memset(out, 0, sizeof *out);
    out->board = m->state;
    ng_main_state(m, &out->main);
    memcpy(out->sound, &m->sound, sizeof out->sound);
}

void ng_load(NgMachine *m, const NgSnapshot *in)
{
    const NgMainState *cpu = &in->main;
    MdFull *c = &m->main;
    m->state = in->board;
    memcpy(c->d, cpu->d, sizeof c->d);
    memcpy(c->a, cpu->a, sizeof c->a);
    c->pc = cpu->pc;
    c->usp = cpu->usp;
    c->cycles = c->frame_cycles = cpu->cycles;
    c->instructions = cpu->instructions;
    c->sr = cpu->sr;
    c->last_opcode = cpu->opcode;
    c->stopped = cpu->stopped;
    c->fault = cpu->fault;
    memcpy(&m->sound, in->sound, sizeof in->sound);
}

void ng_set_pc(NgMachine *m, uint32_t pc)
{
    m->main.pc = pc & 0xffffff;
    m->main.stopped = 0;
}

int ng_md_invert(MdFull *cpu, int condition);
int ng_invert_condition(NgMachine *m, int condition)
{
    return ng_md_invert(&m->main, condition);
}

void ng_poke(NgMachine *m, uint32_t address, uint8_t value)
{
    NgObserve observer = m->observe;
    m->observe = NULL;
    main_write_cb(m, address & 0xffffff, 1, value);
    m->observe = observer;
}

int ng_step(NgMachine *m)
{
    NgState *s = &m->state;
    uint32_t previous = m->main.cycles;
    MdTrace trace = md_trace;
    md_trace = (MdTrace){.user = m, .step = main_start, .end = main_end};
    ng_md_run(&m->main, 1);
    md_trace = trace;
    unsigned elapsed = m->main.cycles - previous;
    if (!elapsed || m->main.fault) return 0;
    while (elapsed--) {
        ++s->cycle;
        if (s->cycle == s->raster_at) {
            if (s->vmode & 0x10) s->irq |= 2;
            if (s->vmode & 0x80) raster_reload(s);
        }
        unsigned phase = (unsigned)(s->cycle % NG_FRAME_CYCLES);
        if (phase == VBLANK_RELOAD && (s->vmode & 0x40)) raster_reload(s);
        if (phase == VBLANK_IRQ) s->irq |= 4;
        if (phase == 0) {
            ++s->frame;
            if (!s->anim_timer) {
                s->anim_timer = (uint8_t)(s->vmode >> 8);
                ++s->anim;
            } else --s->anim_timer;
            emit(m, NG_FRAME, NG_VIDEO, NG_NONE, 0, 0, 0, (uint32_t)s->frame);
        }
        if (s->cycle >= s->watchdog_at) ng_reset(m);
        if (!m->sound.fault && s->zcycle * 3 < s->cycle) sound_step(m);
    }
    return !m->sound.fault;
}

int ng_frame(NgMachine *m)
{
    uint64_t n = m->state.frame;
    do {
        if (!ng_step(m)) return 0;
    } while (m->state.frame == n);
    return 1;
}

static uint8_t video_rom(NgMachine *m, NgRom rom, NgDomain domain, uint32_t off, unsigned n)
{
    if (!rom.size) return 0;
    off %= rom.size;
    uint32_t value = rom.bytes[off];
    if (m->observe) {
        for (unsigned i = 1; i < n; ++i) value = value << 8 | rom.bytes[(off + i) % rom.size];
        emit(m, NG_READ, NG_VIDEO, domain, off, off, n, value);
    }
    return rom.bytes[off];
}

static uint32_t color(uint16_t word, int shadow)
{
    unsigned r = ((word >> 7) & 30) | ((word >> 14) & 1);
    unsigned g = ((word >> 3) & 30) | ((word >> 13) & 1);
    unsigned b = ((word << 1) & 30) | ((word >> 12) & 1);
    unsigned scale = shadow ? ((word & 0x8000) ? 128 : 150) : ((word & 0x8000) ? 225 : 255);
    return 0xff000000u | (r * scale / 31 << 16) | (g * scale / 31 << 8) | b * scale / 31;
}

static void fixed_row(NgMachine *m, const uint32_t *palette, unsigned y, uint32_t *row)
{
    const NgState *s = &m->state;
    unsigned cart = !!(s->sys & 0x20);
    NgRom rom = cart ? m->rom.s : m->rom.sfix;
    if (!rom.size) return;
    static const unsigned offsets[] = {16, 24, 0, 8};
    for (unsigned x = 0; x < NG_WIDTH / 8; ++x) {
        uint16_t word = s->vram[0x7000 + x * 32 + y / 8];
        unsigned addr = (word & 0xfff) * 32 + (y & 7);
        const uint32_t *pens = palette + (word >> 12) * 16;
        for (unsigned i = 0; i < 4; ++i) {
            uint8_t pix = video_rom(m, rom, cart ? NG_S : NG_SFIX, addr + offsets[i], 1);
            if (pix & 15) row[x * 8 + i * 2] = pens[pix & 15];
            if (pix >> 4) row[x * 8 + i * 2 + 1] = pens[pix >> 4];
        }
    }
}

static void sprite_row(NgMachine *m, const uint32_t *palette, unsigned line, uint32_t *row)
{
    static const uint16_t zoom_mask[] = {
        0x0080, 0x0880, 0x0888, 0x2888, 0x288a, 0x2a8a, 0x2aaa, 0xaaaa,
        0xaaea, 0xbaea, 0xbaeb, 0xbbeb, 0xbbef, 0xfbef, 0xfbff, 0xffff
    };
    NgState *s = &m->state;
    if (!m->rom.c.size || !m->rom.lo.size) return;
    unsigned x = 0, y = 0, h = 0, width = 0, zoom_y = 0, active = 0;
    for (unsigned i = 0; i < 381 && active < 96; ++i) {
        uint16_t vertical = s->vram[0x8200 + i];
        uint16_t zoom = s->vram[0x8000 + i];
        if (vertical & 0x40) x = (x + width) & 511;
        else {
            x = s->vram[0x8400 + i] >> 7;
            y = (512 - (vertical >> 7)) & 511;
            h = vertical & 63;
            zoom_y = zoom & 255;
        }
        width = ((zoom >> 8) & 15) + 1;
        unsigned dy = (line - y) & 511;
        if (!h || (h < 32 && dy >= 16 * h)) continue;
        ++active;
        if (x >= NG_WIDTH && x <= 496) continue;
        unsigned backwards = dy >> 8;
        unsigned zy = (dy & 255) ^ (backwards ? 255 : 0);
        if (h > 32) {
            unsigned repeat = 2 * (zoom_y + 1);
            zy %= repeat;
            if (zy > zoom_y) {
                zy = repeat - 1 - zy;
                backwards ^= 1;
            }
        }
        unsigned line_tile = video_rom(m, m->rom.lo, NG_LO, zoom_y * 256 + zy, 1);
        unsigned tile = (line_tile >> 4) ^ (backwards ? 31 : 0);
        unsigned py = (line_tile & 15) ^ (backwards ? 15 : 0);
        unsigned cell = i * 64 + tile * 2;
        uint16_t attr = s->vram[cell + 1];
        unsigned code = s->vram[cell] | ((attr & 0xf0u) << 12);
        if (!(s->vmode & 8)) {
            unsigned mask = attr & 8 ? 7 : attr & 4 ? 3 : 0;
            code = (code & ~mask) | (s->anim & mask);
        }
        if (attr & 2) py ^= 15;
        unsigned base = (code * 128 + py * 4) % m->rom.c.size;
        unsigned dst = x;
        uint16_t mask = zoom_mask[width - 1];
        for (unsigned half = 0; half < 2; ++half) {
            unsigned src = base + ((half ^ (attr & 1)) ? 0 : 64);
            uint8_t planes[4];
            for (unsigned j = 0; j < 4; ++j) planes[j] = m->rom.c.bytes[(src + j) % m->rom.c.size];
            video_rom(m, m->rom.c, NG_C, src, 4);
            for (unsigned p = 0; p < 8; ++p) {
                if (!(mask & (0x8000u >> (half * 8 + p)))) continue;
                unsigned bit = p ^ ((attr & 1) ? 7 : 0);
                unsigned pixel = ((planes[0] >> bit) & 1) | ((planes[2] >> bit) & 1) << 1 |
                                 ((planes[1] >> bit) & 1) << 2 | ((planes[3] >> bit) & 1) << 3;
                if (dst < NG_WIDTH && pixel) row[dst] = palette[(attr >> 8) * 16 + pixel];
                dst = (dst + 1) & 511;
            }
        }
    }
}

void ng_render(NgMachine *m, uint32_t pixels[NG_WIDTH * NG_HEIGHT])
{
    const NgState *s = &m->state;
    const uint16_t *words = s->palette[s->sys >> 7];
    uint32_t palette[0x1000];
    for (unsigned n = 0; n < 0x1000; ++n) palette[n] = color(words[n], s->sys & 1);
    for (unsigned y = 0; y < NG_HEIGHT; ++y) {
        uint32_t *row = pixels + y * NG_WIDTH;
        for (unsigned x = 0; x < NG_WIDTH; ++x) row[x] = palette[0xfff];
        sprite_row(m, palette, y + 16, row);
        fixed_row(m, palette, y + 16, row);
    }
}
