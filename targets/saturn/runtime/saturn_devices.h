#ifndef M0_SATURN_DEVICES_H
#define M0_SATURN_DEVICES_H

#include "saturn.h"
#include <string.h>

#define SATURN_SMPC_CKCHG352 0x0eu
#define SATURN_SMPC_CKCHG320 0x0fu
static inline int saturn_smpc_clock_change(unsigned command)
{
    return command == SATURN_SMPC_CKCHG352 || command == SATURN_SMPC_CKCHG320;
}

void saturn_devices_reset(Saturn *s);
void saturn_system_reset(Saturn *s);   /* SYSRES: entire system reset, battery memories kept (ST-169 2.3) */
/* Video clock of the current TVMD mode: 1708 cycles per line in 320/352-dot mode, 1820 in 640/704-dot mode. */
unsigned saturn_line_cycles(const Saturn *s);
unsigned saturn_frame_cycles(const Saturn *s);   /* 263 lines NTSC, 313 PAL */
int saturn_is_pal(const Saturn *s);
unsigned saturn_frame_lines(const Saturn *s);
// SH7604 free-running timer: FRC ($FFFFFE12) counts at clock/8, /32 or /128 (TCR.CKS; external clock does not count).
// A wrap sets FTCSR.OVF (bit 1), a match with OCRA / OCRB sets OCFA / OCFB (bits 3 / 2) and FTCSR.CCLRA (bit 0) clears
// FRC on an OCRA match.  The compare values live in hidden on-chip bytes $38-$3B (stored inverted so that zero is the
// reset value $FFFF); the input capture is requested by MINIT / SINIT only.
static inline void frt_tick(uint8_t *oc, uint32_t *acc, unsigned cycles)
{
    const unsigned cks = oc[0x16] & 3;
    if (cks == 3) return;
    const unsigned shift = 3 + 2 * cks;
    *acc += cycles;
    const uint32_t n = *acc >> shift;
    if (!n) return;
    *acc &= (1u << shift) - 1;
    const uint32_t old = (uint32_t)(oc[0x12] << 8 | oc[0x13]);
    // With both compares at reset no flag or clear can occur below FFFF.
    uint32_t compares;
    memcpy(&compares, oc + 0x38, sizeof compares);
    uint32_t v = old + n;
    if (!compares && v < 0xffffu) {
        oc[0x12] = (uint8_t)(v >> 8);
        oc[0x13] = (uint8_t)v;
        return;
    }
    const uint32_t ocra = (uint32_t)((oc[0x38] << 8 | oc[0x39]) ^ 0xffffu), ocrb = (uint32_t)((oc[0x3a] << 8 | oc[0x3b]) ^ 0xffffu);
    const uint32_t da = ((ocra - old) & 0xffffu) ? ((ocra - old) & 0xffffu) : 0x10000u;
    const uint32_t db = ((ocrb - old) & 0xffffu) ? ((ocrb - old) & 0xffffu) : 0x10000u;
    if (n >= da) { oc[0x11] |= 8; if (oc[0x11] & 1) v = (n - da) % (ocra + 1u); }
    if (n >= db) oc[0x11] |= 4;
    if (v > 0xffff) { oc[0x11] |= 2; v &= 0xffff; }
    oc[0x12] = (uint8_t)(v >> 8); oc[0x13] = (uint8_t)v;
}

