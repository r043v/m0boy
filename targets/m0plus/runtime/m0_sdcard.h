#ifndef M0BOY_M0_SDCARD_H
#define M0BOY_M0_SDCARD_H
/* An SD card on a SPI bus, as both M0+ boards see it (META: SERCOM4, Pokitto:
 * SSP0).  Behaviour follows the SPI mode of the SD Physical Layer Simplified
 * Specification (chapter 7): a high capacity card, addressed by 512-byte
 * sector.  Command CRCs are not checked (CRC is off in SPI mode unless
 * CMD59 turns it on); data blocks carry their real CRC16.  Busy and access
 * times are a few bytes, not those of a real card. */
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef int (*M0SdRead)(void *context, uint32_t sector, uint8_t *out512);   /* 0: failed */
typedef int (*M0SdWrite)(void *context, uint32_t sector, const uint8_t *in512);

typedef struct {
    M0SdRead read;
    M0SdWrite write;
    void *context;
    uint32_t sectors;               /* 0: no card, the line reads high */
    uint8_t out[540];               /* bytes the card has still to send */
    uint16_t out_len, out_pos;
    uint8_t cmd[6], cmd_n;
    uint8_t in[514];                /* data block being received, with its CRC */
    uint16_t in_n;
    uint8_t state;                  /* M0_SD_* */
    uint8_t idle, app, multi_read;
    uint32_t lba, erase_from, erase_to;
} M0SdCard;

enum { M0_SD_COMMAND, M0_SD_TOKEN, M0_SD_DATA, M0_SD_MULTI_TOKEN, M0_SD_MULTI_DATA };

/* Puts a card in the slot (power-on state).  write may be NULL: read only. */
void m0_sdcard_insert(M0SdCard *, M0SdRead, M0SdWrite, void *context, uint32_t sectors);
/* One byte exchanged while the card is selected: returns what it drives. */
uint8_t m0_sdcard_xfer(M0SdCard *, uint8_t mosi);
/* CRC16-CCITT of a data block (polynomial 0x1021, initial value 0). */
uint16_t m0_sdcard_crc16(const uint8_t *, unsigned);

#ifdef __cplusplus
}
#endif
#endif
