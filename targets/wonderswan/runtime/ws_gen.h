/* Helpers shared by the generated V30MZ regions (ws_gen.c) and the
 * WonderSwan runtime's native dispatcher.  The generated code keeps the
 * guest registers and flags in C locals; these inline helpers implement the
 * bus fast path, the lazy flag formulas (only the bits in `live` are
 * written) and the rare operations whose state is the interpreter's. */
#ifndef M0BOY_WS_GEN_H
#define M0BOY_WS_GEN_H

#include "ws.h"

#ifdef WS_NATIVE

enum {
    WS_CF = 1, WS_PF = 4, WS_AF = 16, WS_ZF = 64, WS_SF = 128,
    WS_TF = 256, WS_IF = 512, WS_DF = 1024, WS_OF = 2048,
    WS_FLAGS_FIXED = 0xf002, WS_FLAGS_WRITABLE = 0x0fd5,
    WS_ARITH = WS_CF | WS_PF | WS_AF | WS_ZF | WS_SF | WS_OF
};

/* the runtime's generated-code interface (ws_gen.c) */
extern int ws_gen_next;
extern int ws_gen_status;
int ws_gen_lookup(Ws *ws, uint32_t rom_offset, int hint);
unsigned ws_gen_region(int entry);
void ws_gen_enter(Ws *ws, int entry, int32_t budget, WsLineSink sink, void *context);

static inline uint32_t ws_gen_addr(uint16_t seg, uint16_t off)
{
    return (((uint32_t)seg << 4) + (uint32_t)off) & 0xfffffu;
}

static inline unsigned ws_gen_ram_size(const Ws *ws)
{
#if WS_ENABLE_BIZHAWK_TIMING
    if (ws->bizhawk_timing)
        return WS_RAM_SIZE;
#endif
#if WS_ENABLE_COLOR
    if (ws->video_mode & 0x80)
        return WS_RAM_SIZE;
#else
    (void)ws;
#endif
    return WS_MONO_RAM_SIZE;
}

/* Ordinary work RAM is the common case: a bounds check and a direct byte
 * load/store.  Everywhere else (BIOS, SRAM, cartridge, flash) keeps the
 * runtime's bus semantics. */
static inline uint8_t ws_gen_rd8(Ws *ws, uint32_t address)
{
    address &= 0xfffffu;
    if (address < ws_gen_ram_size(ws))
        return ws->ram[address];
    return ws_read(ws, address);
}

static inline uint16_t ws_gen_rd16(Ws *ws, uint32_t address)
{
    uint16_t lo = ws_gen_rd8(ws, address);
    uint16_t hi = ws_gen_rd8(ws, (address + 1u) & 0xfffffu);
    return (uint16_t)(lo | (hi << 8));
}

static inline void ws_gen_wr8(Ws *ws, uint32_t address, uint8_t value)
{
    address &= 0xfffffu;
    if (address < ws_gen_ram_size(ws)) {
        ws->ram[address] = value;
        WS_VIDEO_MARK(address);
    } else
        ws_write(ws, address, value);
}

static inline void ws_gen_wr16(Ws *ws, uint32_t address, uint16_t value)
{
    ws_gen_wr8(ws, address, (uint8_t)value);
    ws_gen_wr8(ws, (address + 1u) & 0xfffffu, (uint8_t)(value >> 8));
}

static inline uint32_t ws_gen_in(Ws *ws, uint16_t port, bool word)
{
    uint32_t value = ws_in(ws, port);
    if (word)
        value |= (uint32_t)ws_in(ws, (uint16_t)(port + 1u)) << 8;
    return value;
}

static inline void ws_gen_out(Ws *ws, uint16_t port, bool word, uint32_t value)
{
    ws_out(ws, port, (uint8_t)value);
    if (word)
        ws_out(ws, (uint16_t)(port + 1u), (uint8_t)(value >> 8));
}

/* ---- flags: the interpreter's formulas, writing only live bits -------- */

static inline int ws_gen_parity_even(uint32_t value)
{
    unsigned p = (unsigned)value & 255u;
    p ^= p >> 4;
    p ^= p >> 2;
    p ^= p >> 1;
    return !(p & 1u);
}

