#ifndef M0_SATURN_DEVICES_H
#define M0_SATURN_DEVICES_H

#include "saturn.h"

#define SATURN_SMPC_CKCHG352 0x0eu
#define SATURN_SMPC_CKCHG320 0x0fu
static inline int saturn_smpc_clock_change(unsigned command)
{
    return command == SATURN_SMPC_CKCHG352 || command == SATURN_SMPC_CKCHG320;
}

void saturn_devices_reset(Saturn *s);
/* Video clock of the current TVMD mode: 1708 cycles per line in 320/352-dot mode, 1820 in 640/704-dot mode. */
unsigned saturn_line_cycles(const Saturn *s);
unsigned saturn_frame_cycles(const Saturn *s);   /* 263 lines NTSC, 313 PAL */
int saturn_is_pal(const Saturn *s);
unsigned saturn_frame_lines(const Saturn *s);
void saturn_devices_tick(Saturn *s, unsigned cycles);
/* On-chip DMAC (sh2.c): move the running channels by `cycles` of bus clock.  Called from the device tick. */
void saturn_dmac_advance(Saturn *s, unsigned cycles);
void saturn_slave_idle(Saturn *s, uint64_t target);
void saturn_mmio_write(Saturn *s, uint32_t address, unsigned width, uint32_t previous, uint32_t value);
void saturn_cd_reset(Saturn *s);
/* Drive timing of movie replays: the TAS reference is BizHawk's Saturnus, whose cdb.cpp defines the seek clock.
 * Off by default: the normal model follows the Sega Saturn stroke specification. */
void saturn_cd_set_reference_seek(Saturn *s, int on);
void saturn_cd_clock_changed(Saturn *s, int old_dot352);
void saturn_cd_boot_hle(Saturn *s);
void saturn_cd_advance(Saturn *s, unsigned cycles);
void saturn_cd_tick(Saturn *s);
void saturn_cd_read(Saturn *s, uint32_t address, unsigned width);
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
void saturn_sound_load_directory(Saturn *s, unsigned bank);
int saturn_snd_tick(Saturn *s, unsigned cycles);
void saturn_smpc_service(Saturn *s);

/* Interrupt journal (all CPUs): append an entry; export 4112 bytes in the DSY log convention (16-byte header with the total, then the ring oldest first). */
void saturn_irqlog_add(Saturn *s, unsigned cpu, unsigned source, unsigned vector, unsigned level, uint32_t pc);
void saturn_irqlog_export(const Saturn *s, unsigned ring, uint8_t *out);   /* ring 0 master SH-2, 1 sound 68000 */

/* SCU DMA journal: one entry per burst started (direct, or every indirect-table entry); same 4112-byte DSY export, 16-byte entries = source, destination, byte count, address-increment register. */
void saturn_dmalog_export(const Saturn *s, uint8_t *out);   /* DSY block "dmalog" */

#endif
