#version 450
// The picture buffer into the window, with the scaling and filters of targets/consoles/pc/pc_frontend.c: a filter
// makes each pixel a 3 x 3 cell, then the whole is sampled to the nearest.
layout(set = 0, binding = 0, std430) readonly buffer Picture { uint pixel[]; };
layout(push_constant) uniform Place {
    uint width, height, filtering;
    int x, y, w, h;
    uint bgr555;
};
layout(location = 0) out vec4 colour;

uint shade(uint c, uint percent)
{
    const uvec3 v = uvec3((c >> 16) & 255u, (c >> 8) & 255u, c & 255u) * percent / 100u;
    return v.r << 16 | v.g << 8 | v.b;
}

void main()
{
    const ivec2 at = ivec2(gl_FragCoord.xy) - ivec2(x, y);
    const uint factor = filtering == 0u ? 1u : 3u;
    // the centre of the window pixel, in cells
    const uint fx = min(uint((2 * at.x + 1) * int(width * factor)) / uint(2 * w), width * factor - 1u);
    const uint fy = min(uint((2 * at.y + 1) * int(height * factor)) / uint(2 * h), height * factor - 1u);
    const uint px = fx / factor, py = fy / factor;
    uint c = pixel[py * width + px] & 0xffffffu;
    if (bgr555 != 0u) c = ((c & 31u) << 19u) | ((c & 992u) << 6u) | ((c >> 10u & 31u) << 3u);
    if (filtering != 0u) {
        const uint i = fx - px * 3u, j = fy - py * 3u;
        uint body = c, edge = shade(c, 60u);
        if (filtering == 2u) {
            const uint lum = (((c >> 16) & 255u) * 616u + ((c >> 8) & 255u) * 604u + (c & 255u) * 224u) >> 11;
            body = lum >= 176u ? 0x9bbc0fu : lum >= 120u ? 0x8bac0fu : lum >= 64u ? 0x306230u : 0x0f380fu;
            edge = shade(body, 74u);
        }
        c = body;
        if (filtering == 1u || filtering == 2u) c = i == 1u && j == 1u ? body : edge;
        else if (filtering == 5u) c = i == 2u || j == 2u ? 0u : body;
        else if (filtering == 4u) c = j == 1u ? body : shade(body, 55u);
        else if (filtering == 3u) {
            const uint mask = 255u << (16u - 8u * i);
            const uint dim = shade(body, j == 2u ? 11u : 25u);
            const uint full = shade(body, j == 2u ? 45u : 100u);
            c = (full & mask) | (dim & ~mask);
        }
    }
    colour = vec4((c >> 16) & 255u, (c >> 8) & 255u, c & 255u, 255.0) / 255.0;
}
