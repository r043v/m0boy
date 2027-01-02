/* Console output of DOS programs: the BIOS teletype on the 80x25 colour text screen, shared by the m0boy hosts
 * and deepeel. The cursor lives where the BIOS keeps it (0040:0050), so a program reads it back. */
#ifndef DOS_CONSOLE_H
#define DOS_CONSOLE_H

#include <stdint.h>

enum {
    DOS_TEXT_BASE = 0xb8000, DOS_TEXT_COLUMNS = 80, DOS_TEXT_ROWS = 25,
    DOS_TEXT_ROW_BYTES = DOS_TEXT_COLUMNS * 2, DOS_CURSOR = 0x450
};

typedef struct {
    uint8_t (*read)(void *context, uint32_t address);
    void (*write)(void *context, uint32_t address, uint8_t value);
    void *context;
} DosConsole;

/* What setting mode 3 does to the screen: blank cells, cursor home. */
static inline void dos_console_clear(const DosConsole *c) {
    for (uint32_t i = 0; i < DOS_TEXT_ROW_BYTES * DOS_TEXT_ROWS; i += 2) {
        c->write(c->context, DOS_TEXT_BASE + i, ' ');
        c->write(c->context, DOS_TEXT_BASE + i + 1, 7);
    }
    c->write(c->context, DOS_CURSOR, 0);
    c->write(c->context, DOS_CURSOR + 1, 0);
}

static inline void dos_console_put(const DosConsole *c, uint8_t value) {
    unsigned column = c->read(c->context, DOS_CURSOR), row = c->read(c->context, DOS_CURSOR + 1);
    if (column >= DOS_TEXT_COLUMNS) column = 0;
    if (row >= DOS_TEXT_ROWS) row = DOS_TEXT_ROWS - 1;
    if (value == '\r') column = 0;
    else if (value == '\n') ++row;
    else if (value == '\b') { if (column) --column; }
    else if (value != 7) {
        const unsigned count = value == '\t' ? 8 - (column & 7) : 1;
        for (unsigned i = 0; i < count; ++i, ++column)
            c->write(c->context, DOS_TEXT_BASE + row * DOS_TEXT_ROW_BYTES + column * 2, value == '\t' ? ' ' : value);
        if (column >= DOS_TEXT_COLUMNS) { column = 0; ++row; }
    }
    if (row >= DOS_TEXT_ROWS) { /* scroll one line */
        const uint32_t last = DOS_TEXT_ROW_BYTES * (DOS_TEXT_ROWS - 1);
        for (uint32_t i = 0; i < last; ++i)
            c->write(c->context, DOS_TEXT_BASE + i, c->read(c->context, DOS_TEXT_BASE + i + DOS_TEXT_ROW_BYTES));
        for (uint32_t i = last; i < last + DOS_TEXT_ROW_BYTES; i += 2) {
            c->write(c->context, DOS_TEXT_BASE + i, ' ');
            c->write(c->context, DOS_TEXT_BASE + i + 1, 7);
        }
        row = DOS_TEXT_ROWS - 1;
    }
    c->write(c->context, DOS_CURSOR, (uint8_t)column);
    c->write(c->context, DOS_CURSOR + 1, (uint8_t)row);
}

/* INT 21h AH=02h, 09h, and 40h to the standard output or error. `data` is the linear address of DS:(E)DX.
 * Returns 0 for any other call; otherwise `*ax` holds the result and CF must be cleared for 40h. */
static inline int dos_console_call(const DosConsole *c, int text_mode, uint8_t function, uint16_t bx, uint32_t cx,
                                   uint32_t data, uint8_t dl, uint32_t *ax) {
    if (function == 0x02) {
        if (text_mode) dos_console_put(c, dl);
        *ax = (*ax & ~0xffu) | (dl == '\t' ? ' ' : dl);
    } else if (function == 0x09) {
        for (uint32_t i = 0; i < 0x10000; ++i) {
            const uint8_t value = c->read(c->context, data + i);
            if (value == '$') break;
            if (text_mode) dos_console_put(c, value);
        }
        *ax = (*ax & ~0xffu) | '$';
    } else if (function == 0x40 && (bx == 1 || bx == 2)) {
        for (uint32_t i = 0; i < cx && i < 0x100000; ++i)
            if (text_mode) dos_console_put(c, c->read(c->context, data + i));
        *ax = cx;
    } else return 0;
    return 1;
}

#endif
