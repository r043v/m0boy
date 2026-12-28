/* SPI-mode SD card (SD Physical Layer Simplified Specification, chapter 7;
 * the CSD layout is section 5.3.3).  See m0_sdcard.h. */
#include "m0_sdcard.h"
#include <string.h>

enum { R1_IDLE = 0x01, R1_ILLEGAL = 0x04, R1_PARAMETER = 0x40 };
enum { TOKEN_DATA = 0xfe, TOKEN_MULTI_WRITE = 0xfc, TOKEN_STOP = 0xfd };
enum { DATA_ACCEPTED = 0x05, DATA_WRITE_ERROR = 0x0d, ERROR_OUT_OF_RANGE = 0x08 };

uint16_t m0_sdcard_crc16(const uint8_t *p, unsigned n) {
    unsigned crc = 0;
    while (n--) {
        crc ^= (unsigned)*p++ << 8;
        for (int i = 0; i < 8; ++i) crc = crc & 0x8000u ? (crc << 1) ^ 0x1021u : crc << 1;
        crc &= 0xffffu;
    }
    return (uint16_t)crc;
}

void m0_sdcard_insert(M0SdCard *c, M0SdRead read, M0SdWrite write, void *context, uint32_t sectors) {
    memset(c, 0, sizeof *c);
    c->read = read;
    c->write = write;
    c->context = context;
    c->sectors = read ? sectors : 0;
    c->idle = 1;
}

static void drop(M0SdCard *c) { c->out_len = c->out_pos = 0; }
static void push(M0SdCard *c, uint8_t v) {
    if (c->out_len < sizeof c->out) c->out[c->out_len++] = v;
}
/* a response: one byte of N_CR, then R1 */
static void r1(M0SdCard *c, uint8_t flags) {
    push(c, 0xff);
    push(c, (uint8_t)(flags | (c->idle ? R1_IDLE : 0)));
}
static void block(M0SdCard *c, const uint8_t *data, unsigned n) {
    const uint16_t crc = m0_sdcard_crc16(data, n);
    push(c, 0xff);
    push(c, TOKEN_DATA);
    for (unsigned i = 0; i < n; ++i) push(c, data[i]);
    push(c, (uint8_t)(crc >> 8));
    push(c, (uint8_t)crc);
}
static int sector_block(M0SdCard *c, uint32_t lba) {
    uint8_t data[512];
    if (lba >= c->sectors || !c->read(c->context, lba, data)) {
        push(c, 0xff);
        push(c, ERROR_OUT_OF_RANGE);
        return 0;
    }
    block(c, data, 512);
    return 1;
}

