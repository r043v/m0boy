#include "saturn_hle_internal.h"

int saturn_hle_smpc_boot(Saturn *s, SaturnHle *h)
{
    (void)h;
    s->state.smpc_reset_disabled = 1;
    s->state.smpc_time_set = 1;
    return 1;
}
