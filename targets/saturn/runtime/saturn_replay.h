#ifndef M0_SATURN_REPLAY_H
#define M0_SATURN_REPLAY_H

#include "saturn.h"

// Apply the deterministic initial SMPC settings of a Saturnus movie after reset.
int saturn_replay_saturnus_rtc(Saturn *s, const char *initial_time, unsigned language);

#endif
