#ifndef P8_API_H
#define P8_API_H

#include <stddef.h>

/* Puts the Lua definitions the cartridge names in front of its text.
 * Returns the number of lines added, or -1 when the result does not fit. */
int p8_api_prepend(const char *cart, char *source, size_t size);

#endif
