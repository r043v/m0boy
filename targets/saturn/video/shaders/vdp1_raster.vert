#version 450

// The enlarged VDP1 picture drawn by the GPU's own rasteriser: one instance a shape (saturn_vulkan_raster.h).  Only the eyes
// see it: the machine reads its own picture, which vdp1_shapes.comp draws to the dot.
layout(std430, binding = 4) readonly buffer Local { uint words[]; } memory;
// Word offsets of the shapes and of their rows' end codes; SCALE | MARGIN << 8 | FILTER << 16.
layout(push_constant) uniform Draw { uint shapes; uint stops; uint view; uint unused; } draw;

layout(location = 0) flat out uvec4 oTexture;    // words 4 to 7 of the shape
layout(location = 1) flat out uvec4 oShade;      // words 8, 9, then the end codes' place and the flags
layout(location = 2) flat out ivec4 oUser;
layout(location = 3) flat out ivec2 oSystem;
layout(location = 4) flat out vec4 oFrom;        // corner a, then b - a
layout(location = 5) flat out vec4 oAlong;       // d - a, then a - b + c - d
layout(location = 6) flat out float oSide;       // which way round the quad goes; 0: folded, it comes as a mesh
layout(location = 7) out vec2 oPlace;            // in a mesh, or across a line

const uint FOLDED = 1u, LINE = 2u;
const uint CELLS = 8u;

ivec2 pair(uint word) { return ivec2(bitfieldExtract(int(word), 0, 16), int(word) >> 16); }
float cross2(vec2 a, vec2 b) { return a.x * b.y - a.y * b.x; }

// The corner of a dot's square the furthest away along `way`: what the outline of a quad reaches out there.
vec2 support(vec2 way) { return vec2(greaterThan(way, vec2(1e-3))); }

// The VDP1 draws the last row and column of a quad too: it grows from its first dot to the end of its last one.  The
// texture runs over these four corners; what is covered is the outline below.
vec2 grown(vec2 v, vec2 low, vec2 high, vec2 side)
{
    return v + mix(side, (v - low) / max(high - low, vec2(1)), greaterThan(high, low));
}

