/* Cartridge configuration for the hardware-rule tests: no mapper, 8 KiB of
 * RAM wired to $A000-$BFFF (cartridge types $08 and $09). */
#ifndef GBL_CONFIG_H
#define GBL_CONFIG_H
#define GBL_MBC 0
#define GBL_ROM_BANKS 2
#define GBL_ERAM_SIZE 8192
#define GBL_BATTERY 1
#define GBL_TITLE "GBL TEST"
#endif
