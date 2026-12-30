/* Helpers for code emitted by m0recomp --target meta. */
#ifndef GBL_GEN_H
#define GBL_GEN_H

#include "gbl.h"
#include "gbl_config.h"
#include "gbl_options.h"
#if GBL_CGB
extern uint8_t gbl_key1, gbl_cgb;
void gbl_speed_switch(void); /* STOP in translated code */
#endif

#if GBL_VRAM_HOOK
#define GBL_VRAM_WR(off, v) gbl_vram_wr((off), (v))
#else
#define GBL_VRAM_WR(off, v) (gbl_vram[(off)] = (uint8_t)(v))
#endif

/* Region entry: compiled regions call each other directly, so a guest
 * recursing without returning (a crashed game looping through RST $38)
 * would overflow the C stack.  Below gbl_stack_limit the region returns at
 * once with gbr.pc untouched; its callers see an unexpected pc and unwind
 * to a gbl_exec loop higher up, which resumes from gbr.pc. */
#if defined(__arm__)
#define GBL_SP() ({ uintptr_t sp_; __asm__ volatile("mov %0, sp" : "=r"(sp_)); sp_; })
#else
#define GBL_SP() ((uintptr_t)__builtin_frame_address(0))
#endif
#ifndef GBL_STACK_GUARD
#define GBL_STACK_GUARD 1
#endif
#if GBL_STACK_GUARD
#define ENTER() do { if (GBL_SP() < gbl_stack_limit) return; } while (0)
#else
#define ENTER() do { } while (0)
#endif

/* RETI: with GBL_DEBUG_RESTART, the registers are checked against those at
 * the interrupt's entry (gbl_dbg_reti). */
#if GBL_DEBUG_RESTART
#define RETI() do { gbr.pc = gbl_pop(); gbl_dbg_reti(); gbr.ime = 1; gbl_update_evt(); } while (0)
#else
#define RETI() do { gbr.pc = gbl_pop(); gbr.ime = 1; gbl_update_evt(); } while (0)
#endif

#define CY(n) (gbr.cyc += (uint32_t)(n))
#define EVT() ((int32_t)(gbr.cyc - gbr.next_evt) >= 0)
/* Poll devices/interrupts; leave the region if an interrupt did not return
 * to pc (the enclosing gbl_exec loop then continues from gbr.pc). */
#define SYNC(pc) do { if (EVT() && gbl_event(pc)) return; } while (0)

#ifdef GBL_PORT
/* True-port runtime helpers (generated projects with GBL_PORT,
 * m0recomp --gb-port).  Time advances only at waits and observable device
 * accesses; the faithful cycle model above stays the default and oracle. */
#include "gbl_internal.h"

/* A register read whose value depends on time synchronises the devices
 * first; constant register addresses reach the peripheral directly. */
static inline __attribute__((always_inline)) uint8_t gbl_gen_port_rd_const(uint8_t n) {
    switch (n) {
    case 0x00: return gbl_joyp;
    case 0x02: return (uint8_t)(gbl_io[0x02] | 0x7E);
    case 0x0F: gbl_sync(); return (uint8_t)(gbl_io[0x0F] | 0xE0);
    case 0x04: return gbl_io_rd(n);
    case 0x05: case 0x07: return gbl_io_rd(n);
    default:
        if (n >= 0x10 && n < 0x40) return gbl_apu_read(n);
        if (n >= 0x40 && n < 0x4C) return gbl_ppu_read(n);
        if (n == 0x03 || (n >= 0x08 && n < 0x0F)) return 0xFF;
        if (n >= 0x4C && n < 0x80) return gbl_io_rd(n); /* KEY1, VBK, SVBK, HDMA, palettes in CGB; 0xFF on DMG */
        return gbl_io[n];
    }
}

/* Constant hardware register writes: audio, display and the remaining
 * registers go straight to their native helpers/fields (no generic bus). */
static inline __attribute__((always_inline)) void gbl_gen_port_wr_const(uint8_t n, uint8_t v) {
    if (n >= 0x10 && n < 0x40) { gbl_apu_write(n, v); return; }
    if (n >= 0x40 && n < 0x4C) { gbl_ppu_write(n, v); return; }
    switch (n) {
    case 0x00: gbl_io_wr(n, v); return;
    case 0x0F: gbl_sync(); gbl_io[0x0F] = (uint8_t)(v & 0x1F); gbl_update_evt(); return;
    default: gbl_io_wr(n, v); return;
    }
}

/* A recognised wait loop advances to the next hardware event and lets the
 * interpreter's interrupt entry run; nonzero when control left pc. */
