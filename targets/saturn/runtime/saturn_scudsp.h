#ifndef M0_SATURN_SCUDSP_H
#define M0_SATURN_SCUDSP_H

#include "saturn.h"

// The SCU DSP ($180080-$18008F).  The registers are part of the SCU block, but the
// program runs on its own 14.3 MHz clock: one instruction every two master cycles.
void saturn_scudsp_reset(Saturn *s);
uint32_t saturn_scudsp_deadline(const Saturn *s);   /* cycles to the next DSP step, UINT32_MAX when idle */
void saturn_scudsp_tick(Saturn *s, unsigned cycles);

// Register writes.  `addr` is the physical address; the caller has already stored the
// bytes in the SCU register image, which lets a byte write see the other bytes' values.
void saturn_scudsp_write(Saturn *s, uint32_t addr, unsigned width, uint32_t value);

// Read side effects ($180080 status clears V/END and the DSP interrupt; $18008C pops
// the data RAM).  Returns 1 and fills *out when the address is one of those ports.
int saturn_scudsp_read(Saturn *s, uint32_t addr, unsigned width, uint32_t *out);

#endif
