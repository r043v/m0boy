/* Cx4 (Hitachi HG51BS169) HLE: the math, sprite, scale/rotate and
 * wireframe commands used by Mega Man X2/X3.  The command semantics follow
 * the published Cx4 documentation and the bsnes HLE core, rewritten over
 * machine.cx4 so snapshots carry the full RAM/register image. */
#include "snes.h"
#include <math.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

typedef int8_t int8; typedef uint8_t uint8; typedef uint16_t uint16; typedef uint32_t uint32;
typedef int16_t int16; typedef int32_t int32; typedef int64_t int64;
typedef uint8_t bool8;
#define sar(b, n) ((int32_t)(b) >> (n))
#ifndef PI
#define PI 3.1415926535897932384626433832795
#endif

static snes_cx4_t *const cx4 = &machine.cx4;
static const uint32_t cx4_sin_table[];
static void cx4_immediate_reg(uint32 start);
static void cx4_C4DrawLine(int32 X1, int32 Y1, int16 Z1, int32 X2, int32 Y2, int16 Z2, uint8 Color);
static void cx4_C4DrawWireFrame(void);

static uint8 cx4_read8(uint32 a) { return cx4->ram[a & 0x1fff]; }
static void cx4_write8(uint32 a, uint8 v) { cx4->ram[a & 0x1fff] = v; }
static uint16 cx4_readw(uint32 a) { return (uint16)(cx4_read8(a) | cx4_read8(a + 1) << 8); }
static uint32 cx4_readl(uint32 a) { return (uint32)cx4_read8(a) | (uint32)cx4_read8(a + 1) << 8 | (uint32)cx4_read8(a + 2) << 16; }
static void cx4_writew(uint32 a, uint16 v) { cx4_write8(a, v >> 8); cx4_write8(a + 1, (uint8)v); }
static void cx4_writel(uint32 a, uint32 v) { cx4_write8(a, v >> 0); cx4_write8(a + 1, v >> 8); cx4_write8(a + 2, v >> 16); }
static uint8 cx4_bus_read(uint32 a) { return snes_bus_read(a & 0xffffffu); }

static uint32 cx4_ldr(uint8 r) { const uint32 a = 0x1f80 + r * 3; return (uint32)cx4_read8(a) | (uint32)cx4_read8(a + 1) << 8 | (uint32)cx4_read8(a + 2) << 16; }
static void cx4_str(uint8 r, uint32 d) { const uint32 a = 0x1f80 + r * 3; cx4_write8(a, d); cx4_write8(a + 1, d >> 8); cx4_write8(a + 2, d >> 16); }
static void cx4_mul_to(uint32 x, uint32 y, uint32 *rl, uint32 *rh) {
    int64 rx = x & 0xffffff, ry = y & 0xffffff;
    if (rx & 0x800000) rx |= ~0x7fffffLL;
    if (ry & 0x800000) ry |= ~0x7fffffLL;
    rx *= ry;
    *rl = (uint32)rx & 0xffffff; *rh = ((uint64_t)rx >> 24) & 0xffffff;
}
#define cx4_mul_vals(x, y, l, r) cx4_mul_to((x), (y), &(l), &(r))
static uint32 cx4_sin(uint32 rx) {
    uint32 r0 = rx & 0x1ff;
    if (r0 & 0x100) r0 ^= 0x1ff;
    if (r0 & 0x080) r0 ^= 0x0ff;
    return cx4_sin_table[(rx & 0x100) ? r0 + 0x80 : r0];
}
static uint32 cx4_cos(uint32 rx) { return cx4_sin(rx + 0x080); }

