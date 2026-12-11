#ifndef M0BOY_STATE_IO_H
#define M0BOY_STATE_IO_H
/* A machine state is blocks streamed through io, in the same order to save
 * and to load.  Most of it is one structure that also holds what belongs to
 * the process running it (ROM, callbacks, screen): a runtime lists those
 * fields, they are written as zeros and a load leaves them as they are. */
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef void (*M0StateIo)(void *data, uint32_t bytes, void *ctx);
typedef struct { uint32_t at, bytes; } M0HostField;
#define M0_HOST(type, field) {(uint32_t)offsetof(type, field), (uint32_t)sizeof(((type *)0)->field)}
#define M0_STATE_HOST_BYTES 512u /* all the host fields of one structure */

static inline void m0_state_struct(void *s, uint32_t bytes, const M0HostField *host, unsigned fields,
                                   M0StateIo io, void *ctx) {
    uint8_t keep[M0_STATE_HOST_BYTES], *const base = (uint8_t *)s;
    uint32_t used = 0;
    for (unsigned i = 0; i < fields; i++) {
        memcpy(keep + used, base + host[i].at, host[i].bytes);
        memset(base + host[i].at, 0, host[i].bytes);
        used += host[i].bytes;
    }
    io(s, bytes, ctx);
    used = 0;
    for (unsigned i = 0; i < fields; i++) {
        memcpy(base + host[i].at, keep + used, host[i].bytes);
        used += host[i].bytes;
    }
}
#endif