static inline int gbl_gen_port_wait(uint16_t pc, unsigned kind) {
    uint32_t until = gbr.next_evt;
    if (kind == 2) {
        /* LY and STAT change between events: a loop waiting for line 145
         * would only ever be woken on 144 and on the next frame. */
        const uint32_t change = gbl_ppu_stable_until();
        if ((int32_t)(change - until) < 0) until = change;
        if ((int32_t)(until - gbr.cyc) <= 0) until = gbr.cyc + 4u;
    }
    if ((int32_t)(until - gbr.cyc) > 0) gbr.cyc = until;
    gbl_sync();
    return gbl_event(pc);
}

/* Delay loops are unobservable computation: finish all remaining laps at
 * once without counting host cycles. */
static inline uint32_t gbl_gen_port_spin_n(uint32_t period, uint32_t max) {
    (void)period;
    return max;
}

/* Region-local register cache (m0recomp --gb-port): a region keeps the CPU
 * state in a local structure G for its whole body and commits it to gbr only
 * around calls, waits and observable device accesses.  The helpers below wrap
 * one such call, so the local cache never goes stale across it. */
#define GBL_PORT_FLUSH() do { gbr = G; } while (0)
#define GBL_PORT_RELOAD() do { G = gbr; } while (0)

#define gbl_rd_port(a_) (__extension__({ GBL_PORT_FLUSH(); \
    const uint8_t v_ = gbl_rd((uint16_t)(a_)); GBL_PORT_RELOAD(); v_; }))
#define gbl_wr_port(a_, v_) do { GBL_PORT_FLUSH(); \
    gbl_wr((uint16_t)(a_), (uint8_t)(v_)); GBL_PORT_RELOAD(); } while (0)
#define gbl_port_vram_wr(o_, v_) do { GBL_PORT_FLUSH(); \
    GBL_VRAM_WR((o_), (v_)); GBL_PORT_RELOAD(); } while (0)
#define gbl_push_port(v_) do { GBL_PORT_FLUSH(); gbl_push((uint16_t)(v_)); GBL_PORT_RELOAD(); } while (0)
#define gbl_pop_port() (__extension__({ GBL_PORT_FLUSH(); \
    const uint16_t v_ = gbl_pop(); GBL_PORT_RELOAD(); v_; }))
#define gbl_getf_port() (__extension__({ GBL_PORT_FLUSH(); \
    const uint8_t v_ = gbl_getf(); GBL_PORT_RELOAD(); v_; }))
#define gbl_setf_port(f_) do { GBL_PORT_FLUSH(); gbl_setf((uint8_t)(f_)); GBL_PORT_RELOAD(); } while (0)
#define gbl_daa_port() do { GBL_PORT_FLUSH(); gbl_daa(); GBL_PORT_RELOAD(); } while (0)
#define gbl_spofs_port(v_) (__extension__({ GBL_PORT_FLUSH(); \
    const uint16_t v2_ = gbl_spofs((uint8_t)(v_)); GBL_PORT_RELOAD(); v2_; }))
#define gbl_io_rd_port(n_) (__extension__({ GBL_PORT_FLUSH(); \
    const uint8_t v_ = gbl_io_rd((uint8_t)(n_)); GBL_PORT_RELOAD(); v_; }))
#define gbl_io_wr_port(n_, v_) do { GBL_PORT_FLUSH(); \
    gbl_io_wr((uint8_t)(n_), (uint8_t)(v_)); GBL_PORT_RELOAD(); } while (0)
#define gbl_apu_read_port(n_) (__extension__({ GBL_PORT_FLUSH(); \
    const uint8_t v_ = gbl_apu_read((uint8_t)(n_)); GBL_PORT_RELOAD(); v_; }))
#define gbl_apu_write_port(n_, v_) do { GBL_PORT_FLUSH(); \
    gbl_apu_write((uint8_t)(n_), (uint8_t)(v_)); GBL_PORT_RELOAD(); } while (0)
#define gbl_ppu_read_port(n_) (__extension__({ GBL_PORT_FLUSH(); \
    const uint8_t v_ = gbl_ppu_read((uint8_t)(n_)); GBL_PORT_RELOAD(); v_; }))
#define gbl_ppu_write_port(n_, v_) do { GBL_PORT_FLUSH(); \
    gbl_ppu_write((uint8_t)(n_), (uint8_t)(v_)); GBL_PORT_RELOAD(); } while (0)
#define gbl_gen_port_rd_const_port(n_) (__extension__({ GBL_PORT_FLUSH(); \
    const uint8_t v_ = gbl_gen_port_rd_const((uint8_t)(n_)); GBL_PORT_RELOAD(); v_; }))
#define gbl_gen_port_wr_const_port(n_, v_) do { GBL_PORT_FLUSH(); \
    gbl_gen_port_wr_const((uint8_t)(n_), (uint8_t)(v_)); GBL_PORT_RELOAD(); } while (0)
#endif

#endif