// SH7604 watchdog (interval-timer mode): WTCSR $FFFFFE80 (OVF 7, WT/IT 6, TME 5, CKS 2-0), WTCNT $FFFFFE81.
// WTCNT counts every 2^k cycles (k = 1, 6, 7, 8, 9, 10, 12, 13 for CKS 0-7); an overflow sets OVF and requests the
// interval interrupt.  Watchdog-timer (reset) mode is not modelled: it only sets OVF.
static inline void wdt_tick(uint8_t *oc, uint32_t *acc, uint32_t *irq_pending, unsigned cycles)
{
    uint8_t *csr = &oc[0x80], *cnt = &oc[0x81];
    if (!(*csr & 0x20)) { *acc = 0; return; }
    static const uint8_t shift[8] = { 1, 6, 7, 8, 9, 10, 12, 13 };
    const unsigned k = shift[*csr & 7];
    *acc += cycles;
    const uint32_t n = *acc >> k;
    if (!n) return;
    *acc &= (1u << k) - 1;
    const uint32_t v = *cnt + n;
    *cnt = (uint8_t)v;
    if (v > 0xff) {
        *csr |= 0x80;
        if (!(*csr & 0x40)) *irq_pending |= 1u << SATURN_IRQ_WDT;
    }
}

// The next event of one SH-2's own timers, the free-running timer's compare matches and overflow
// then the watchdog, never beyond `d` cycles away.  src becomes 1 for the timer (deadline_stats).
static inline uint32_t sh_timer_event(const SaturnSh2 *sh, uint32_t d, unsigned *src)
{
    const uint8_t *oc = sh->onchip;
    const unsigned cks = oc[0x16] & 3;
    if (cks != 3) {
        const unsigned shift = 3 + 2 * cks;
        const uint32_t old = (uint32_t)(oc[0x12] << 8 | oc[0x13]);
        // The inverted compare words are normally both zero. Then the next
        // event is FFFF, or the wrap one tick later if already at FFFF.
        uint32_t compares;
        memcpy(&compares, oc + 0x38, sizeof compares);
        uint32_t m = 0x10000u - old;
        if (!compares) {
            if (old != 0xffffu) --m;
        } else {
            const uint32_t a = (oc[0x38] << 8 | oc[0x39]) ^ 0xffffu;
            const uint32_t b = (oc[0x3a] << 8 | oc[0x3b]) ^ 0xffffu;
            // Modular distances in [1,65536], including a match at old.
            const uint32_t da = ((a - old - 1u) & 0xffffu) + 1u;
            const uint32_t db = ((b - old - 1u) & 0xffffu) + 1u;
            if (da < m) m = da;
            if (db < m) m = db;
        }
        const uint64_t c = ((uint64_t)m << shift) - sh->frt_acc;
        if (c < d) { d = (uint32_t)(c ? c : 1); *src = 1; }
    }
    if (oc[0x80] & 0x20) {
        static const uint8_t shift[8] = { 1, 6, 7, 8, 9, 10, 12, 13 };
        const unsigned k = shift[oc[0x80] & 7];
        const uint64_t c = ((uint64_t)(0x100u - oc[0x81]) << k) - sh->wdt_acc;
        if (c < d) d = (uint32_t)(c ? c : 1);
    }
    return d;
}

// The same without selecting the slave (it runs nothing, so its context is only read): the common case of
// every master step, true when the slave is parked or stopped and less than 64K cycles behind.  0: use the
// selection path.
static inline int saturn_slave_wait_step(Saturn *s, uint64_t target)
{
    if (s->state.in_slave || s->state.master_ici ||
        !(s->state.slave_wait || s->state.sh2[1].cpu.stop != SATURN_RUNNING))
        return 0;
    const uint64_t gap = target - s->state.slave_cycles;
    if (gap >= 0x10000u) return 0;
    SaturnSh2 *p = &s->state.sh2[1];
    frt_tick(p->onchip, &p->frt_acc, (unsigned)gap);
    wdt_tick(p->onchip, &p->wdt_acc, &p->irq_pending, (unsigned)gap);
    s->state.slave_cycles = target;
    return 1;
}