static const uint8_t cx4_immediate_data[] = {
  0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0x00, 0xff, 0x00, 0x00, 0x00, 0xff,
  0xff, 0xff, 0x00, 0x00, 0xff, 0xff, 0x00, 0x00, 0x80, 0xff, 0xff, 0x7f,
  0x00, 0x80, 0x00, 0xff, 0x7f, 0x00, 0xff, 0x7f, 0xff, 0x7f, 0xff, 0xff,
  0x00, 0x00, 0x01, 0xff, 0xff, 0xfe, 0x00, 0x01, 0x00, 0xff, 0xfe, 0x00
};
static const uint16_t cx4_wave_data[] = {
  0x0000, 0x0002, 0x0004, 0x0006, 0x0008, 0x000a, 0x000c, 0x000e,
  0x0200, 0x0202, 0x0204, 0x0206, 0x0208, 0x020a, 0x020c, 0x020e,
  0x0400, 0x0402, 0x0404, 0x0406, 0x0408, 0x040a, 0x040c, 0x040e,
  0x0600, 0x0602, 0x0604, 0x0606, 0x0608, 0x060a, 0x060c, 0x060e,
  0x0800, 0x0802, 0x0804, 0x0806, 0x0808, 0x080a, 0x080c, 0x080e
};
static const uint32_t cx4_sin_table[] = {
  0x000000, 0x000324, 0x000648, 0x00096c, 0x000c8f, 0x000fb2, 0x0012d5, 0x0015f6,
  0x001917, 0x001c37, 0x001f56, 0x002273, 0x002590, 0x0028aa, 0x002bc4, 0x002edb,
  0x0031f1, 0x003505, 0x003817, 0x003b26, 0x003e33, 0x00413e, 0x004447, 0x00474d,
  0x004a50, 0x004d50, 0x00504d, 0x005347, 0x00563e, 0x005931, 0x005c22, 0x005f0e,
  0x0061f7, 0x0064dc, 0x0067bd, 0x006a9b, 0x006d74, 0x007049, 0x007319, 0x0075e5,
  0x0078ad, 0x007b70, 0x007e2e, 0x0080e7, 0x00839c, 0x00864b, 0x0088f5, 0x008b9a,
  0x008e39, 0x0090d3, 0x009368, 0x0095f6, 0x00987f, 0x009b02, 0x009d7f, 0x009ff6,
  0x00a267, 0x00a4d2, 0x00a736, 0x00a994, 0x00abeb, 0x00ae3b, 0x00b085, 0x00b2c8,
  0x00b504, 0x00b73a, 0x00b968, 0x00bb8f, 0x00bdae, 0x00bfc7, 0x00c1d8, 0x00c3e2,
  0x00c5e4, 0x00c7de, 0x00c9d1, 0x00cbbb, 0x00cd9f, 0x00cf7a, 0x00d14d, 0x00d318,
  0x00d4db, 0x00d695, 0x00d848, 0x00d9f2, 0x00db94, 0x00dd2d, 0x00debe, 0x00e046,
  0x00e1c5, 0x00e33c, 0x00e4aa, 0x00e60f, 0x00e76b, 0x00e8bf, 0x00ea09, 0x00eb4b,
  0x00ec83, 0x00edb2, 0x00eed8, 0x00eff5, 0x00f109, 0x00f213, 0x00f314, 0x00f40b,
  0x00f4fa, 0x00f5de, 0x00f6ba, 0x00f78b, 0x00f853, 0x00f912, 0x00f9c7, 0x00fa73,
  0x00fb14, 0x00fbac, 0x00fc3b, 0x00fcbf, 0x00fd3a, 0x00fdab, 0x00fe13, 0x00fe70,
  0x00fec4, 0x00ff0e, 0x00ff4e, 0x00ff84, 0x00ffb1, 0x00ffd3, 0x00ffec, 0x00fffb,
  0x000000, 0xfffcdb, 0xfff9b7, 0xfff693, 0xfff370, 0xfff04d, 0xffed2a, 0xffea09,
  0xffe6e8, 0xffe3c8, 0xffe0a9, 0xffdd8c, 0xffda6f, 0xffd755, 0xffd43b, 0xffd124,
  0xffce0e, 0xffcafa, 0xffc7e8, 0xffc4d9, 0xffc1cc, 0xffbec1, 0xffbbb8, 0xffb8b2,
  0xffb5af, 0xffb2af, 0xffafb2, 0xffacb8, 0xffa9c1, 0xffa6ce, 0xffa3dd, 0xffa0f1,
  0xff9e08, 0xff9b23, 0xff9842, 0xff9564, 0xff928b, 0xff8fb6, 0xff8ce6, 0xff8a1a,
  0xff8752, 0xff848f, 0xff81d1, 0xff7f18, 0xff7c63, 0xff79b4, 0xff770a, 0xff7465,
  0xff71c6, 0xff6f2c, 0xff6c97, 0xff6a09, 0xff6780, 0xff64fd, 0xff6280, 0xff6009,
  0xff5d98, 0xff5b2d, 0xff58c9, 0xff566b, 0xff5414, 0xff51c4, 0xff4f7a, 0xff4d37,
  0xff4afb, 0xff48c5, 0xff4697, 0xff4470, 0xff4251, 0xff4038, 0xff3e27, 0xff3c1e,
  0xff3a1b, 0xff3821, 0xff362e, 0xff3444, 0xff3260, 0xff3085, 0xff2eb2, 0xff2ce7,
  0xff2b24, 0xff296a, 0xff27b7, 0xff260d, 0xff246b, 0xff22d2, 0xff2141, 0xff1fb9,
  0xff1e3a, 0xff1cc3, 0xff1b55, 0xff19f0, 0xff1894, 0xff1740, 0xff15f6, 0xff14b4,
  0xff137c, 0xff124d, 0xff1127, 0xff100a, 0xff0ef6, 0xff0dec, 0xff0ceb, 0xff0bf4,
  0xff0b05, 0xff0a21, 0xff0945, 0xff0874, 0xff07ac, 0xff06ed, 0xff0638, 0xff058d,
  0xff04eb, 0xff0453, 0xff03c4, 0xff0340, 0xff02c5, 0xff0254, 0xff01ec, 0xff018f,
  0xff013b, 0xff00f1, 0xff00b1, 0xff007b, 0xff004e, 0xff002c, 0xff0013, 0xff0004
};
static const int16_t cx4_SinTable[] = {
       0,    402,    804,   1206,   1607,   2009,   2410,   2811,
    3211,   3611,   4011,   4409,   4808,   5205,   5602,   5997,
    6392,   6786,   7179,   7571,   7961,   8351,   8739,   9126,
    9512,   9896,  10278,  10659,  11039,  11416,  11793,  12167,
   12539,  12910,  13278,  13645,  14010,  14372,  14732,  15090,
   15446,  15800,  16151,  16499,  16846,  17189,  17530,  17869,
   18204,  18537,  18868,  19195,  19519,  19841,  20159,  20475,
   20787,  21097,  21403,  21706,  22005,  22301,  22594,  22884,
   23170,  23453,  23732,  24007,  24279,  24547,  24812,  25073,
   25330,  25583,  25832,  26077,  26319,  26557,  26790,  27020,
   27245,  27466,  27684,  27897,  28106,  28310,  28511,  28707,
   28898,  29086,  29269,  29447,  29621,  29791,  29956,  30117,
   30273,  30425,  30572,  30714,  30852,  30985,  31114,  31237,
   31357,  31471,  31581,  31685,  31785,  31881,  31971,  32057,
   32138,  32214,  32285,  32351,  32413,  32469,  32521,  32568,
   32610,  32647,  32679,  32706,  32728,  32745,  32758,  32765,
   32767,  32765,  32758,  32745,  32728,  32706,  32679,  32647,
   32610,  32568,  32521,  32469,  32413,  32351,  32285,  32214,
   32138,  32057,  31971,  31881,  31785,  31685,  31581,  31471,
   31357,  31237,  31114,  30985,  30852,  30714,  30572,  30425,
   30273,  30117,  29956,  29791,  29621,  29447,  29269,  29086,
   28898,  28707,  28511,  28310,  28106,  27897,  27684,  27466,
   27245,  27020,  26790,  26557,  26319,  26077,  25832,  25583,
   25330,  25073,  24812,  24547,  24279,  24007,  23732,  23453,
   23170,  22884,  22594,  22301,  22005,  21706,  21403,  21097,
   20787,  20475,  20159,  19841,  19519,  19195,  18868,  18537,
   18204,  17869,  17530,  17189,  16846,  16499,  16151,  15800,
   15446,  15090,  14732,  14372,  14010,  13645,  13278,  12910,
   12539,  12167,  11793,  11416,  11039,  10659,  10278,   9896,
    9512,   9126,   8739,   8351,   7961,   7571,   7179,   6786,
    6392,   5997,   5602,   5205,   4808,   4409,   4011,   3611,
    3211,   2811,   2410,   2009,   1607,   1206,    804,    402,
       0,   -402,   -804,  -1206,  -1607,  -2009,  -2410,  -2811,
   -3211,  -3611,  -4011,  -4409,  -4808,  -5205,  -5602,  -5997,
   -6392,  -6786,  -7179,  -7571,  -7961,  -8351,  -8739,  -9126,
   -9512,  -9896, -10278, -10659, -11039, -11416, -11793, -12167,
  -12539, -12910, -13278, -13645, -14010, -14372, -14732, -15090,
  -15446, -15800, -16151, -16499, -16846, -17189, -17530, -17869,
  -18204, -18537, -18868, -19195, -19519, -19841, -20159, -20475,
  -20787, -21097, -21403, -21706, -22005, -22301, -22594, -22884,
  -23170, -23453, -23732, -24007, -24279, -24547, -24812, -25073,
  -25330, -25583, -25832, -26077, -26319, -26557, -26790, -27020,
  -27245, -27466, -27684, -27897, -28106, -28310, -28511, -28707,
  -28898, -29086, -29269, -29447, -29621, -29791, -29956, -30117,
  -30273, -30425, -30572, -30714, -30852, -30985, -31114, -31237,
  -31357, -31471, -31581, -31685, -31785, -31881, -31971, -32057,
  -32138, -32214, -32285, -32351, -32413, -32469, -32521, -32568,
  -32610, -32647, -32679, -32706, -32728, -32745, -32758, -32765,
  -32767, -32765, -32758, -32745, -32728, -32706, -32679, -32647,
  -32610, -32568, -32521, -32469, -32413, -32351, -32285, -32214,
  -32138, -32057, -31971, -31881, -31785, -31685, -31581, -31471,
  -31357, -31237, -31114, -30985, -30852, -30714, -30572, -30425,
  -30273, -30117, -29956, -29791, -29621, -29447, -29269, -29086,
  -28898, -28707, -28511, -28310, -28106, -27897, -27684, -27466,
  -27245, -27020, -26790, -26557, -26319, -26077, -25832, -25583,
  -25330, -25073, -24812, -24547, -24279, -24007, -23732, -23453,
  -23170, -22884, -22594, -22301, -22005, -21706, -21403, -21097,
  -20787, -20475, -20159, -19841, -19519, -19195, -18868, -18537,
  -18204, -17869, -17530, -17189, -16846, -16499, -16151, -15800,
  -15446, -15090, -14732, -14372, -14010, -13645, -13278, -12910,
  -12539, -12167, -11793, -11416, -11039, -10659, -10278,  -9896,
   -9512,  -9126,  -8739,  -8351,  -7961,  -7571,  -7179,  -6786,
   -6392,  -5997,  -5602,  -5205,  -4808,  -4409,  -4011,  -3611,
   -3211,  -2811,  -2410,  -2009,  -1607,  -1206,   -804,   -402
};
static const int16_t cx4_CosTable[] = {
   32767,  32765,  32758,  32745,  32728,  32706,  32679,  32647,
   32610,  32568,  32521,  32469,  32413,  32351,  32285,  32214,
   32138,  32057,  31971,  31881,  31785,  31685,  31581,  31471,
   31357,  31237,  31114,  30985,  30852,  30714,  30572,  30425,
   30273,  30117,  29956,  29791,  29621,  29447,  29269,  29086,
   28898,  28707,  28511,  28310,  28106,  27897,  27684,  27466,
   27245,  27020,  26790,  26557,  26319,  26077,  25832,  25583,
   25330,  25073,  24812,  24547,  24279,  24007,  23732,  23453,
   23170,  22884,  22594,  22301,  22005,  21706,  21403,  21097,
   20787,  20475,  20159,  19841,  19519,  19195,  18868,  18537,
   18204,  17869,  17530,  17189,  16846,  16499,  16151,  15800,
   15446,  15090,  14732,  14372,  14010,  13645,  13278,  12910,
   12539,  12167,  11793,  11416,  11039,  10659,  10278,   9896,
    9512,   9126,   8739,   8351,   7961,   7571,   7179,   6786,
    6392,   5997,   5602,   5205,   4808,   4409,   4011,   3611,
    3211,   2811,   2410,   2009,   1607,   1206,    804,    402,
       0,   -402,   -804,  -1206,  -1607,  -2009,  -2410,  -2811,
   -3211,  -3611,  -4011,  -4409,  -4808,  -5205,  -5602,  -5997,
   -6392,  -6786,  -7179,  -7571,  -7961,  -8351,  -8739,  -9126,
   -9512,  -9896, -10278, -10659, -11039, -11416, -11793, -12167,
  -12539, -12910, -13278, -13645, -14010, -14372, -14732, -15090,
  -15446, -15800, -16151, -16499, -16846, -17189, -17530, -17869,
  -18204, -18537, -18868, -19195, -19519, -19841, -20159, -20475,
  -20787, -21097, -21403, -21706, -22005, -22301, -22594, -22884,
  -23170, -23453, -23732, -24007, -24279, -24547, -24812, -25073,
  -25330, -25583, -25832, -26077, -26319, -26557, -26790, -27020,
  -27245, -27466, -27684, -27897, -28106, -28310, -28511, -28707,
  -28898, -29086, -29269, -29447, -29621, -29791, -29956, -30117,
  -30273, -30425, -30572, -30714, -30852, -30985, -31114, -31237,
  -31357, -31471, -31581, -31685, -31785, -31881, -31971, -32057,
  -32138, -32214, -32285, -32351, -32413, -32469, -32521, -32568,
  -32610, -32647, -32679, -32706, -32728, -32745, -32758, -32765,
  -32767, -32765, -32758, -32745, -32728, -32706, -32679, -32647,
  -32610, -32568, -32521, -32469, -32413, -32351, -32285, -32214,
  -32138, -32057, -31971, -31881, -31785, -31685, -31581, -31471,
  -31357, -31237, -31114, -30985, -30852, -30714, -30572, -30425,
  -30273, -30117, -29956, -29791, -29621, -29447, -29269, -29086,
  -28898, -28707, -28511, -28310, -28106, -27897, -27684, -27466,
  -27245, -27020, -26790, -26557, -26319, -26077, -25832, -25583,
  -25330, -25073, -24812, -24547, -24279, -24007, -23732, -23453,
  -23170, -22884, -22594, -22301, -22005, -21706, -21403, -21097,
  -20787, -20475, -20159, -19841, -19519, -19195, -18868, -18537,
  -18204, -17869, -17530, -17189, -16846, -16499, -16151, -15800,
  -15446, -15090, -14732, -14372, -14010, -13645, -13278, -12910,
  -12539, -12167, -11793, -11416, -11039, -10659, -10278,  -9896,
   -9512,  -9126,  -8739,  -8351,  -7961,  -7571,  -7179,  -6786,
   -6392,  -5997,  -5602,  -5205,  -4808,  -4409,  -4011,  -3611,
   -3211,  -2811,  -2410,  -2009,  -1607,  -1206,   -804,   -402,
       0,    402,    804,   1206,   1607,   2009,   2410,   2811,
    3211,   3611,   4011,   4409,   4808,   5205,   5602,   5997,
    6392,   6786,   7179,   7571,   7961,   8351,   8739,   9126,
    9512,   9896,  10278,  10659,  11039,  11416,  11793,  12167,
   12539,  12910,  13278,  13645,  14010,  14372,  14732,  15090,
   15446,  15800,  16151,  16499,  16846,  17189,  17530,  17869,
   18204,  18537,  18868,  19195,  19519,  19841,  20159,  20475,
   20787,  21097,  21403,  21706,  22005,  22301,  22594,  22884,
   23170,  23453,  23732,  24007,  24279,  24547,  24812,  25073,
   25330,  25583,  25832,  26077,  26319,  26557,  26790,  27020,
   27245,  27466,  27684,  27897,  28106,  28310,  28511,  28707,
   28898,  29086,  29269,  29447,  29621,  29791,  29956,  30117,
   30273,  30425,  30572,  30714,  30852,  30985,  31114,  31237,
   31357,  31471,  31581,  31685,  31785,  31881,  31971,  32057,
   32138,  32214,  32285,  32351,  32413,  32469,  32521,  32568,
   32610,  32647,  32679,  32706,  32728,  32745,  32758,  32765
};

