/* Short memory polls handled before dispatch, including untranslated RAM.
 * Use local byte variables only: these predicates preserve the dispatcher's
 * hot path and may evaluate their argument more than once. */
#pragma once
#include <stdint.h>

#define HUC_POLL_BIT(op) (((op) & 0x0Fu) == 0x0Fu) /* BBR/BBS */
#define HUC_POLL_ZP(op) ((op) == 0xA5u || (op) == 0xB5u || (op) == 0xC5u)
#define HUC_POLL_ABS(op) ((op) == 0xADu || (op) == 0xCDu)
#define HUC_POLL_BRANCH(op) ((op) == 0xF0u || (op) == 0xD0u)
#define HUC_POLL_BACK(length, delta) ((delta) == (uint8_t)(0u - (length)))

static inline unsigned huc_poll_length(uint8_t op) {
    return HUC_POLL_BIT(op) ? 3 : HUC_POLL_ZP(op) ? 4 : HUC_POLL_ABS(op) ? 5 : 0;
}