static inline uint16_t ws_gen_flags_add(uint16_t fl, uint32_t left, uint32_t right,
                                        uint32_t raw, bool word, bool subtract,
                                        unsigned carry_in, uint16_t live)
{
    uint16_t out = fl;
    uint16_t m = (uint16_t)(live & WS_ARITH);
    if (!m) return out;
    uint32_t sign = word ? 0x8000u : 0x80u;
    uint32_t mask = sign * 2u - 1u;
    (void)carry_in;
    if (m & WS_CF) {
        out &= (uint16_t)~WS_CF;
        if (raw & (mask + 1u)) out |= WS_CF;
    }
    if (m & WS_AF) {
        out &= (uint16_t)~WS_AF;
        if ((left ^ right ^ raw) & 16u) out |= WS_AF;
    }
    if (m & WS_OF) {
        out &= (uint16_t)~WS_OF;
        if ((((subtract ? (left ^ right) : ~(left ^ right)) & (left ^ raw)) & sign))
            out |= WS_OF;
    }
    uint32_t result = raw & mask;
    if (m & WS_PF) {
        out &= (uint16_t)~WS_PF;
        if (ws_gen_parity_even(result & 255u)) out |= WS_PF;
    }
    if (m & WS_ZF) {
        out &= (uint16_t)~WS_ZF;
        if (!result) out |= WS_ZF;
    }
    if (m & WS_SF) {
        out &= (uint16_t)~WS_SF;
        if (result & sign) out |= WS_SF;
    }
    return out;
}

static inline uint16_t ws_gen_flags_logic(uint16_t fl, uint32_t result, bool word, uint16_t live)
{
    uint16_t out = fl;
    uint16_t m = (uint16_t)(live & WS_ARITH);
    if (!m) return out;
    out &= (uint16_t)~(m & (WS_CF | WS_AF | WS_OF));
    uint32_t sign = word ? 0x8000u : 0x80u;
    uint32_t mask = sign * 2u - 1u;
    uint32_t r = result & mask;
    if (m & WS_PF) {
        out &= (uint16_t)~WS_PF;
        if (ws_gen_parity_even(r & 255u)) out |= WS_PF;
    }
    if (m & WS_ZF) {
        out &= (uint16_t)~WS_ZF;
        if (!r) out |= WS_ZF;
    }
    if (m & WS_SF) {
        out &= (uint16_t)~WS_SF;
        if (r & sign) out |= WS_SF;
    }
    return out;
}

static inline uint16_t ws_gen_flags_mul(uint16_t fl, bool overflow, uint16_t live)
{
    uint16_t m = (uint16_t)(live & (WS_CF | WS_OF));
    if (!m) return fl;
    uint16_t out = fl & (uint16_t)~m;
    if (overflow) out |= m;
    return out;
}

static inline uint32_t ws_gen_shift(uint16_t *fl, uint32_t value, unsigned count,
                                    bool word, unsigned operation, uint16_t live)
{
    uint32_t sign = word ? 0x8000u : 0x80u;
    uint32_t mask = sign * 2u - 1u;
    uint32_t result = value & mask;
    if (!count) return result;
    uint16_t flags = *fl;
    bool carry = (flags & WS_CF) != 0;
    for (unsigned bit = 0; bit < count; ++bit) {
        if (operation == 2) {
            bool next = (result & sign) != 0;
            result = ((result << 1) & mask) | (carry ? 1u : 0u);
            carry = next;
        } else if (operation == 3) {
            bool next = (result & 1u) != 0;
            result = (result >> 1) | (carry ? sign : 0u);
            carry = next;
        } else if (operation == 0) {
            carry = (result & sign) != 0;
            result = ((result << 1) & mask) | (carry ? 1u : 0u);
        } else if (operation == 1) {
            carry = (result & 1u) != 0;
            result = (result >> 1) | (carry ? sign : 0u);
        } else if (operation == 4) {
            carry = (result & sign) != 0;
            result = (result << 1) & mask;
        } else {
            carry = (result & 1u) != 0;
            result = (result >> 1) | (operation == 7 ? (result & sign) : 0u);
        }
    }
    uint16_t out = flags;
    uint16_t m = (uint16_t)(live & WS_ARITH);
    uint32_t overflow = operation == 0 || operation == 2 || operation == 4
                        ? result ^ (carry ? sign : 0u)
                        : operation == 1 || operation == 3 ? result ^ (result << 1)
                                                           : value ^ result;
    if (operation >= 4) {
        out &= (uint16_t)~m;
        if ((m & WS_PF) && ws_gen_parity_even(result & 255u)) out |= WS_PF;
        if ((m & WS_ZF) && !result) out |= WS_ZF;
        if ((m & WS_SF) && (result & sign)) out |= WS_SF;
        if ((m & WS_CF) && carry) out |= WS_CF;
    } else {
        out &= (uint16_t)~(m & (WS_CF | WS_OF));
        if ((m & WS_CF) && carry) out |= WS_CF;
    }
    if (count == 1 && (m & WS_OF) && (overflow & sign)) out |= WS_OF;
    *fl = out;
    return result;
}

