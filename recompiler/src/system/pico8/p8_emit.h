#ifndef M0_P8_EMIT_H
#define M0_P8_EMIT_H
#include "p8_ir.h"

/* Writes the C of a lowered cartridge on the p8rt runtime: p8_gen.c,
 * p8_cart.c and p8_gen_config.h in folder. */

typedef struct {
    const char *path;     /* cartridge, named in the output */
    const char *title;    /* its Lua text, for the window title */
    const uint8_t *image; /* 0x4300 bytes of cartridge data */
    const char *folder;   /* NULL: only count (--info) */
} P8EmitInput;

/* Zero on success. The emitter moves the PICK instructions of ir. */
int p8_emit(const P8Tree *tree, const P8Scopes *scopes, P8Ir *ir, const P8EmitInput *input);

#endif
