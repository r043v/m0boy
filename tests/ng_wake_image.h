#include <stdint.h>
#include <string.h>

static void ng_wake_image(uint8_t *p)
{
    static const uint8_t handler[] = {
        0x33, 0xfc, 0, 6, 0, 0x3c, 0, 0x0c, /* acknowledge raster and VBlank */
        0x4e, 0x73                           /* RTE */
    };
    p[1] = 0x10; p[2] = 0xff;
    p[6] = 1;
    p[0x66] = p[0x6a] = 1;
    p[0x67] = p[0x6b] = 0x10;
    p[0x100] = 0x60; p[0x101] = 0xfe;
    memcpy(p + 0x110, handler, sizeof handler);
}