#define Tan(a) (cx4_CosTable[a] ? ((((int32)cx4_SinTable[a]) << 16) / cx4_CosTable[a]) : 0x80000000)

//Wireframe Helpers
static void cx4_C4TransfWireFrame() {
  double c4x = (double)cx4->wfx;
  double c4y = (double)cx4->wfy;
  double c4z = (double)cx4->wfz - 0x95;
  double tanval, c4x2, c4y2, c4z2;

  //Rotate X
  tanval = -(double)cx4->wfx2 * PI * 2 / 128;
  c4y2   = c4y * cx4_cos(tanval) - c4z * cx4_sin(tanval);
  c4z2   = c4y * cx4_sin(tanval) + c4z * cx4_cos(tanval);

  //Rotate Y
  tanval = -(double)cx4->wfy2 * PI * 2 / 128;
  c4x2   = c4x * cx4_cos(tanval)  + c4z2 * cx4_sin(tanval);
  c4z    = c4x * -cx4_sin(tanval) + c4z2 * cx4_cos(tanval);

  //Rotate Z
  tanval = -(double)cx4->wfdist * PI * 2 / 128;
  c4x    = c4x2 * cx4_cos(tanval) - c4y2 * cx4_sin(tanval);
  c4y    = c4x2 * cx4_sin(tanval) + c4y2 * cx4_cos(tanval);

  //Scale
  cx4->wfx = (int16)(c4x * cx4->wfscale / (0x90 * (c4z + 0x95)) * 0x95);
  cx4->wfy = (int16)(c4y * cx4->wfscale / (0x90 * (c4z + 0x95)) * 0x95);
}

