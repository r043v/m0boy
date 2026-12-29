#include "saturn.h"
#include "saturn_devices.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

static Saturn s;

static int scan(void)
{
    const uint8_t loop[] = {
        0x10, 0x10,                // MOVE.B (A0),D0
        0x67, 0x00, 0x00, 0x04,    // BEQ.W to LEA
        0x72, 0x01,                // MOVEQ #1,D1
        0x41, 0xe8, 0x00, 0x02,    // LEA 2(A0),A0
        0x51, 0xcf, 0xff, 0xf2,    // DBF D7,loop
        0x60, 0xfe
    };
    memset(&s.state.snd, 0, sizeof s.state.snd);
    memcpy(s.state.sound + 0x100, loop, sizeof loop);
    s.state.sound[0x202] = 0x80;
    s.state.snd.pc = 0x100;
    s.state.snd.on = 1;
    s.state.snd.a[0] = 0x200;
    s.state.snd.d[7] = 0xabcd000fu;
    for (unsigned i = 0; i < 20; ++i) {
        if (i == 2) s.state.sound[0x10b] = 4;
        if (i == 4) s.state.sound[0x101] = 0x11; // switch to (A1)
        unsigned char before[sizeof s.state.snd], native[sizeof s.state.snd];
        memcpy(before, &s.state.snd, sizeof before);
        saturn_snd_tick(&s, 160);
        memcpy(native, &s.state.snd, sizeof native);
        // The second mirror always takes the generic interpreter.
        memcpy(&s.state.snd, before, sizeof before);
        s.state.snd.pc += 0x80000;
        saturn_snd_tick(&s, 160);
        s.state.snd.pc -= 0x80000;
        if (memcmp(native, &s.state.snd, sizeof native)) return 1;
    }
    return s.state.snd.d[7] != 0xabcdffffu || s.state.snd.d[1] != 1;
}

static int16_t pcm[32];
static unsigned samples;
static void audio(void *user, int16_t l, int16_t r)
{
    (void)user;
    if (samples < 16) { pcm[2*samples] = l; pcm[2*samples+1] = r; }
    ++samples;
}

static int wake(void)
{
    s.audio = audio;
    s.state.snd.on = 1;
    s.state.snd.sr = 0x2000;
    s.state.snd.pc = 0x100;
    s.state.snd.a[7] = 0x4000;
    s.state.sound[25*4+2] = 2; // level 1 vector
    memcpy(s.state.sound + 0x100, "\x60\xfe", 2);
    memcpy(s.state.sound + 0x200, "\x70\x2a\x60\xfe", 4);
    s.state.scsp[0x41e] = 4; // sample IRQ
    s.state.scsp[0x425] = 0x80;
    s.state.scsp[0x401] = 15;
    s.state.scsp[0x217] = 0xe0;
    s.cdda.count = 2;
    s.cdda.pcm[0][0] = 1234;
    FILE *out = getenv("SATURN_WAKE_TRACE") ? fopen(getenv("SATURN_WAKE_TRACE"), "wb") : NULL;
    if (getenv("SATURN_WAKE_TRACE") && !out) return 1;
    for (unsigned i = 0; i < 80; ++i) {
        saturn_snd_tick(&s, 32);
        if (out) {
            fwrite(&s.state.snd, sizeof s.state.snd, 1, out);
            fwrite(s.state.scsp, sizeof s.state.scsp, 1, out);
            fwrite(s.state.sound + 0x3ffa, 6, 1, out);
            fwrite(&samples, sizeof samples, 1, out);
            fwrite(pcm, sizeof pcm, 1, out);
        }
        if (!samples && s.state.snd.pc != 0x100) return 1;
    }
    if (out && fclose(out)) return 1;
    return !samples || !pcm[0] || s.state.snd.d[0] != 42 || s.state.snd.pc != 0x202 ||
           s.state.snd.a[7] != 0x3ffa || memcmp(s.state.sound + 0x3ffc, "\0\0\1\0", 4);
}

int main(void)
{
    if (wake()) return 1;
    memset(&s, 0, sizeof s);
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
           (s.state.snd.d[2] & 0xffu) != 0x39u || scan();
}
