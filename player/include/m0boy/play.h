/* The generic player: any ROM one of the linked machines accepts. */
#ifndef M0BOY_PLAY_H
#define M0BOY_PLAY_H
#ifdef __cplusplus
extern "C" {
#endif
/* ROM [--frames N] [--ppm FILE] [--input FILE]; the process exit status */
int m0boy_play(int argc, char **argv);
/* 1 when the file's extension names a machine the player has */
int m0boy_can_play(const char *rom_path);
#ifdef __cplusplus
}
#endif
#endif