static void cx4_C4CalcWireFrame() {
  cx4->wfx = cx4->wfx2 - cx4->wfx;
  cx4->wfy = cx4->wfy2 - cx4->wfy;

  if(abs(cx4->wfx) > abs(cx4->wfy)) {
    cx4->wfdist = abs(cx4->wfx) + 1;
    cx4->wfy = (256 * (long)cx4->wfy) / abs(cx4->wfx);
    cx4->wfx = (cx4->wfx < 0) ? -256 : 256;
  } else if(cx4->wfy != 0) {
    cx4->wfdist = abs(cx4->wfy) + 1;
    cx4->wfx = (256 * (long)cx4->wfx) / abs(cx4->wfy);
    cx4->wfy = (cx4->wfy < 0) ? -256 : 256;
  } else {
    cx4->wfdist = 0;
  }
}

static void cx4_C4TransfWireFrame2() {
  double c4x = (double)cx4->wfx;
  double c4y = (double)cx4->wfy;
  double c4z = (double)cx4->wfz;
  double tanval, c4x2, c4y2, c4z2;

  //Rotate X
  tanval = -(double)cx4->wfx2 * PI * 2 / 128;
  c4y2   = c4y * cx4_cos(tanval) - c4z * cx4_sin(tanval);
  c4z2   = c4y * cx4_sin(tanval) + c4z * cx4_cos(tanval);

  //Rotate Y
  tanval = -(double)cx4->wfy2 * PI * 2 / 128;
  c4x2   = c4x * cx4_cos(tanval)  + c4z2 * cx4_sin(tanval);
  c4z    = c4x * -cx4_sin(tanval) + c4z2 * cx4_cos(tanval);

  //Rotate Z
  tanval = -(double)cx4->wfdist * PI * 2 / 128;
  c4x    = c4x2 * cx4_cos(tanval) - c4y2 * cx4_sin(tanval);
  c4y    = c4x2 * cx4_sin(tanval) + c4y2 * cx4_cos(tanval);

  //Scale
  cx4->wfx = (int16)(c4x * cx4->wfscale / 0x100);
  cx4->wfy = (int16)(c4y * cx4->wfscale / 0x100);
}

static void cx4_C4DrawWireFrame() {
  uint32 line = cx4_readl(0x1f80);
  uint32 point1, point2;
  int16 X1, Y1, Z1;
  int16 X2, Y2, Z2;
  uint8 Color;

  for(int32 i = cx4->ram[0x0295]; i > 0; i--, line += 5) {
    if(cx4_bus_read(line) == 0xff && cx4_bus_read(line + 1) == 0xff) {
      int32 tmp = line - 5;
      while(cx4_bus_read(tmp + 2) == 0xff && cx4_bus_read(tmp + 3) == 0xff && (tmp + 2) >= 0) { tmp -= 5; }
      point1 = (cx4_read8(0x1f82) << 16) | (cx4_bus_read(tmp + 2) << 8) | cx4_bus_read(tmp + 3);
    } else {
      point1 = (cx4_read8(0x1f82) << 16) | (cx4_bus_read(line) << 8) | cx4_bus_read(line + 1);
    }
    point2 = (cx4_read8(0x1f82) << 16) | (cx4_bus_read(line + 2) << 8) | cx4_bus_read(line + 3);

    X1=(cx4_bus_read(point1 + 0) << 8) | cx4_bus_read(point1 + 1);
    Y1=(cx4_bus_read(point1 + 2) << 8) | cx4_bus_read(point1 + 3);
    Z1=(cx4_bus_read(point1 + 4) << 8) | cx4_bus_read(point1 + 5);
    X2=(cx4_bus_read(point2 + 0) << 8) | cx4_bus_read(point2 + 1);
    Y2=(cx4_bus_read(point2 + 2) << 8) | cx4_bus_read(point2 + 3);
    Z2=(cx4_bus_read(point2 + 4) << 8) | cx4_bus_read(point2 + 5);
    Color = cx4_bus_read(line + 4);
    cx4_C4DrawLine(X1, Y1, Z1, X2, Y2, Z2, Color);
  }
}