void main()
{
    uint at = draw.shapes + uint(gl_InstanceIndex) * 16u;
    int scale = int(draw.view & 255u), margin = int(draw.view >> 8 & 255u);
    vec2 p[4];
    for (uint i = 0u; i < 4u; ++i) p[i] = vec2(pair(memory.words[at + i]) + ivec2(margin, 0));
    oTexture = uvec4(memory.words[at + 4u], memory.words[at + 5u], memory.words[at + 6u], memory.words[at + 7u]);
    oShade = uvec4(memory.words[at + 8u], memory.words[at + 9u], memory.words[at + 13u], memory.words[at + 14u]);

    // The same clips as setClips() (vdp1_draw.glsl).
    ivec2 systemClip = pair(memory.words[at + 10u]);
    ivec4 userClip = ivec4(pair(memory.words[at + 11u]), pair(memory.words[at + 12u]));
    if (margin > 0) {
        bool whole = systemClip.x >= 319;
        if (!whole || userClip.x > 0) userClip.x += margin;
        userClip.z += whole && userClip.z >= systemClip.x ? 2 * margin : margin;
        systemClip.x += whole ? 2 * margin : margin;
    }
    oSystem = systemClip * scale + scale - 1;
    oUser = ivec4(userClip.xy * scale, userClip.zw * scale + scale - 1);

    if ((oShade.w & LINE) != 0u) {               // a band one dot thick
        oShade.y = oShade.x << 16 | oShade.x >> 16;   // the ends' colours: the same on both sides of the band
        vec2 way = p[1] - p[0];
        bool flat_ = abs(way.x) >= abs(way.y);
        vec2 thick = flat_ ? vec2(0, 1) : vec2(1, 0);
        vec2 first = flat_ ? vec2(way.x < 0.0 ? 1 : 0, 0) : vec2(0, way.y < 0.0 ? 1 : 0);
        vec2 last = p[1] + (flat_ ? vec2(1, 0) : vec2(0, 1)) - first;
        p[0] += first;
        p[1] = last;
        p[2] = last + thick;
        p[3] = p[0] + thick;
    }
    vec2 q[4] = vec2[4](p[0], p[1], p[2], p[3]);   // the corners' dots
    if ((oShade.w & LINE) == 0u) {
        vec2 low = min(min(p[0], p[1]), min(p[2], p[3])), high = max(max(p[0], p[1]), max(p[2], p[3]));
        p[0] = grown(p[0], low, high, vec2(0, 0));
        p[1] = grown(p[1], low, high, vec2(1, 0));
        p[2] = grown(p[2], low, high, vec2(1, 1));
        p[3] = grown(p[3], low, high, vec2(0, 1));
        // A slanted quad without thickness still has its dots.
        float across = length(p[1] - p[0]) + length(p[2] - p[3]), down = length(p[3] - p[0]) + length(p[2] - p[1]);
        if ((oShade.w & FOLDED) == 0u && abs(cross2(p[2] - p[0], p[3] - p[1])) < max(across, down)) {
            vec2 way = across > down ? p[1] - p[0] : p[3] - p[0];
            vec2 thick = abs(way.x) >= abs(way.y) ? vec2(0, 1) : vec2(1, 0);
            if (across > down) { p[2] += thick; p[3] += thick; }
            else { p[1] += thick; p[2] += thick; }
        }
    }
    vec2 e = p[1] - p[0], f = p[3] - p[0], g = p[0] - p[1] + p[2] - p[3];
    oFrom = vec4(p[0], e);
    oAlong = vec4(f, g);
    bool mesh = (oShade.w & FOLDED) != 0u;
    oSide = mesh ? 0.0 : cross2(p[2] - p[0], p[3] - p[1]) < 0.0 ? -1.0 : 1.0;

    const vec2 corners[6] = vec2[6](vec2(0, 0), vec2(1, 0), vec2(1, 1), vec2(0, 0), vec2(1, 1), vec2(0, 1));
    vec2 place = corners[gl_VertexIndex % 6];
    if (mesh) {
        uint cell = uint(gl_VertexIndex) / 6u;
        place = (place + vec2(cell % CELLS, cell / CELLS)) / float(CELLS);
    }
    oPlace = place;
    vec2 dot_ = p[0] + e * place.x + f * place.y + g * place.x * place.y;
    // A quad covers the whole square of every dot of its outline, so two quads side by side both cover the edge they
    // share, however each one leans: growing each corner by its place in the quad left slits between slanted quads.  A
    // convex outline swept by a dot's square: three points a corner (the middle one where it turns past a corner of the
    // square), twelve in all, drawn as a fan.  Folded quads come as meshes, and quads without any area keep their own way.
    float area = cross2(q[2] - q[0], q[3] - q[1]);
    if (!mesh && (oShade.w & LINE) == 0u && area != 0.0) {
        uint triangle = uint(gl_VertexIndex) / 3u, corner = uint(gl_VertexIndex) % 3u;
        uint point = corner == 0u ? 0u : triangle + corner;
        uint k = point / 3u;
        float side = area < 0.0 ? -1.0 : 1.0;
        vec2 before = q[k] - q[(k + 3u) & 3u], after = q[(k + 1u) & 3u] - q[k];
        if (before == vec2(0)) before = q[k] - q[(k + 2u) & 3u];   // two corners on one dot: a triangle
        if (after == vec2(0)) after = q[(k + 2u) & 3u] - q[k];
        before = normalize(vec2(before.y, -before.x) * side);
        after = normalize(vec2(after.y, -after.x) * side);
        uint which = point % 3u;
        dot_ = q[k] + support(which == 0u ? before : which == 2u ? after : before + after);
    } else if (!mesh && gl_VertexIndex >= 6) dot_ = p[0];   // lines and flat quads are two triangles: the rest is empty
    gl_Position = vec4(dot_ / vec2(256, 128) - 1.0, 0, 1);
}
