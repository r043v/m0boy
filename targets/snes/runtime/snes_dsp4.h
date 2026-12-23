/* DSP-4 (NEC uPD7725) state: the command buffers and the projection/OAM
 * working set.  Mirrors the bsnes HLE state layout. */
#ifndef SNES_DSP4_H
#define SNES_DSP4_H

#include <stdint.h>

typedef struct {
    uint8_t waiting4command, half_command;
    uint16_t command;
    uint32_t in_count, in_index, out_count, out_index;
    uint8_t parameters[512], output[512];
} snes_dsp4_io_t;

typedef struct {
    int8_t logic;
    int16_t lcv, distance, raster, segments;
    int32_t world_x, world_y, world_dx, world_dy;
    int16_t world_ddx, world_ddy;
    int32_t world_xenv;
    int16_t world_yofs;
    int16_t view_x1, view_y1, view_x2, view_y2, view_dx, view_dy;
    int16_t view_xofs1, view_yofs1, view_xofs2, view_yofs2, view_yofsenv;
    int16_t view_turnoff_x, view_turnoff_dx;
    int16_t viewport_cx, viewport_cy, viewport_left, viewport_right, viewport_top, viewport_bottom;
    int16_t sprite_x, sprite_y, sprite_attr;
    uint8_t sprite_size;
    int16_t sprite_clipy, sprite_count;
    int16_t poly_clipLf[2][2], poly_clipRt[2][2], poly_ptr[2][2], poly_raster[2][2];
    int16_t poly_top[2][2], poly_bottom[2][2], poly_cx[2][2];
    int16_t poly_start[2], poly_plane[2];
    int16_t OAM_attr[16], OAM_index, OAM_bits, OAM_RowMax, OAM_Row[32];
} snes_dsp4_vars_t;

typedef struct {
    snes_dsp4_io_t io;
    snes_dsp4_vars_t vars;
    uint8_t byte;
    uint16_t address;
} snes_dsp4_t;

#endif
