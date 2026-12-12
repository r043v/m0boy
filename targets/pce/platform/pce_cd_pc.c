/* PC Engine CD player using m0boy's CPU, video, PSG and SDL frontend,
 * with the shared deepeel CD bus and optional System Card firmware. */
#include "platform/pce/pce.h"
#include "pc_frontend.h"
#include "pc_input.h"
#include <errno.h>
#include <unistd.h>

enum { AUDIO_RATE = 44100, MASTER_RATE = 7159090, FRAME_CLOCKS = 119210, BRAM_SIZE = 2048 };

static const char *const pad_names[] = {
    "i", "ii", "select", "run", "up", "right", "down", "left"
};

static uint8_t pad_bits(uint16_t pad) {
    static const uint16_t controls[] = {
        PC_A, PC_B, PC_SELECT, PC_START, PC_UP, PC_RIGHT, PC_DOWN, PC_LEFT
    };
    uint8_t buttons = 0;
    for (unsigned i = 0; i < 8; i++)
        if (pad & controls[i]) buttons |= 1u << i;
    return buttons;
}

static int load_bram(const char *path, uint8_t *bytes) {
    FILE *file = fopen(path, "rb");
    if (!file) {
        if (errno == ENOENT) return dp_pce_cd_bram(bytes, BRAM_SIZE, 0) != 0;
        perror(path);
        return 0;
    }
    int valid = fread(bytes, 1, BRAM_SIZE, file) == BRAM_SIZE &&
                fgetc(file) == EOF && !ferror(file);
    if (fclose(file)) valid = 0;
    if (!valid) fprintf(stderr, "%s: expected a 2048-byte BRAM image\n", path);
    return valid && dp_pce_cd_bram(bytes, BRAM_SIZE, 1);
}

static int save_bram(const char *path, const uint8_t *original) {
    uint8_t bytes[BRAM_SIZE];
    if (!dp_pce_cd_bram(bytes, sizeof bytes, 0)) return 0;
    if (!memcmp(bytes, original, sizeof bytes)) return 1;
    size_t length = strlen(path) + sizeof ".tmp.XXXXXX";
    char *temp = malloc(length);
    if (!temp) return 0;
    snprintf(temp, length, "%s.tmp.XXXXXX", path);
    int fd = mkstemp(temp);
    int ok = 0;
    if (fd >= 0) {
        FILE *file = fdopen(fd, "wb");
        if (file) {
            ok = fwrite(bytes, 1, sizeof bytes, file) == sizeof bytes && !fflush(file) && !fsync(fd);
            if (fclose(file)) ok = 0;
            if (ok) ok = rename(temp, path) == 0;
        } else close(fd);
        if (!ok) unlink(temp);
    }
    if (!ok) fprintf(stderr, "%s: failed to save BRAM\n", path);
    free(temp);
    return ok;
}