static inline int32_t ws_gen_signed_value(uint32_t value, unsigned bits)
{
    uint32_t sign = UINT32_C(1) << (bits - 1);
    return (int32_t)(value & (sign - 1)) - (value & sign ? (int32_t)(sign - 1) : 0)
           - ((value & sign) != 0);
}

static inline void ws_gen_push16(Ws *ws, uint16_t *sp, uint16_t ss, uint16_t value)
{
    *sp = (uint16_t)(*sp - 2u);
    ws_gen_wr16(ws, ws_gen_addr(ss, *sp), value);
}

static inline uint16_t ws_gen_pop16(Ws *ws, uint16_t *sp, uint16_t ss)
{
    uint16_t value = ws_gen_rd16(ws, ws_gen_addr(ss, *sp));
    *sp = (uint16_t)(*sp + 2u);
    return value;
}

static inline void ws_gen_interrupt(Ws *ws, uint16_t *sp, uint16_t ss, uint16_t *cs,
                                    uint16_t *ip, uint16_t *fl, unsigned vector)
{
    WS_TRACE(WS_TRACE_IRQ, vector, 0);
    ws_gen_push16(ws, sp, ss, (uint16_t)(*fl | WS_FLAGS_FIXED));
    ws_gen_push16(ws, sp, ss, *cs);
    ws_gen_push16(ws, sp, ss, *ip);
    *fl &= (uint16_t)~(WS_IF | WS_TF);
    *ip = ws_gen_rd16(ws, (uint32_t)vector * 4u);
    *cs = ws_gen_rd16(ws, (uint32_t)vector * 4u + 2u);
}

static inline void ws_gen_enter_frame(Ws *ws, uint16_t *sp, uint16_t *bp, uint16_t ss,
                                unsigned size, unsigned level)
{
    uint16_t old_bp = *bp;
    ws_gen_push16(ws, sp, ss, old_bp);
    uint16_t frame = *sp;
    for (unsigned i = 1; i < level; ++i) {
        old_bp = (uint16_t)(old_bp - 2u);
        ws_gen_push16(ws, sp, ss, ws_gen_rd16(ws, ws_gen_addr(ss, old_bp)));
    }
    if (level)
        ws_gen_push16(ws, sp, ss, frame);
    *bp = frame;
    *sp = (uint16_t)(*sp - size);
}

static inline void ws_gen_decimal(uint16_t *fl, uint16_t *ax, bool subtract, bool ascii)
{
    uint16_t flags = *fl;
    unsigned al = *ax & 255u;
    unsigned ah = (*ax >> 8) & 255u;
    bool adjust_low = (al & 15u) > 9u || (flags & WS_AF);
    int direction = subtract ? -1 : 1;
    if (ascii) {
        if (adjust_low) {
            ah = (unsigned)((int)ah + direction);
            al = (unsigned)((int)al + direction * 6);
        }
        *ax = (uint16_t)(((ah & 255u) << 8) | (al & 15u));
        flags &= (uint16_t)~(WS_AF | WS_CF);
        if (adjust_low)
            flags |= WS_AF | WS_CF;
        *fl = flags;
        return;
    }
    bool old_carry = (flags & WS_CF) != 0;
    bool adjust_high = old_carry || al > 0x99u;
    bool low_borrow = subtract && adjust_low && al < 6u;
    unsigned result = al;
    if (adjust_low)
        result += (unsigned)(direction * 6);
    if (adjust_high)
        result += (unsigned)(direction * 0x60);
    unsigned overflow = flags & WS_OF;
    uint16_t new_flags = flags & (uint16_t)~WS_ARITH;
    uint32_t r = result & 255u;
    if (ws_gen_parity_even(r)) new_flags |= WS_PF;
    if (!r) new_flags |= WS_ZF;
    if (r & 0x80u) new_flags |= WS_SF;
    new_flags |= (uint16_t)(overflow | (adjust_low ? WS_AF : 0) |
                            (adjust_high || low_borrow ? WS_CF : 0));
    *fl = new_flags;
    *ax = (uint16_t)((*ax & 0xff00u) | (result & 255u));
}

