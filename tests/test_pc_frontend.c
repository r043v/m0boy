#include "pc_frontend.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "%s failed at line %d\n", #expr, __LINE__); return 1; } } while (0)

static uint8_t ram[64];
static void ram_state(PcBlockIo io, void *ctx, int load) {
    (void)load;
    io(ram, sizeof ram, ctx);
}

int main(void) {
    SDL_setenv("SDL_VIDEODRIVER", "dummy", 1);
    CHECK(SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS) == 0);
    PcFrontend pc = {0};
    CHECK(pc_frontend_open(&pc, "test", 2, 2));
    const uint32_t pixels[4] = {0xffffffffu, 0xff000000u, 0xff00ff00u, 0xffff0000u};
    CHECK(pc.filter == 0); /* no filter on startup */
    CHECK(pc.headless && pc_frontend_present(&pc, pixels, 2, 2, 2) && !pc.texture);
    pc.headless = 0; /* compose all the same: that is what is tested */
    CHECK(pc_frontend_present(&pc, pixels, 2, 2, 2));
    CHECK(pc.texture_width == 2 && pc.texture_height == 2);
    SDL_Event event = {0};
    event.type = SDL_KEYUP;
    event.key.keysym.sym = SDLK_F8;
    CHECK(SDL_PushEvent(&event) == 1);
    pc_frontend_poll(&pc, 1);
    CHECK(pc.filter == 1);
    CHECK(pc_frontend_present(&pc, pixels, 2, 2, 2));
    CHECK(pc.texture_width == 6 && pc.texture_height == 6);
    void *texels;
    int pitch;
    CHECK(SDL_LockTexture(pc.texture, NULL, &texels, &pitch) == 0);
    const uint32_t *top = texels;
    const uint32_t *middle = (const uint32_t *)((const uint8_t *)texels + pitch);
    CHECK(top[0] != 0xffffffffu && middle[1] == 0xffffffffu);
    SDL_UnlockTexture(pc.texture);
    /* a 16-bit picture is filtered like the 32-bit one it widens to */
    const uint16_t narrow[4] = {0xffff, 0x0000, 0x07e0, 0xf800};
    uint32_t wide[4];
    pc_widen(wide, narrow, PC_PIX_RGB565, 2, 2, 2);
    CHECK(wide[0] == 0xfff8fcf8u && wide[1] == 0xff000000u && wide[3] == 0xfff80000u);
    pc_widen(wide, narrow, PC_PIX_XRGB1555, 2, 2, 2);
    CHECK(wide[0] == 0xfff8f8f8u && wide[2] == 0xff08f800u);
    CHECK(pc_frontend_present_as(&pc, narrow, PC_PIX_RGB565, 2, 2, 2));
    CHECK(pc.texture_width == 6 && pc.texture_format == PC_PIX_ARGB8888);
    pc.filter = 0;
    CHECK(pc_frontend_present_as(&pc, narrow, PC_PIX_RGB565, 2, 2, 2));
    CHECK(pc.texture_width == 2 && pc.texture_format == PC_PIX_RGB565);
    /* the MSX matrix: letters as typed (AZERTY A sits on the QWERTY Q), the rest by place */
    unsigned row, bit;
    CHECK(pc_msx_key(SDL_SCANCODE_Q, SDLK_a, &row, &bit) && row == 2 && bit == 6);
    CHECK(pc_msx_key(SDL_SCANCODE_C, SDLK_c, &row, &bit) && row == 3 && bit == 0);
    CHECK(pc_msx_key(SDL_SCANCODE_Z, SDLK_z, &row, &bit) && row == 5 && bit == 7);
    CHECK(pc_msx_key(SDL_SCANCODE_SPACE, SDLK_SPACE, &row, &bit) && row == 8 && bit == 0);
    CHECK(pc_msx_key(SDL_SCANCODE_END, SDLK_END, &row, &bit) && row == 7 && bit == 2);
    CHECK(!pc_msx_key(SDL_SCANCODE_ESCAPE, SDLK_ESCAPE, &row, &bit)); /* stays the front end's */
    CHECK(!pc_msx_key(SDL_SCANCODE_F5, SDLK_F5, &row, &bit));
    /* a state file belongs to one machine */
    memset(ram, 7, sizeof ram);
    CHECK(pc_state_save("test_pc_frontend.state", "a", ram_state));
    memset(ram, 0, sizeof ram);
    CHECK(!pc_state_load("test_pc_frontend.state", "b", ram_state) && ram[63] == 0);
    CHECK(pc_state_load("test_pc_frontend.state", "a", ram_state) && ram[63] == 7);
    remove("test_pc_frontend.state");
    /* F5 in a window with no save state: the next pictures; M0BOY_REPLAY plays back what M0BOY_RECORD kept */
    SDL_setenv("M0BOY_SNAPSHOT", ".", 1);
    pc.takes_commands = 0;
    event.type = SDL_KEYUP;
    event.key.keysym.sym = SDLK_F5;
    CHECK(SDL_PushEvent(&event) == 1);
    pc_frontend_poll(&pc, 1);
    CHECK(pc_frontend_present(&pc, pixels, 2, 2, 2));
    char path[64];
    snprintf(path, sizeof path, "%s-%llu.ppm", pc.snapshot_prefix, (unsigned long long)pc.frames);
    CHECK(pc.snapshot_left == PC_SNAPSHOT_FRAMES - 1 && !remove(path));
    pc.snapshot_left = 0;
    static const PcButton layout[] = { { SDL_SCANCODE_Z, SDL_CONTROLLER_BUTTON_A, 1u << 4 } };
    CHECK(pc_frontend_layout(&pc, layout, 1) == 0);
    SDL_setenv("M0BOY_RECORD", "test_pc_frontend.pads", 1);
    PcTape tape;
    uint16_t held = 0x0123;
    CHECK(pc_tape_open(&tape, NULL, NULL) && !pc_tape_replay(&tape, &held, sizeof held));
    pc_tape_record(&tape, &held, sizeof held);
    pc_tape_close(&tape);
    SDL_setenv("M0BOY_REPLAY", "test_pc_frontend.pads", 1);
    CHECK(pc_tape_open(&tape, NULL, NULL) && !tape.record);
    held = 0;
    CHECK(pc_tape_replay(&tape, &held, sizeof held) && held == 0x0123 && !pc_tape_replay(&tape, &held, sizeof held));
    pc_tape_close(&tape);
    remove("test_pc_frontend.pads");
    pc_frontend_close(&pc);
    SDL_Quit();
    return 0;
}