int main(int argc, char **argv) {
    unsigned limit = 0;
    const char *image = NULL, *input = NULL, *record_path = NULL, *audio_path = NULL, *bram_path = NULL;
    const char *bios_path = NULL;
    int trace = 0, arcade = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--frames") && i + 1 < argc)
            limit = strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--cd-audio") && i + 1 < argc) audio_path = argv[++i];
        else if (!strcmp(argv[i], "--arcade-card")) arcade = 1;
        else if (!strcmp(argv[i], "--bios") && i + 1 < argc) bios_path = argv[++i];
        else if (!strcmp(argv[i], "--bram") && i + 1 < argc) bram_path = argv[++i];
        else if (!strcmp(argv[i], "--input") && i + 1 < argc) input = argv[++i];
        else if (!strcmp(argv[i], "--record-input") && i + 1 < argc) record_path = argv[++i];
        else if (!strcmp(argv[i], "--cd-hle-trace")) trace = 1;
        else if (argv[i][0] != '-' && !image) image = argv[i];
        else { image = NULL; break; }
    }
    if (!image) {
        fprintf(stderr, "usage: pce_cd_pc DISC.pcecd [--cd-audio FILE] [--bios FILE] [--arcade-card] [--bram FILE] [--frames N] [--input FILE] [--record-input FILE] [--cd-hle-trace]\n");
        return 2;
    }
    SDL_RWops *file = SDL_RWFromFile(image, "rb");
    size_t size = 0;
    void *data = file ? SDL_LoadFile_RW(file, &size, 1) : NULL;
    if (!data) {
        fprintf(stderr, "%s: %s\n", image, SDL_GetError());
        return 2;
    }
    size_t bios_size = 0;
    void *bios = bios_path ? SDL_LoadFile(bios_path, &bios_size) : NULL;
    int ready = bios_path ? dp_pce_cd_init_bios(data, size, bios, bios_size)
                          : dp_pce_is_cd(data, size) && dp_pce_init(data, size);
    SDL_free(bios);
    if (!ready) {
        SDL_free(data);
        fprintf(stderr, "%s: invalid PC Engine CD image or System Card\n", image);
        return 2;
    }
    if (arcade && !dp_pce_cd_arcade_enable()) {
        fprintf(stderr, "cannot allocate Arcade Card RAM\n");
        dp_pce_close();
        SDL_free(data);
        return 2;
    }
    size_t audio_size = 0;
    void *audio_data = audio_path ? SDL_LoadFile(audio_path, &audio_size) : NULL;
    if (audio_path && (!audio_data || !dp_pce_cd_audio_attach(audio_data, audio_size))) {
        fprintf(stderr, "%s: incompatible PC Engine CD audio companion\n", audio_path);
        dp_pce_close();
        SDL_free(audio_data);
        SDL_free(data);
        return 2;
    }
    dp_pce_cd_hle_config(trace, 1);
    dp_pce_watch_enable(1);

    PcFrontend pc = {0};
    pc_input_t script = {0};
    FILE *record = NULL;
    SDL_AudioDeviceID audio = 0;
    int result = 1;
    uint8_t initial_bram[BRAM_SIZE];
    if (bram_path && !load_bram(bram_path, initial_bram)) goto done;
    if (input && !pc_input_load(&script, input, pad_names, 8)) goto done;
    if (record_path && !(record = fopen(record_path, "w"))) {
        perror(record_path);
        goto done;
    }
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_TIMER) != 0) {
        fprintf(stderr, "SDL: %s\n", SDL_GetError());
        goto done;
    }
    if (!pc_frontend_open(&pc, "m0boy PC Engine CD", 256, 232)) goto done;
    pc.nominal_hz = 7159090.0 / (455.0 * 263.0); /* the HuC6270 frame */
    if (SDL_InitSubSystem(SDL_INIT_AUDIO) == 0) {
        SDL_AudioSpec want = {.freq = AUDIO_RATE, .format = AUDIO_S16SYS,
                              .channels = 2, .samples = 512};
        audio = SDL_OpenAudioDevice(NULL, 0, &want, NULL, 0);
        if (audio) SDL_PauseAudioDevice(audio, 0);
    }

    static uint32_t pixels[DP_PCE_MAX_WIDTH * DP_PCE_WATCH_LINES];
    uint64_t start = SDL_GetTicks64();
    uint64_t carry = 0;
    while (!limit || dp_pce_frames() < limit) {
        pc_frontend_poll(&pc, 1);
        if (pc.quit) break;
        unsigned frame = dp_pce_frames();
        uint8_t buttons = pad_bits(pc_frontend_buttons(&pc)) | pc_input_keys(&script, frame);
        dp_pce_input(buttons);
        pc_record_buttons(record, frame, buttons, pad_names, 8);
        int complete = 0;
        while (!complete) {
            if (!dp_pce_step(&complete)) {
                fprintf(stderr, "PCE CD stopped at frame %u, PC $%04X\n", frame, dp_pce_cpu().pc);
                goto done;
            }
        }
        int w, h;
        if (dp_pce_render_visible(pixels, sizeof pixels / sizeof *pixels, &w, &h) &&
            !pc_frontend_present(&pc, pixels, w, h, w)) goto done;
        if (audio) {
            carry += (uint64_t)AUDIO_RATE * FRAME_CLOCKS;
            unsigned samples = carry / MASTER_RATE;
            carry %= MASTER_RATE;
            int16_t pcm[2 * ((uint64_t)AUDIO_RATE * FRAME_CLOCKS / MASTER_RATE + 1)];
            dp_pce_audio_s16(pcm, samples, AUDIO_RATE);
            if (SDL_GetQueuedAudioSize(audio) < 8192)
                SDL_QueueAudio(audio, pcm, samples * 2 * sizeof *pcm);
        }
        uint64_t deadline = start + dp_pce_frames() * (1000ull * FRAME_CLOCKS) / MASTER_RATE;
        uint64_t now = SDL_GetTicks64();
        if (deadline > now) SDL_Delay(deadline - now);
        else if (now - deadline > 100) start += now - deadline;
    }
    result = bram_path && !save_bram(bram_path, initial_bram);
done:
    printf("frames=%u pc=%04x screen=%016llx\n", dp_pce_frames(), dp_pce_cpu().pc,
           (unsigned long long)dp_pce_screen_key());
    if (pc_record_close(record)) result = 1;
    pc_input_free(&script);
    if (audio) SDL_CloseAudioDevice(audio);
    pc_frontend_close(&pc);
    SDL_Quit();
    dp_pce_close();
    SDL_free(audio_data);
    SDL_free(data);
    return result;
}