void saturn_devices_tick(Saturn *s, unsigned cycles);
/* On-chip DMAC (sh2.c): move the running channels by `cycles` of bus clock.  Called from the device tick. */
void saturn_dmac_advance(Saturn *s, unsigned cycles);
void saturn_slave_idle(Saturn *s, uint64_t target);
void saturn_mmio_write(Saturn *s, uint32_t address, unsigned width, uint32_t previous, uint32_t value);
void saturn_cd_reset(Saturn *s);
void saturn_cd_open_lid(Saturn *s);    /* the player opens the lid: status OPEN, DCHG (ST-162 4.1) */
void saturn_cd_close_lid(Saturn *s);   /* closes it: the drive reads the disc now in (saturn_change_disc) */
int saturn_cd_lid_open(const Saturn *s);
/* Drive timing of movie replays: the TAS reference is BizHawk's Saturnus, whose cdb.cpp defines the seek clock.
 * Off by default: the normal model follows the Sega Saturn stroke specification. */
void saturn_cd_set_reference_seek(Saturn *s, int on);
void saturn_cd_clock_changed(Saturn *s, int old_dot352);
void saturn_smpc_set_clock(Saturn *s, int dot352);
void saturn_cd_boot_hle(Saturn *s);
void saturn_cd_advance(Saturn *s, unsigned cycles);
void saturn_cd_tick(Saturn *s);
void saturn_cd_read(Saturn *s, uint32_t address, unsigned width);
void saturn_beam_sync(Saturn *s);   /* port build: HCNT, VCNT and TVSTAT from video_phase */
unsigned saturn_cd_deadline(const Saturn *s);   /* cycles until the CD block's next time-driven event */
unsigned saturn_snd_deadline(const Saturn *s);  /* same for the sound CPU / SCSP */
void saturn_cd_export_log(const Saturn *s, uint8_t out[4112]);   /* DSY block "cdlog" */
void saturn_cd_write(Saturn *s, uint32_t address, unsigned width, uint32_t value);
int saturn_cd_is_data_port(uint32_t address);
// Next byte of the CD data transfer; *disc_offset is its user-data offset on the disc, or UINT32_MAX when it does not come from the disc.
uint8_t saturn_cd_data_byte(Saturn *s, uint32_t *disc_offset);
uint32_t saturn_cd_signature(const SaturnCd *cd);
void saturn_raise_ext0(Saturn *s);   // the CD block interrupt line went active
unsigned saturn_irq_level(const Saturn *s, unsigned source);
unsigned saturn_irq_vector(const Saturn *s, unsigned source);
void saturn_wdt_write(Saturn *s, uint32_t value);
void saturn_irq_ack(Saturn *s, unsigned source);
/* SCU DSP interrupt line (SCU source 5): ENDI raises it, a status read clears it. */
void saturn_scu_dsp_irq(Saturn *s);
void saturn_scu_dsp_clear_irq(Saturn *s);

/* Sound CPU (saturn_m68k.c): SNDON/SNDOFF; the tick returns 1 when the SCSP raises its SCU interrupt (source 6). */
void saturn_snd_command(Saturn *s, int on);
void saturn_scsp_key_execute(Saturn *s, unsigned reg);   // KYONEX written to the slot register at scsp[reg]
void saturn_scsp_dma(Saturn *s);   // runs the SCSP internal DMA if DEXE ($100416 bit 12) is set
void saturn_sound_load_directory(Saturn *s, unsigned bank);
int saturn_snd_tick(Saturn *s, unsigned cycles);
void saturn_smpc_service(Saturn *s);

/* Interrupt journal (all CPUs): append an entry; export 4112 bytes in the DSY log convention (16-byte header with the total, then the ring oldest first). */
void saturn_irqlog_add(Saturn *s, unsigned cpu, unsigned source, unsigned vector, unsigned level, uint32_t pc);
void saturn_irqlog_export(const Saturn *s, unsigned ring, uint8_t *out);   /* ring 0 master SH-2, 1 sound 68000 */

/* SCU DMA journal: one entry per burst started (direct, or every indirect-table entry); same 4112-byte DSY export, 16-byte entries = source, destination, byte count, address-increment register. */
void saturn_dmalog_export(const Saturn *s, uint8_t *out);   /* DSY block "dmalog" */

#endif
