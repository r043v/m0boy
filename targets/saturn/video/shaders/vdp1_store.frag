#version 450
// What the bus wrote in the VDP1's frame buffer, brought into the enlarged picture (large_store(), saturn_vulkan_vdp1.h):
// the dots that changed, or all of them and black margins.
layout(std430, binding = 1) readonly buffer Now { uint words[]; } now;
layout(std430, binding = 3) readonly buffer Before { uint words[]; } before;
layout(push_constant) uniform Draw { uint view; uint before; uint mode; uint now; } draw;
layout(location = 0) out vec4 oDot;
layout(location = 1) out vec4 oVeil;   // what the bus writes covers the mesh dots

void main()
{
    ivec2 at = ivec2(gl_FragCoord.xy) / int(draw.view & 255u) - ivec2(draw.view >> 8 & 255u, 0);
    bool all_ = (draw.mode & 0x20000000u) != 0u;
    uint raw = 0u;
    oVeil = vec4(0);
    if (at.x >= 0) {
        uint word = uint(at.y * 256 + at.x / 2), shift = uint(at.x & 1) * 16u;
        raw = now.words[draw.now + word] >> shift & 0xffffu;
        if (!all_ && raw == (before.words[draw.before + word] >> shift & 0xffffu)) discard;
        raw = (raw & 255u) << 8 | raw >> 8;
    } else if (!all_) discard;
    oDot = (raw & 0x8000u) != 0u ? vec4(vec3(raw & 31u, raw >> 5 & 31u, raw >> 10 & 31u) * 8.0, 128) / 255.0
                                 : vec4(raw & 255u, raw >> 8, 0, 0) / 255.0;
}