static void cx4_C4DrawLine(int32 X1, int32 Y1, int16 Z1, int32 X2, int32 Y2, int16 Z2, uint8 Color) {
  //Transform coordinates
  cx4->wfx  = (int16)X1;
  cx4->wfy  = (int16)Y1;
  cx4->wfz  = Z1;
  cx4->wfscale = cx4_read8(0x1f90);
  cx4->wfx2 = cx4_read8(0x1f86);
  cx4->wfy2 = cx4_read8(0x1f87);
  cx4->wfdist  = cx4_read8(0x1f88);
  cx4_C4TransfWireFrame2();
  X1 = (cx4->wfx + 48) << 8;
  Y1 = (cx4->wfy + 48) << 8;

  cx4->wfx = (int16)X2;
  cx4->wfy = (int16)Y2;
  cx4->wfz = Z2;
  cx4_C4TransfWireFrame2();
  X2 = (cx4->wfx + 48) << 8;
  Y2 = (cx4->wfy + 48) << 8;

  //Get line info
  cx4->wfx  = (int16)(X1 >> 8);
  cx4->wfy  = (int16)(Y1 >> 8);
  cx4->wfx2 = (int16)(X2 >> 8);
  cx4->wfy2 = (int16)(Y2 >> 8);
  cx4_C4CalcWireFrame();
  X2 = (int16)cx4->wfx;
  Y2 = (int16)cx4->wfy;

  //Render line
  for(int32 i = cx4->wfdist ? cx4->wfdist : (int16)1; i > 0; i--) {
    if(X1 > 0xff && Y1 > 0xff && X1 < 0x6000 && Y1 < 0x6000) {
      uint16 addr = (((Y1 >> 8) >> 3) << 8) - (((Y1 >> 8) >> 3) << 6) + (((X1 >> 8) >> 3) << 4) + ((Y1 >> 8) & 7) * 2;
      uint8 bit = 0x80 >> ((X1 >> 8) & 7);
      cx4->ram[addr + 0x300] &= ~bit;
      cx4->ram[addr + 0x301] &= ~bit;
      if(Color & 1) cx4->ram[addr + 0x300] |= bit;
      if(Color & 2) cx4->ram[addr + 0x301] |= bit;
    }
    X1 += X2;
    Y1 += Y2;
  }
}

static void cx4_C4DoScaleRotate(int row_padding) {
  int16 A, B, C, D;

  //Calculate matrix
  int32 XScale = cx4_readw(0x1f8f);
  int32 YScale = cx4_readw(0x1f92);

  if(XScale & 0x8000)XScale = 0x7fff;
  if(YScale & 0x8000)YScale = 0x7fff;

  if(cx4_readw(0x1f80) == 0) {  //no rotation
    A = (int16)XScale;
    B = 0;
    C = 0;
    D = (int16)YScale;
  } else if(cx4_readw(0x1f80) == 128) {  //90 degree rotation
    A = 0;
    B = (int16)(-YScale);
    C = (int16)XScale;
    D = 0;
  } else if(cx4_readw(0x1f80) == 256) {  //180 degree rotation
    A = (int16)(-XScale);
    B = 0;
    C = 0;
    D = (int16)(-YScale);
  } else if(cx4_readw(0x1f80) == 384) {  //270 degree rotation
    A = 0;
    B = (int16)YScale;
    C = (int16)(-XScale);
    D = 0;
  } else {
    A = (int16)  sar(cx4_CosTable[cx4_readw(0x1f80) & 0x1ff] * XScale, 15);
    B = (int16)(-sar(cx4_SinTable[cx4_readw(0x1f80) & 0x1ff] * YScale, 15));
    C = (int16)  sar(cx4_SinTable[cx4_readw(0x1f80) & 0x1ff] * XScale, 15);
    D = (int16)  sar(cx4_CosTable[cx4_readw(0x1f80) & 0x1ff] * YScale, 15);
  }

  //Calculate Pixel Resolution
  uint8 w = cx4_read8(0x1f89) & ~7;
  uint8 h = cx4_read8(0x1f8c) & ~7;

  //Clear the output RAM
  memset(cx4->ram, 0, (w + row_padding / 4) * h / 2);

  int32 Cx = (int16)cx4_readw(0x1f83);
  int32 Cy = (int16)cx4_readw(0x1f86);

  //Calculate start position (i.e. (Ox, Oy) = (0, 0))
  //The low 12 bits are fractional, so (Cx<<12) gives us the Cx we want in
  //the function. We do Cx*A etc normally because the matrix parameters
  //already have the fractional parts.
  int32 LineX = (Cx << 12) - Cx * A - Cx * B;
  int32 LineY = (Cy << 12) - Cy * C - Cy * D;

  //Start loop
  uint32 X, Y;
  uint8 byte;
  int32 outidx = 0;
  uint8 bit    = 0x80;

  for(int32 y = 0; y < h; y++) {
    X = LineX;
    Y = LineY;
    for(int32 x = 0; x < w; x++) {
      if((X >> 12) >= w || (Y >> 12) >= h) {
        byte = 0;
      } else {
        uint32 addr = (Y >> 12) * w + (X >> 12);
        byte = cx4_read8(0x600 + (addr >> 1));
        if(addr & 1) { byte >>= 4; }
      }

      //De-bitplanify
      if(byte & 1) cx4->ram[outidx     ] |= bit;
      if(byte & 2) cx4->ram[outidx +  1] |= bit;
      if(byte & 4) cx4->ram[outidx + 16] |= bit;
      if(byte & 8) cx4->ram[outidx + 17] |= bit;

      bit >>= 1;
      if(!bit) {
        bit     = 0x80;
        outidx += 32;
      }

      X += A;  //Add 1 to output x => add an A and a C
      Y += C;
    }
    outidx += 2 + row_padding;
    if(outidx & 0x10) {
      outidx &= ~0x10;
    } else {
      outidx -= w * 4 + row_padding;
    }
    LineX += B;  //Add 1 to output y => add a B and a D
    LineY += D;
  }
}