static inline void ws_gen_div(Ws *ws, uint16_t *ax, uint16_t *dx, uint16_t *sp,
                              uint16_t ss, uint16_t *cs, uint16_t *ip, uint16_t *fl,
                              uint32_t value, bool word, bool is_signed, uint16_t start_ip)
{
    uint32_t dividend = *ax;
    if (word)
        dividend |= (uint32_t)*dx << 16;
    unsigned bits = word ? 16 : 8;
    uint32_t mask = (1u << bits) - 1u;
    bool fault = !value;
    if (!fault && !is_signed) {
        uint32_t quotient = dividend / value;
        fault = quotient > mask;
        if (!fault) {
            uint32_t remainder = dividend % value;
            if (word) {
                *ax = (uint16_t)quotient;
                *dx = (uint16_t)remainder;
            } else {
                *ax = (uint16_t)((quotient & 255u) | ((remainder & 255u) << 8));
            }
        }
    } else if (!fault) {
        int32_t numerator = ws_gen_signed_value(dividend, 2u * bits);
        int32_t denominator = ws_gen_signed_value(value, bits);
        fault = numerator == INT32_MIN && denominator == -1;
        if (!fault) {
            int32_t quotient = numerator / denominator;
            int32_t limit = 1 << (bits - 1);
            fault = quotient < -limit || quotient >= limit;
            if (!fault) {
                int32_t remainder = numerator % denominator;
                if (word) {
                    *ax = (uint16_t)quotient;
                    *dx = (uint16_t)remainder;
                } else {
                    *ax = (uint16_t)(((uint32_t)quotient & 255u) |
                                     (((uint32_t)remainder & 255u) << 8));
                }
            }
        }
    }
    if (fault) {
        *ip = start_ip;
        ws_gen_interrupt(ws, sp, ss, cs, ip, fl, 0);
    }
}

/* the wait loops' skip: full laps of `period` clocks at once (the last lap
 * crosses the event and is spent by the interpreter/next region) */
static inline void ws_gen_wait_skip(int32_t *budget, uint32_t *cyc, uint32_t period)
{
    if (!period || *budget <= (int32_t)period) return;
    uint32_t laps = (uint32_t)(*budget - 1) / period;
    if (!laps) return;
    uint32_t spent = laps * period;
    WS_STAT(ws_stats.waits++);
    *budget -= (int32_t)spent;
    *cyc += spent;
}

/* an idle JMP-to-self: spend whole jumps to the next event, keeping the
 * exact overshoot the interpreter's clocking would leave */
static inline void ws_gen_spin(int32_t *budget, uint32_t *cyc, uint32_t period)
{
    if (*budget <= 0) return;
    uint32_t laps = ((uint32_t)*budget + period - 1u) / period;
    uint32_t spent = laps * period;
    WS_STAT(ws_stats.waits++);
    *budget -= (int32_t)spent;
    *cyc += spent;
}


#ifdef WS_PORT

#if defined(__GNUC__)
#define WS_GEN_PORT_INLINE inline __attribute__((always_inline))
#else
#define WS_GEN_PORT_INLINE inline
#endif

/* Port mode: constant I/O ports become direct accesses to the known
 * registers (display, timers, IRQ, mapper banks, audio/EEPROM/UART/RTC and
 * the color DMA registers through ws_dma_read/ws_dma_write).  Dynamic DX
 * ports keep the generic ws_in/ws_out path.  The compiler folds the
 * constant port in these inline helpers; observers already force the
 * interpreter in ws_native_run. */
static WS_GEN_PORT_INLINE unsigned ws_gen_mapper_port(const Ws *ws, unsigned port)
{
    if (ws->mapper_2003 && port >= 0xcf && port <= 0xd4) {
        if (port == 0xcf)
            return 0xc0;
        if (!(port & 1))
            return 0xc1 + ((port - 0xd0) >> 1);
    }
    return port;
}

