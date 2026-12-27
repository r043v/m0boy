/* CPU cost per frame of the Vectrex picture as the PC host makes it: phosphor decay, the strokes rasterised
 * and the conversion of the brightness bytes to the window's ARGB.  The strokes are generated (a random walk,
 * `strokes` a frame); the functions are the host's own.  Built at the host's size and, with VX_W x VX_SCALE,
 * three times larger to see what a CPU pays for an enlarged raster.
 *   vectrex_video_bench [frames] [strokes]
 * The last picture's hash must not change when the host's raster code is changed. */
#define main vectrex_host_main
#include "../host/vectrex_host.c"
#undef main
#include "m0_bench.h"

static uint32_t seed = 1;
static unsigned rnd(unsigned n)
{
    seed = seed * 1664525u + 1013904223u;
    return (unsigned)(((uint64_t)(seed >> 8) * n) >> 24);
}

int main(int argc, char **argv)
{
    const unsigned frames = argc > 1 ? (unsigned)strtoul(argv[1], NULL, 10) : 600;
    const unsigned strokes = argc > 2 ? (unsigned)strtoul(argv[2], NULL, 10) : 200;
    static uint32_t rgb[VX_W * VX_H];
    uint64_t decay_ns = 0, draw_ns = 0, show_ns = 0;
    uint32_t check = 2166136261u;
    for (unsigned f = 0; f < frames; ++f) {
        const uint64_t a = m0_bench_thread_ns();
        decay();
        const uint64_t b = m0_bench_thread_ns();
        int x = VX_GRID / 2, y = VX_GRID / 2;
        for (unsigned s = 0; s < strokes; ++s) {
            const int nx = (x + (int)rnd(97) - 48) & (VX_GRID - 1), ny = (y + (int)rnd(97) - 48) & (VX_GRID - 1);
            vx_draw(NULL, x * 256 * VX_SCALE, y * 256 * VX_SCALE, nx * 256 * VX_SCALE, ny * 256 * VX_SCALE,
                    40 + rnd(80), 64);
            x = nx;
            y = ny;
        }
        const uint64_t c = m0_bench_thread_ns();
        show(rgb);
        const uint64_t d = m0_bench_thread_ns();
        decay_ns += b - a;
        draw_ns += c - b;
        show_ns += d - c;
        check = (check ^ rgb[(f * 7919u) % (VX_W * VX_H)]) * 16777619u;
    }
    for (unsigned i = 0; i < VX_W * VX_H; ++i) check = (check ^ rgb[i]) * 16777619u;
    printf("%dx%d, %u strokes: decay %.3f ms, draw %.3f ms, ARGB %.3f ms per frame, check %08x\n", VX_W, VX_H,
           strokes, decay_ns / 1e6 / frames, draw_ns / 1e6 / frames, show_ns / 1e6 / frames, check);
    return 0;
}
