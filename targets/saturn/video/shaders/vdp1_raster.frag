#version 450
#extension GL_GOOGLE_include_directive : require

// One dot of a shape of the enlarged picture (vdp1_raster.vert).  A dot holds what a word of the VDP1's frame buffer does,
// so that the GPU's own blending makes the VDP1's: a colour (bit 15 set) as red, green, blue on 8 bits and an alpha of one
// half; a palette code as its low byte, its high byte, 0 and an alpha of 0.  What is under a half transparent dot counts for
// its alpha, and a shadow takes that much of it away: nothing over a palette code, as on the VDP1.
// MSB ON only raises the alpha of a palette code to 1/255 (blend MAX, colours untouched): a reader of the picture takes it
// for bit 15 of the code, and a dot that is a colour already keeps its own.
layout(std430, binding = 4) readonly buffer Local { uint words[]; } memory;
layout(push_constant) uniform Draw { uint shapes; uint stops; uint view; uint unused; } draw;

layout(location = 0) flat in uvec4 iTexture;
layout(location = 1) flat in uvec4 iShade;
layout(location = 2) flat in ivec4 iUser;
layout(location = 3) flat in ivec2 iSystem;
layout(location = 4) flat in vec4 iFrom;
layout(location = 5) flat in vec4 iAlong;
layout(location = 6) flat in float iSide;
layout(location = 7) in vec2 iPlace;
layout(location = 0) out vec4 oDot;
layout(location = 1) out vec4 oVeil;   // SATURN_MESH=alpha: the dots of mesh shapes; empty under every other one

const int TILE = 1;
#define ONLY_ROWS
#include "vdp1_draw.glsl"

const uint HIGH_SPEED = 4u;   // one column out of two, no end code
float cross2(vec2 a, vec2 b) { return a.x * b.y - a.y * b.x; }

// Where the dot is between the edges, as the VDP1 walks them: rows from a-d to b-c, each from one to the other.
vec2 between(vec2 p)
{
    vec2 h = p - iFrom.xy, e = iFrom.zw, f = iAlong.xy, g = iAlong.zw;
    float k2 = cross2(g, f), k1 = cross2(e, f) + cross2(h, g), k0 = cross2(h, e);
    float root = iSide * sqrt(max(k1 * k1 - 4.0 * k0 * k2, 0.0));
    float v = iSide * k1 >= 0.0 ? -2.0 * k0 / (k1 + root) : (root - k1) / (2.0 * k2);
    v = clamp(v, 0.0, 1.0);
    vec2 way = e + g * v;
    return vec2(dot(h - f * v, way) / max(dot(way, way), 1e-6), v);
}

vec3 parts(uint color) { return vec3(color & 31u, color >> 5 & 31u, color >> 10 & 31u); }

void main()
{
    ivec2 dot_ = ivec2(gl_FragCoord.xy);
    uint ctrl = iTexture.x & 0xffffu, mode = iTexture.x >> 16, palette = iTexture.y & 0xffffu;
    if (any(greaterThan(dot_, iSystem))) discard;
    if ((mode & 0x400u) != 0u) {
        bool inside = all(greaterThanEqual(dot_, iUser.xy)) && all(lessThanEqual(dot_, iUser.zw));
        if (inside == ((mode & 0x200u) != 0u)) discard;
    }
    bool msbOn = (mode & 0x8000u) != 0u;
    bool veil = !msbOn && (draw.view >> 17 & 1u) != 0u && (mode & 0x100u) != 0u && (mode & 3u) != 1u;
    if (!veil && (mode & 0x100u) != 0u && ((dot_.x ^ dot_.y) & 1) != 0) discard;
    oVeil = vec4(0);
    vec2 place = clamp(iSide == 0.0 ? iPlace : between(gl_FragCoord.xy / float(draw.view & 255u)), 0.0, 0.99999);

    uint raw = palette;
    vec3 color = parts(raw);
    if (iTexture.y >> 16 == 0u) {
        uint source = iTexture.z & 0x7ffffu;
        ivec2 size = ivec2(iTexture.w & 0xffffu, iTexture.w >> 16);
        bool highSpeed = (iShade.w & HIGH_SPEED) != 0u, end;
        vec2 at = place * vec2(size);
        ivec2 near = min(ivec2(at), size - 1);
        vec2 along = at - vec2(near);
        if (!highSpeed && (mode & 0x80u) == 0u && uint(near.x) >= memory.words[draw.stops + iShade.z + uint((ctrl & 32u) != 0u ? size.y - 1 - near.y : near.y)]) discard;
        if ((ctrl & 16u) != 0u) { near.x = size.x - 1 - near.x; along.x = 1.0 - along.x; }
        if ((ctrl & 32u) != 0u) { near.y = size.y - 1 - near.y; along.y = 1.0 - along.y; }
        if (highSpeed) near.x = near.x / 2 * 2 + int(iTexture.z >> 31);
        bool opaque = texel(mode, palette, source, uint(size.x), uint(near.x), uint(near.y), raw, end);
        opaque = opaque && (highSpeed || !end);
        color = parts(raw);
        uint format = mode >> 3 & 7u;
        if ((draw.view >> 16 & 1u) != 0u && !highSpeed && (format == 1u || format >= 5u)) {
            // As mixTexels(): only colours mix; holes weigh nothing, and the dot is one when they are most of it.
            vec2 off = along - 0.5;
            ivec2 side = clamp(near + ivec2(sign(off)), ivec2(0), size - 1);
            off = abs(off);
            vec3 sum = vec3(0);
            float whole = 0.0;
            bool codes = false;
            for (int k = 0; k < 4; ++k) {
                bvec2 other = bvec2((k & 1) != 0, (k & 2) != 0);
                ivec2 from = mix(near, side, other);
                vec2 weight = mix(1.0 - off, off, other);
                uint one;
                if (!texel(mode, palette, source, uint(size.x), uint(from.x), uint(from.y), one, end) || end) continue;
                if ((one & 0x8000u) == 0u) { codes = true; break; }
                sum += weight.x * weight.y * parts(one);
                whole += weight.x * weight.y;
            }
            if (!codes) {
                opaque = whole >= 0.5;
                color = sum / max(whole, 0.5);
                raw = 0x8000u;
            }
        }
        if (!opaque) discard;
    }
    if (msbOn) {
        oDot = vec4(0, 0, 0, 1.0 / 255.0);
        return;
    }
    if ((mode & 7u) == 4u) {
        vec3 top = mix(parts(iShade.x), parts(iShade.x >> 16), place.x), low = mix(parts(iShade.y >> 16), parts(iShade.y), place.x);
        color = clamp(color + mix(top, low, place.y) - 16.0, 0.0, 31.0);
    }
    if ((mode & 3u) == 2u) color *= 0.5;
    if ((raw & 0x8000u) != 0u) {
        oDot = vec4(color * 8.0 / 255.0, 128.0 / 255.0);
        if (veil) oVeil = oDot;
        return;
    }
    if ((mode & 7u) == 4u || (mode & 3u) == 2u) {
        uvec3 c = uvec3(color + ((mode & 3u) == 2u ? 0.0 : 0.5));
        raw = c.r | c.g << 5 | c.b << 10;
    }
    oDot = vec4(vec2(raw & 255u, raw >> 8) / 255.0, 0, 0);
    if (veil) oVeil = oDot;
}