//Build OAM
static void cx4_op00_00() {
  uint32 oamptr = cx4->ram[0x626] << 2;
  for(int32 i = 0x1fd; i > oamptr && i >= 0; i -= 4) {
    //clear oam-to-be
    if(i >= 0) cx4->ram[i] = 0xe0;
  }

  uint16 globalx, globaly;
  uint32 oamptr2;
  int16  sprx, spry;
  uint8  sprname, sprattr;
  uint8  sprcount;

  globalx = cx4_readw(0x621);
  globaly = cx4_readw(0x623);
  oamptr2 = 0x200 + (cx4->ram[0x626] >> 2);

  if(!cx4->ram[0x620]) return;

  sprcount = 128 - cx4->ram[0x626];
  uint8 offset = (cx4->ram[0x626] & 3) * 2;
  uint32 srcptr = 0x220;

  for(int i = cx4->ram[0x620]; i > 0 && sprcount > 0; i--, srcptr += 16) {
    sprx = cx4_readw(srcptr)     - globalx;
    spry = cx4_readw(srcptr + 2) - globaly;
    sprname = cx4->ram[srcptr + 5];
    sprattr = cx4->ram[srcptr + 4] | cx4->ram[srcptr + 6];

    uint32 spraddr = cx4_readl(srcptr + 7);
    if(cx4_bus_read(spraddr)) {
      int16 x, y;
      for(int sprcnt = cx4_bus_read(spraddr++); sprcnt > 0 && sprcount > 0; sprcnt--, spraddr += 4) {
        x = (int8)cx4_bus_read(spraddr + 1);
        if(sprattr & 0x40) {
          x = -x - ((cx4_bus_read(spraddr) & 0x20) ? 16 : 8);
        }
        x += sprx;
        if(x >= -16 && x <= 272) {
          y = (int8)cx4_bus_read(spraddr + 2);
          if(sprattr & 0x80) {
            y = -y - ((cx4_bus_read(spraddr) & 0x20) ? 16 : 8);
          }
          y += spry;
          if(y >= -16 && y <= 224) {
            cx4->ram[oamptr    ] = (uint8)x;
            cx4->ram[oamptr + 1] = (uint8)y;
            cx4->ram[oamptr + 2] = sprname + cx4_bus_read(spraddr + 3);
            cx4->ram[oamptr + 3] = sprattr ^ (cx4_bus_read(spraddr) & 0xc0);
            cx4->ram[oamptr2] &= ~(3 << offset);
            if(x & 0x100) cx4->ram[oamptr2] |= 1 << offset;
            if(cx4_bus_read(spraddr) & 0x20) cx4->ram[oamptr2] |= 2 << offset;
            oamptr += 4;
            sprcount--;
            offset = (offset + 2) & 6;
            if(!offset)oamptr2++;
          }
        }
      }
    } else if(sprcount > 0) {
      cx4->ram[oamptr    ] = (uint8)sprx;
      cx4->ram[oamptr + 1] = (uint8)spry;
      cx4->ram[oamptr + 2] = sprname;
      cx4->ram[oamptr + 3] = sprattr;
      cx4->ram[oamptr2] &= ~(3 << offset);
      if(sprx & 0x100) cx4->ram[oamptr2] |= 3 << offset;
      else cx4->ram[oamptr2] |= 2 << offset;
      oamptr += 4;
      sprcount--;
      offset = (offset + 2) & 6;
      if(!offset) oamptr2++;
    }
  }
}

//Scale and Rotate
static void cx4_op00_03() {
  cx4_C4DoScaleRotate(0);
}

//Transform Lines
static void cx4_op00_05() {
  cx4->wfx2 = cx4_read8(0x1f83);
  cx4->wfy2 = cx4_read8(0x1f86);
  cx4->wfdist  = cx4_read8(0x1f89);
  cx4->wfscale = cx4_read8(0x1f8c);

//Transform Vertices
uint32 ptr = 0;
  for(int32 i = cx4_readw(0x1f80); i > 0; i--, ptr += 0x10) {
    cx4->wfx = cx4_readw(ptr + 1);
    cx4->wfy = cx4_readw(ptr + 5);
    cx4->wfz = cx4_readw(ptr + 9);
    cx4_C4TransfWireFrame();

    //Displace
    cx4_writew(ptr + 1, cx4->wfx + 0x80);
    cx4_writew(ptr + 5, cx4->wfy + 0x50);
  }

  cx4_writew(0x600,     23);
  cx4_writew(0x602,     0x60);
  cx4_writew(0x605,     0x40);
  cx4_writew(0x600 + 8, 23);
  cx4_writew(0x602 + 8, 0x60);
  cx4_writew(0x605 + 8, 0x40);

  ptr = 0xb02;
  uint32 ptr2 = 0;

  for(int32 i = cx4_readw(0xb00); i > 0; i--, ptr += 2, ptr2 += 8) {
    cx4->wfx  = cx4_readw((cx4_read8(ptr + 0) << 4) + 1);
    cx4->wfy  = cx4_readw((cx4_read8(ptr + 0) << 4) + 5);
    cx4->wfx2 = cx4_readw((cx4_read8(ptr + 1) << 4) + 1);
    cx4->wfy2 = cx4_readw((cx4_read8(ptr + 1) << 4) + 5);
    cx4_C4CalcWireFrame();
    cx4_writew(ptr2 + 0x600, cx4->wfdist ? cx4->wfdist : (int16)1);
    cx4_writew(ptr2 + 0x602, cx4->wfx);
    cx4_writew(ptr2 + 0x605, cx4->wfy);
  }
}

//Scale and Rotate
static void cx4_op00_07() {
  cx4_C4DoScaleRotate(64);
}

//Draw Wireframe
static void cx4_op00_08() {
  cx4_C4DrawWireFrame();
}

//Disintegrate
static void cx4_op00_0b() {
  uint8  width, height;
  uint32 startx, starty;
  uint32 srcptr;
  uint32 x, y;
  int32  scalex, scaley;
  int32  cx, cy;
  int32  i, j;

  width  = cx4_read8(0x1f89);
  height = cx4_read8(0x1f8c);
  cx     = cx4_readw(0x1f80);
  cy     = cx4_readw(0x1f83);

  scalex = (int16)cx4_readw(0x1f86);
  scaley = (int16)cx4_readw(0x1f8f);
  startx = -cx * scalex + (cx << 8);
  starty = -cy * scaley + (cy << 8);
  srcptr = 0x600;

  for(i = 0; i < (width * height) >> 1; i++) {
    cx4_write8(i, 0);
  }

  for(y = starty, i = 0;i < height; i++, y += scaley) {
    for(x = startx, j = 0;j < width; j++, x += scalex) {
      if((x >> 8) < width && (y >> 8) < height && (y >> 8) * width + (x >> 8) < 0x2000) {
        uint8 pixel = (j & 1) ? (uint8)(cx4->ram[srcptr] >> 4) : (cx4->ram[srcptr]);
        int32 index = (y >> 11) * width * 4 + (x >> 11) * 32 + ((y >> 8) & 7) * 2;
        uint8 mask = 0x80 >> ((x >> 8) & 7);

        if(pixel & 1) cx4->ram[index     ] |= mask;
        if(pixel & 2) cx4->ram[index +  1] |= mask;
        if(pixel & 4) cx4->ram[index + 16] |= mask;
        if(pixel & 8) cx4->ram[index + 17] |= mask;
      }
      if(j & 1) srcptr++;
    }
  }
}