static WS_GEN_PORT_INLINE uint8_t ws_gen_port_in8(Ws *ws, unsigned port)
{
#if WS_ENABLE_COLOR
    if (port >= 0x40 && port <= 0x48)
        return ws_dma_read(ws, port);
    if ((port >= 0x4a && port <= 0x52) || (port >= 0x64 && port <= 0x6b))
        return ws_color_audio_read(ws, port);
#endif
    if (port >= 0x80 && port <= 0x9e)
        return ws_audio_read(ws, port - 0x80);
    if (port >= 0xba && port <= 0xbe)
        return ws_eeprom_read(&ws->internal_eeprom, port - 0xba, true);
    if (port >= 0xc4 && port <= 0xc8)
        return ws_eeprom_read(&ws->cart_eeprom, port - 0xc4, false);
    if (port == 2)
        return ws->line_shown;
    if (port == 0x18)
        return 0xff;
    if (port < sizeof(ws->display))
        return ws->display[port];
    if (port >= 0xa4 && port <= 0xab) {
        const uint16_t *values = port < 0xa8 ? ws->timer_reload : ws->timer_count;
        return (uint8_t)(values[(port >> 1) & 1] >> ((port & 1) * 8));
    }
    switch (ws_gen_mapper_port(ws, port)) {
#if WS_ENABLE_COLOR
    case 0x60: return (ws->system_control & 2) ? ws->video_mode : 0xff;
#endif
    case 0xa0: return ws->system_control;
    case 0xa2: return ws->timer_control;
    case 0xa3: return 0;
    case 0xb0: {
        unsigned source = 7;
        while (source && !(ws->irq_pending & (1u << source)))
            --source;
        return (uint8_t)(ws->irq_base | source);
    }
    case 0xb1: return ws_uart_read(ws, false);
    case 0xb3: return ws_uart_read(ws, true);
    case 0xb2: return ws->irq_enable;
    case 0xb4: return ws->irq_pending;
    case 0xb5: {
        unsigned value = ws->key_select;
        for (unsigned row = 0; row < 3; ++row)
            if (value & (0x10u << row))
                value |= (ws->keys >> (8 - row * 4)) & 15;
        return (uint8_t)value;
    }
    case 0xb7: return ws->nmi_enabled ? 0x10 : 0;
    case 0xc0: return ws->mapper_2003 ? ws->rom_linear : (uint8_t)(0xf0 | ws->rom_linear);
    case 0xc1: return (uint8_t)ws->sram_bank;
    case 0xc2: return (uint8_t)ws->rom_bank[0];
    case 0xc3: return (uint8_t)ws->rom_bank[1];
    case 0xca: return ws_rtc_read(ws, true);
    case 0xcb: return ws_rtc_read(ws, false);
    case 0xcc: return ws->mapper_2003 ? ws->gpo_direction : 0xff;
    case 0xcd: return ws->mapper_2003 ? (uint8_t)(ws->gpo_data & ws->gpo_direction) : 0xff;
    case 0xce: return ws->mapper_2003 ? ws->rom_in_sram_window : 0xff;
    case 0xd1: return ws->mapper_2003 ? (uint8_t)(ws->sram_bank >> 8) : 0xff;
    case 0xd3: return ws->mapper_2003 ? (uint8_t)(ws->rom_bank[0] >> 8) : 0xff;
    case 0xd5: return ws->mapper_2003 ? (uint8_t)(ws->rom_bank[1] >> 8) : 0xff;
    default: return 0xff;
    }
}