static void command(M0SdCard *c) {
    const unsigned index = c->cmd[0] & 63u;
    const uint32_t arg = (uint32_t)c->cmd[1] << 24 | (uint32_t)c->cmd[2] << 16 |
                         (uint32_t)c->cmd[3] << 8 | c->cmd[4];
    const int app = c->app;
    c->app = 0;
    c->state = M0_SD_COMMAND;
    drop(c);
    if (c->multi_read) { c->multi_read = 0; push(c, 0xff); } /* the stuff byte of CMD12 */
    if (app && index == 41) { c->idle = 0; r1(c, 0); return; }            /* SD_SEND_OP_COND */
    if (app && index == 23) { r1(c, 0); return; }                          /* pre-erase count */
    switch (index) {
    case 0: c->idle = 1; r1(c, 0); break;                  /* GO_IDLE_STATE: back to idle */
    case 1: c->idle = 0; r1(c, 0); break;
    case 8: r1(c, 0); push(c, 0); push(c, 0); push(c, (uint8_t)((arg >> 8) & 15u)); push(c, (uint8_t)arg); break;
    case 9: {                                              /* CSD version 2.0 */
        uint8_t csd[16] = {0x40, 0x0e, 0x00, 0x32, 0x5b, 0x59, 0, 0, 0, 0, 0x7f, 0x80, 0x0a, 0x40, 0, 0x01};
        const uint32_t size = c->sectors >= 1024u ? c->sectors / 1024u - 1u : 0u;
        csd[7] = (uint8_t)((size >> 16) & 63u);
        csd[8] = (uint8_t)(size >> 8);
        csd[9] = (uint8_t)size;
        r1(c, 0); block(c, csd, 16); break;
    }
    case 10: { static const uint8_t cid[16] = {0, 0, 0, 'M', '0', 'C', 'R', 'D', 0x10};
        r1(c, 0); block(c, cid, 16); break; }
    case 12: r1(c, 0); push(c, 0); break;                  /* STOP_TRANSMISSION, then busy */
    case 13: r1(c, 0); push(c, 0); break;                  /* SEND_STATUS: R2 */
    case 16: r1(c, arg == 512 ? 0 : R1_PARAMETER); break;
    case 17: if (arg >= c->sectors) r1(c, R1_PARAMETER); else { r1(c, 0); sector_block(c, arg); } break;
    case 18: if (arg >= c->sectors) r1(c, R1_PARAMETER);
             else { r1(c, 0); c->lba = arg; c->multi_read = 1; } break;
    case 24: case 25:
        if (arg >= c->sectors) r1(c, R1_PARAMETER);
        else { r1(c, 0); c->lba = arg; c->state = index == 24 ? M0_SD_TOKEN : M0_SD_MULTI_TOKEN; }
        break;
    case 32: c->erase_from = arg; r1(c, 0); break;
    case 33: c->erase_to = arg; r1(c, 0); break;
    case 38: {
        uint8_t blank[512];
        memset(blank, 0xff, sizeof blank);
        for (uint32_t lba = c->erase_from; c->write && lba <= c->erase_to && lba < c->sectors; ++lba)
            c->write(c->context, lba, blank);
        r1(c, 0); push(c, 0); break;
    }
    case 55: c->app = 1; r1(c, 0); break;
    case 58: r1(c, 0); push(c, c->idle ? 0x40 : 0xc0); push(c, 0xff); push(c, 0x80); push(c, 0); break; /* OCR, CCS */
    case 59: r1(c, 0); break;
    default: r1(c, R1_ILLEGAL); break;
    }
}

uint8_t m0_sdcard_xfer(M0SdCard *c, uint8_t mosi) {
    if (!c->sectors) return 0xff;
    if (c->out_pos == c->out_len && c->multi_read) {
        drop(c);
        if (sector_block(c, c->lba)) ++c->lba;
        else c->multi_read = 0;
    }
    uint8_t miso = 0xff;
    if (c->out_pos < c->out_len) miso = c->out[c->out_pos++];
    switch (c->state) {
    case M0_SD_TOKEN:
    case M0_SD_MULTI_TOKEN:
        if (mosi == (c->state == M0_SD_TOKEN ? TOKEN_DATA : TOKEN_MULTI_WRITE)) {
            c->state = c->state == M0_SD_TOKEN ? M0_SD_DATA : M0_SD_MULTI_DATA;
            c->in_n = 0;
            return miso;
        }
        if (c->state == M0_SD_MULTI_TOKEN && mosi == TOKEN_STOP) {
            c->state = M0_SD_COMMAND;
            drop(c);
            push(c, 0xff); push(c, 0);                     /* busy */
            return miso;
        }
        break;                                             /* a command may come instead */
    case M0_SD_DATA:
    case M0_SD_MULTI_DATA:
        c->in[c->in_n++] = mosi;
        if (c->in_n == sizeof c->in) {
            const int ok = c->write && c->lba < c->sectors && c->write(c->context, c->lba, c->in);
            drop(c);
            push(c, ok ? DATA_ACCEPTED : DATA_WRITE_ERROR);
            push(c, 0); push(c, 0);                        /* busy */
            if (c->state == M0_SD_DATA) c->state = M0_SD_COMMAND;
            else { c->state = M0_SD_MULTI_TOKEN; ++c->lba; }
        }
        return miso;
    default:
        break;
    }
    if (c->cmd_n == 0 && (mosi & 0xc0u) != 0x40u) return miso;
    c->cmd[c->cmd_n++] = mosi;
    if (c->cmd_n == sizeof c->cmd) { c->cmd_n = 0; command(c); }
    return miso;
}