//Bitplane Wave
static void cx4_op00_0c() {
  uint32 destptr = 0;
  uint32 waveptr = cx4_read8(0x1f83);
  uint16 mask1   = 0xc0c0;
  uint16 mask2   = 0x3f3f;

  for(int j = 0; j < 0x10; j++) {
    do {
      int16 height = -((int8)cx4_read8(waveptr + 0xb00)) - 16;
      for(int i = 0; i < 40; i++) {
        uint16 temp = cx4_readw(destptr + cx4_wave_data[i]) & mask2;
        if(height >= 0) {
          if(height < 8) {
            temp |= mask1 & cx4_readw(0xa00 + height * 2);
          } else {
            temp |= mask1 & 0xff00;
          }
        }
        cx4_writew(destptr + cx4_wave_data[i], temp);
        height++;
      }
      waveptr = (waveptr + 1) & 0x7f;
      mask1   = (mask1 >> 2) | (mask1 << 6);
      mask2   = (mask2 >> 2) | (mask2 << 6);
    } while(mask1 != 0xc0c0);
    destptr += 16;

    do {
      int16 height = -((int8)cx4_read8(waveptr + 0xb00)) - 16;
      for(int i = 0; i < 40; i++) {
        uint16 temp = cx4_readw(destptr + cx4_wave_data[i]) & mask2;
        if(height >= 0) {
          if(height < 8) {
            temp |= mask1 & cx4_readw(0xa10 + height * 2);
          } else {
            temp |= mask1 & 0xff00;
          }
        }
        cx4_writew(destptr + cx4_wave_data[i], temp);
        height++;
      }
      waveptr = (waveptr + 1) & 0x7f;
      mask1   = (mask1 >> 2) | (mask1 << 6);
      mask2   = (mask2 >> 2) | (mask2 << 6);
    } while(mask1 != 0xc0c0);
    destptr += 16;
  }
}



//Sprite Functions
static void cx4_op00() {
  switch(cx4->ram[0x1f4d]) {
    case 0x00: cx4_op00_00(); break;
    case 0x03: cx4_op00_03(); break;
    case 0x05: cx4_op00_05(); break;
    case 0x07: cx4_op00_07(); break;
    case 0x08: cx4_op00_08(); break;
    case 0x0b: cx4_op00_0b(); break;
    case 0x0c: cx4_op00_0c(); break;
  }
}

//Draw Wireframe
static void cx4_op01() {
  memset(cx4->ram + 0x300, 0, 2304);
  cx4_C4DrawWireFrame();
}

//Propulsion
static void cx4_op05() {
  int32 temp = 0x10000;
  if(cx4_readw(0x1f83)) {
    temp = sar((temp / cx4_readw(0x1f83)) * cx4_readw(0x1f81), 8);
  }
  cx4_writew(0x1f80, temp);
}

//Set Vector length
static void cx4_op0d() {
  cx4->fx    = cx4_readw(0x1f80);
  cx4->fy    = cx4_readw(0x1f83);
  cx4->fdistval = cx4_readw(0x1f86);
  double tanval = sqrt(((double)cx4->fy) * ((double)cx4->fy) + ((double)cx4->fx) * ((double)cx4->fx));
  tanval = (double)cx4->fdistval / tanval;
  cx4->fy = (int16)(((double)cx4->fy * tanval) * 0.99);
  cx4->fx = (int16)(((double)cx4->fx * tanval) * 0.98);
  cx4_writew(0x1f89, cx4->fx);
  cx4_writew(0x1f8c, cx4->fy);
}

//Triangle
static void cx4_op10() {
  cx4->r[0] = cx4_ldr(0);
  cx4->r[1] = cx4_ldr(1);

  cx4->r[4] = cx4->r[0] & 0x1ff;
  if(cx4->r[1] & 0x8000)cx4->r[1] |= ~0x7fff;
  else cx4->r[1] &= 0x7fff;

  cx4_mul_vals(cx4_cos(cx4->r[4]), cx4->r[1], cx4->r[5], cx4->r[2]);
  cx4->r[5] = (cx4->r[5] >> 16) & 0xff;
  cx4->r[2] = (cx4->r[2] << 8) + cx4->r[5];

  cx4_mul_vals(cx4_sin(cx4->r[4]), cx4->r[1], cx4->r[5], cx4->r[3]);
  cx4->r[5] = (cx4->r[5] >> 16) & 0xff;
  cx4->r[3] = (cx4->r[3] << 8) + cx4->r[5];

  cx4_str(0, cx4->r[0]);
  cx4_str(1, cx4->r[1]);
  cx4_str(2, cx4->r[2]);
  cx4_str(3, cx4->r[3]);
  cx4_str(4, cx4->r[4]);
  cx4_str(5, cx4->r[5]);
}

//Triangle
static void cx4_op13() {
  cx4->r[0] = cx4_ldr(0);
  cx4->r[1] = cx4_ldr(1);

  cx4->r[4] = cx4->r[0] & 0x1ff;

  cx4_mul_vals(cx4_cos(cx4->r[4]), cx4->r[1], cx4->r[5], cx4->r[2]);
  cx4->r[5] = (cx4->r[5] >> 8) & 0xffff;
  cx4->r[2] = (cx4->r[2] << 16) + cx4->r[5];

  cx4_mul_vals(cx4_sin(cx4->r[4]), cx4->r[1], cx4->r[5], cx4->r[3]);
  cx4->r[5] = (cx4->r[5] >> 8) & 0xffff;
  cx4->r[3] = (cx4->r[3] << 16) + cx4->r[5];

  cx4_str(0, cx4->r[0]);
  cx4_str(1, cx4->r[1]);
  cx4_str(2, cx4->r[2]);
  cx4_str(3, cx4->r[3]);
  cx4_str(4, cx4->r[4]);
  cx4_str(5, cx4->r[5]);
}

//Pythagorean
static void cx4_op15() {
  cx4->fx = cx4_readw(0x1f80);
  cx4->fy = cx4_readw(0x1f83);
  cx4->fdist = (int16)sqrt((double)cx4->fx * (double)cx4->fx + (double)cx4->fy * (double)cx4->fy);
  cx4_writew(0x1f80, cx4->fdist);
}

//Calculate distance
static void cx4_op1f() {
  cx4->fx = cx4_readw(0x1f80);
  cx4->fy = cx4_readw(0x1f83);
  if(!cx4->fx) {
    cx4->fangle = (cx4->fy > 0) ? 0x080 : 0x180;
  } else {
    double tanval = ((double)cx4->fy) / ((double)cx4->fx);
    cx4->fangle = (short)(atan(tanval) / (PI * 2) * 512);
    cx4->fangle = cx4->fangle;
    if(cx4->fx < 0) {
      cx4->fangle += 0x100;
    }
    cx4->fangle &= 0x1ff;
  }
  cx4_writew(0x1f86, cx4->fangle);
}

//Trapezoid
static void cx4_op22() {
  int16 angle1 = cx4_readw(0x1f8c) & 0x1ff;
  int16 angle2 = cx4_readw(0x1f8f) & 0x1ff;
  int32 tan1 = Tan(angle1);
  int32 tan2 = Tan(angle2);
  int16 y = cx4_readw(0x1f83) - cx4_readw(0x1f89);
  int16 left, right;

  for(int32 j = 0; j < 225; j++, y++) {
    if(y >= 0) {
      left  = sar((int32)tan1 * y, 16) - cx4_readw(0x1f80) + cx4_readw(0x1f86);
      right = sar((int32)tan2 * y, 16) - cx4_readw(0x1f80) + cx4_readw(0x1f86) + cx4_readw(0x1f93);

      if(left < 0 && right < 0) {
        left  = 1;
        right = 0;
      } else if(left < 0) {
        left  = 0;
      } else if(right < 0) {
        right = 0;
      }

      if(left > 255 && right > 255) {
        left  = 255;
        right = 254;
      } else if(left > 255) {
        left  = 255;
      } else if(right > 255) {
        right = 255;
      }
    } else {
      left  = 1;
      right = 0;
    }
    cx4->ram[j + 0x800] = (uint8)left;
    cx4->ram[j + 0x900] = (uint8)right;
  }
}

