#ifndef SATURN_WINDOW_H
#define SATURN_WINDOW_H

#include "saturn.h"

// Plays the booted console in a window until it is closed: Vulkan when built
// with it and usable, the software renderer otherwise; sound and gamepad.
void saturn_code_flush(void);
// `lid` (NULL: none) is called between two frames each time the player presses F9.
int saturn_window_play(Saturn *s, const char *title, int sound, void (*lid)(Saturn *s));

#endif
