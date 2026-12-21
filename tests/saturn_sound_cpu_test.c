#include "saturn.h"
#include "saturn_devices.h"
#include <string.h>

static Saturn s;

int main(void)
{
    // Reset through the first mirror, fetch instructions through the second.
    const uint8_t vectors[] = {0, 0, 0x40, 0, 0, 8, 1, 0};
    const uint8_t program[] = {
        0x20, 0x39, 0, 7, 0xff, 0xfe,  // MOVE.L $7fffe,D0 crosses the mirror
        0x32, 0x39, 0, 8, 0x01, 0x00,  // MOVE.W $80100,D1
        0x14, 0x39, 0, 0, 0x01, 0x01,  // MOVE.B $101,D2
        0x60, 0xfe
    };
    memcpy(s.state.sound, vectors, sizeof vectors);
    memcpy(s.state.sound + 0x100, program, sizeof program);
    s.state.sound[0x7fffe] = 0xab;
    s.state.sound[0x7ffff] = 0xcd;
    saturn_snd_command(&s, 1);
    saturn_snd_tick(&s, 1000);
    return s.state.snd.d[0] != 0xabcd0000u || (s.state.snd.d[1] & 0xffffu) != 0x2039u ||
           (s.state.snd.d[2] & 0xffu) != 0x39u;
}