static WS_GEN_PORT_INLINE void ws_gen_port_out8(Ws *ws, unsigned port, uint8_t value)
{
    WS_TRACE(WS_TRACE_OUT, port, value);
#if WS_ENABLE_COLOR
    if (port >= 0x40 && port <= 0x48) {
        ws_dma_write(ws, port, value);
        return;
    }
    if ((port >= 0x4a && port <= 0x52) || (port >= 0x64 && port <= 0x6b)) {
        ws_color_audio_write(ws, port, value);
        return;
    }
#endif
    if (port >= 0x80 && port <= 0x9e) {
        ws_audio_write(ws, port - 0x80, value);
        return;
    }
    if (port >= 0xba && port <= 0xbe) {
        ws_eeprom_write(&ws->internal_eeprom, port - 0xba, value, true);
        return;
    }
    if (port >= 0xc4 && port <= 0xc8) {
        ws_eeprom_write(&ws->cart_eeprom, port - 0xc4, value, false);
        return;
    }
    if (port < sizeof(ws->display)) {
        if (port == 0x18)
            ws->line_override = true;
        if (port != 2)
            ws->display[port] = value;
        return;
    }
    if (port >= 0xa4 && port <= 0xa7) {
        unsigned timer = (port >> 1) & 1;
        unsigned shift = (port & 1) * 8;
        ws->timer_reload[timer] = (uint16_t)((ws->timer_reload[timer] & ~(255u << shift)) |
                                             ((unsigned)value << shift));
        if (port & 1)
            ws->timer_count[timer] = ws->timer_reload[timer];
        return;
    }
    switch (ws_gen_mapper_port(ws, port)) {
#if WS_ENABLE_COLOR
    case 0x60:
        if (ws->system_control & 2)
            ws->video_mode = value;
        break;
#endif
    case 0xa0:
        ws->system_control = (uint8_t)((ws->system_control & 0x83) | (value & 0x0d));
        break;
    case 0xa2: ws->timer_control = (uint8_t)(value & 15); break;
    case 0xb0: ws->irq_base = (uint8_t)(value & 0xf8); break;
    case 0xb1: ws_uart_write(ws, false, value); break;
    case 0xb2:
        ws->irq_enable = value;
        ws_uart_refresh_irq(ws);
        ws_rtc_refresh_irq(ws);
        break;
    case 0xb3: ws_uart_write(ws, true, value); break;
    case 0xb6:
        ws->irq_pending = (uint8_t)(ws->irq_pending & ~value);
        ws_uart_refresh_irq(ws);
        ws_rtc_refresh_irq(ws);
        break;
    case 0xb5: ws->key_select = (uint8_t)(value & 0x70); break;
    case 0xb7: ws->nmi_enabled = (value & 0x10) != 0; break;
    case 0xc0: ws_map_linear(ws, value); break;
    case 0xc1: ws_map_bank(ws, 1, (ws->sram_bank & 0x300) | value); break;
    case 0xc2: ws_map_bank(ws, 2, (ws->rom_bank[0] & 0x300) | value); break;
    case 0xc3: ws_map_bank(ws, 3, (ws->rom_bank[1] & 0x300) | value); break;
    case 0xca: ws_rtc_write(ws, true, value); break;
    case 0xcb: ws_rtc_write(ws, false, value); break;
    case 0xcc: if (ws->mapper_2003) ws->gpo_direction = (uint8_t)(value & 15); break;
    case 0xcd: if (ws->mapper_2003) ws->gpo_data = (uint8_t)(value & 15); break;
    case 0xce: if (ws->mapper_2003) ws->rom_in_sram_window = (value & 1) != 0; break;
    case 0xd1:
        if (ws->mapper_2003) ws_map_bank(ws, 1, ((value & 3) << 8) | (ws->sram_bank & 255));
        break;
    case 0xd3:
        if (ws->mapper_2003) ws_map_bank(ws, 2, ((value & 3) << 8) | (ws->rom_bank[0] & 255));
        break;
    case 0xd5:
        if (ws->mapper_2003) ws_map_bank(ws, 3, ((value & 3) << 8) | (ws->rom_bank[1] & 255));
        break;
    }
}

static WS_GEN_PORT_INLINE uint32_t ws_gen_port_in_const(Ws *ws, unsigned port, bool word)
{
    uint32_t value = ws_gen_port_in8(ws, port);
    if (word)
        value |= (uint32_t)ws_gen_port_in8(ws, (port + 1u) & 0xffffu) << 8;
    return value;
}

static WS_GEN_PORT_INLINE void ws_gen_port_out_const(Ws *ws, unsigned port, bool word, uint32_t value)
{
    ws_gen_port_out8(ws, port, (uint8_t)value);
    if (word)
        ws_gen_port_out8(ws, (port + 1u) & 0xffffu, (uint8_t)(value >> 8));
}

/* true-port sync: time advances only at waits and device accesses; a
 * recognised wait spends the whole next hardware event at once. */
static inline void ws_gen_port_wait(Ws *ws, WsLineSink sink, void *context)
{
    unsigned limit = 256;
#if WS_ENABLE_BIZHAWK_TIMING
    if (ws->bizhawk_timing && ws->line_clock < 224)
        limit = 224;
#endif
    unsigned until = limit > ws->line_clock ? limit - ws->line_clock : 1;
    if (ws->uart_tx_clocks && ws->uart_tx_clocks < until)
        until = ws->uart_tx_clocks;
    if (ws->rtc.delay && ws->rtc.delay < until)
        until = ws->rtc.delay;
    WS_STAT(ws_stats.waits++);
    ws_video_clock(ws, until ? until : 1, sink, context);
}
#endif

#else
/* no generated code in this build */
#endif

#endif