//Multiply
static void cx4_op25() {
  cx4->r[0] = cx4_ldr(0);
  cx4->r[1] = cx4_ldr(1);
  cx4_mul_vals(cx4->r[0], cx4->r[1], cx4->r[0], cx4->r[1]);
  cx4_str(0, cx4->r[0]);
  cx4_str(1, cx4->r[1]);
}

//Transform Coords
static void cx4_op2d() {
  cx4->wfx  = cx4_readw(0x1f81);
  cx4->wfy  = cx4_readw(0x1f84);
  cx4->wfz  = cx4_readw(0x1f87);
  cx4->wfx2 = cx4_read8(0x1f89);
  cx4->wfy2 = cx4_read8(0x1f8a);
  cx4->wfdist  = cx4_read8(0x1f8b);
  cx4->wfscale = cx4_readw(0x1f90);
  cx4_C4TransfWireFrame2();
  cx4_writew(0x1f80, cx4->wfx);
  cx4_writew(0x1f83, cx4->wfy);
}

//Sum
static void cx4_op40() {
  cx4->r[0] = 0;
  for(uint32 i=0;i<0x800;i++) {
    cx4->r[0] += cx4->ram[i];
  }
  cx4_str(0, cx4->r[0]);
}

//Square
static void cx4_op54() {
  cx4->r[0] = cx4_ldr(0);
  cx4_mul_vals(cx4->r[0], cx4->r[0], cx4->r[1], cx4->r[2]);
  cx4_str(1, cx4->r[1]);
  cx4_str(2, cx4->r[2]);
}

//Immediate Register
static void cx4_op5c() {
  cx4_str(0, 0x000000);
  cx4_immediate_reg(0);
}

//Immediate Register (Multiple)
static void cx4_op5e() { cx4_immediate_reg( 0); }
static void cx4_op60() { cx4_immediate_reg( 3); }
static void cx4_op62() { cx4_immediate_reg( 6); }
static void cx4_op64() { cx4_immediate_reg( 9); }
static void cx4_op66() { cx4_immediate_reg(12); }
static void cx4_op68() { cx4_immediate_reg(15); }
static void cx4_op6a() { cx4_immediate_reg(18); }
static void cx4_op6c() { cx4_immediate_reg(21); }
static void cx4_op6e() { cx4_immediate_reg(24); }
static void cx4_op70() { cx4_immediate_reg(27); }
static void cx4_op72() { cx4_immediate_reg(30); }
static void cx4_op74() { cx4_immediate_reg(33); }
static void cx4_op76() { cx4_immediate_reg(36); }
static void cx4_op78() { cx4_immediate_reg(39); }
static void cx4_op7a() { cx4_immediate_reg(42); }
static void cx4_op7c() { cx4_immediate_reg(45); }

//Immediate ROM
static void cx4_op89() {
  cx4_str(0, 0x054336);
  cx4_str(1, 0xffffff);
}



static void cx4_immediate_reg(uint32 start) {
    uint32 r0 = cx4_ldr(0);
    for (uint32 i = start; i < 48; i++) {
        if ((r0 & 0x0fff) < 0x0c00) cx4->ram[r0 & 0x0fff] = cx4_immediate_data[i];
        r0++;
    }
    cx4_str(0, r0);
}
static void cx4_transfer_data(void) {
    const uint32 src = cx4_read8(0x40) | (uint32)cx4_read8(0x41) << 8 | (uint32)cx4_read8(0x42) << 16;
    const uint16 count = cx4_readw(0x43);
    uint16 dest = cx4_readw(0x45);
    for (uint32 i = 0; i < count; i++) cx4_write8(dest++, cx4_bus_read(src + i));
}
static void cx4_write(uint32 addr, uint8 data) {
    addr &= 0x1fff;
    if (addr < 0x0c00) { cx4->ram[addr] = data; return; }
    if (addr < 0x1f00) return;
    cx4->ram[addr] = data;
    if (addr == 0x1f47) { cx4_transfer_data(); return; }
    if (addr != 0x1f4f) return;
    if (cx4_read8(0x4d) == 0x0e && !(data & 0xc3)) { cx4_write8(0x80, (uint8)(data >> 2)); return; }
    switch (data) {
    case 0x00: cx4_op00(); break;
    case 0x01: cx4_op01(); break;
    case 0x05: cx4_op05(); break;
    case 0x0d: cx4_op0d(); break;
    case 0x10: cx4_op10(); break;
    case 0x13: cx4_op13(); break;
    case 0x15: cx4_op15(); break;
    case 0x1f: cx4_op1f(); break;
    case 0x22: cx4_op22(); break;
    case 0x25: cx4_op25(); break;
    case 0x2d: cx4_op2d(); break;
    case 0x40: cx4_op40(); break;
    case 0x54: cx4_op54(); break;
    case 0x5c: cx4_op5c(); break;
    case 0x5e: cx4_op5e(); break;
    case 0x60: cx4_op60(); break;
    case 0x62: cx4_op62(); break;
    case 0x64: cx4_op64(); break;
    case 0x66: cx4_op66(); break;
    case 0x68: cx4_op68(); break;
    case 0x6a: cx4_op6a(); break;
    case 0x6c: cx4_op6c(); break;
    case 0x6e: cx4_op6e(); break;
    case 0x70: cx4_op70(); break;
    case 0x72: cx4_op72(); break;
    case 0x74: cx4_op74(); break;
    case 0x76: cx4_op76(); break;
    case 0x78: cx4_op78(); break;
    case 0x7a: cx4_op7a(); break;
    case 0x7c: cx4_op7c(); break;
    case 0x89: cx4_op89(); break;
    default: break;
    }
}
void snes_cx4_reset(void) { memset(cx4, 0, sizeof *cx4); }
int snes_cx4_window(uint32_t at) {
    if (!machine.cx4_attached) return 0;
    const unsigned bank = at >> 16, off = at & 0xffff;
    if (!(bank <= 0x3f || (bank >= 0x80 && bank <= 0xbf))) return 0;
    return off >= 0x6000 && off < 0x8000;
}
uint8_t snes_cx4_read(uint32_t at) { return cx4_read8((uint16_t)((at & 0xffff) - 0x6000)); }
void snes_cx4_write(uint32_t at, uint8_t v) { cx4_write((uint16_t)((at & 0xffff) - 0x6000), v); }
