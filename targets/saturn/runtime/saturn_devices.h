#ifndef M0_SATURN_DEVICES_H
#define M0_SATURN_DEVICES_H

#include "saturn.h"

void saturn_devices_reset(Saturn *s);
void saturn_devices_tick(Saturn *s, unsigned cycles);
void saturn_mmio_write(Saturn *s, uint32_t address, unsigned width, uint32_t previous, uint32_t value);
unsigned saturn_irq_level(unsigned source);
void saturn_irq_ack(Saturn *s, unsigned source);

#endif
