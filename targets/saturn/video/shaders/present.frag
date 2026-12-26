#version 450

// The picture drawn into the window at its place, from the buffer it was composed in: nearest when enlarged, bilinear when
// shrunk (no dropped rows), or along its edges (SATURN_UPSCALE): each dot then weighs the sixteen pixels around it with a
// kernel that is long and thin on an edge, round elsewhere; it never leaves the range of the four nearest ones, so no halo
// appears.
layout(std430, binding = 0) readonly buffer Frame { uint pixels[]; } frame;
// crt: 1 scan lines, 2 a shadow mask too; lines: the lines of the machine's picture
// size: width | height << 16 of the picture; first: its first word; at, to: its place in the window; filtering: 0, 1, 2, or 3: every dot under the window pixel counts (SATURN_AA)
layout(push_constant) uniform Place { uint size; uint first; ivec2 at; ivec2 to; uint filtering; uint crt; uint lines; } place;
layout(location = 0) out vec4 color_out;

ivec2 size;

vec3 pixelAt(ivec2 at)
{
    at = clamp(at, ivec2(0), size - 1);
    return unpackUnorm4x8(frame.pixels[place.first + uint(at.y * size.x + at.x)]).bgr;
}

float light(vec3 color) { return dot(color, vec3(0.299, 0.587, 0.114)); }

vec3 edges(vec2 at)
{
    ivec2 corner = ivec2(floor(at));
    vec2 along = at - vec2(corner);

    vec3 color[16];
    float level[16];
    for (int i = 0; i < 16; ++i) {
        color[i] = pixelAt(corner + ivec2(i & 3, i >> 2) - 1);
        level[i] = light(color[i]);
    }
    // The slopes around the four nearest pixels, each counted by its nearness: which way the edge runs, and how sure that is.
    float xx = 0.0, yy = 0.0, xy = 0.0;
    for (int i = 0; i < 4; ++i) {
        int k = 5 + (i & 1) + (i >> 1) * 4;
        float weight = ((i & 1) != 0 ? along.x : 1.0 - along.x) * ((i >> 1) != 0 ? along.y : 1.0 - along.y);
        vec2 slope = vec2(level[k + 1] - level[k - 1], level[k + 4] - level[k - 4]);
        xx += weight * slope.x * slope.x;
        yy += weight * slope.y * slope.y;
        xy += weight * slope.x * slope.y;
    }
    float sum = xx + yy, apart = sqrt((xx - yy) * (xx - yy) + 4.0 * xy * xy);
    vec2 across = vec2(1.0, 0.0);
    float sure = 0.0;
    if (sum > 1e-4) {
        sure = apart / sum * smoothstep(0.0005, 0.01, sum);
        vec2 way = xx >= yy ? vec2(xx - yy + apart, 2.0 * xy) : vec2(2.0 * xy, yy - xx + apart);
        if (dot(way, way) > 1e-12) across = normalize(way);
    }
    float narrow = mix(1.0, 1.25, sure), wide = mix(1.0, 0.55, sure);   // the kernel is this much shorter each way

    vec3 total = vec3(0.0), low = min(min(color[5], color[6]), min(color[9], color[10])), high = max(max(color[5], color[6]), max(color[9], color[10]));
    float whole = 0.0;
    for (int i = 0; i < 16; ++i) {
        vec2 away = vec2(ivec2(i & 3, i >> 2) - 1) - along;
        vec2 turned = vec2(dot(away, across) * narrow, dot(away, vec2(-across.y, across.x)) * wide);
        float square = min(dot(turned, turned), 4.0), window = 1.0 - square * 0.25;
        float weight = (1.0 - 0.6 * square + 0.05 * square * square) * window * window;   // 1 at the pixel, slightly negative past 1.4
        total += weight * color[i];
        whole += weight;
    }
    return clamp(total / whole, low, high);
}

void main()
{
    size = ivec2(place.size & 0xffffu, place.size >> 16);
    vec2 at = (gl_FragCoord.xy - vec2(place.at)) * vec2(size) / vec2(place.to);
    vec3 result;
    if (place.filtering == 2u) result = edges(at - 0.5);
    else if (place.filtering == 0u) result = pixelAt(ivec2(floor(at)));
    else if (place.filtering == 3u) {
        vec2 foot = vec2(size) / vec2(place.to);
        ivec2 n = clamp(ivec2(ceil(foot)) * 2, ivec2(2), ivec2(8));   // two samples a dot, so that no dot is stepped over
        vec3 total = vec3(0.0);
        for (int j = 0; j < n.y; ++j)
            for (int i = 0; i < n.x; ++i)
                total += pixelAt(ivec2(floor(at + ((vec2(i, j) + 0.5) / vec2(n) - 0.5) * foot)));
        result = total / float(n.x * n.y);
    }
    else {
        ivec2 corner = ivec2(floor(at - 0.5));
        vec2 along = at - 0.5 - vec2(corner);
        result = mix(mix(pixelAt(corner), pixelAt(corner + ivec2(1, 0)), along.x),
                     mix(pixelAt(corner + ivec2(0, 1)), pixelAt(corner + ivec2(1, 1)), along.x), along.y);
    }
    if (place.crt != 0u) {
        // each line is a beam, bright in its middle and dim between two; the gain gives back most of the light lost
        float beam = sin(3.14159265 * fract(at.y * float(place.lines) / float(size.y)));
        result *= (0.45 + 0.55 * beam * beam) * 1.25;
        if (place.crt > 1u) {   // columns of phosphors, three window pixels wide
            int column = int(gl_FragCoord.x) % 3;
            result *= vec3(column == 0 ? 1.0 : 0.78, column == 1 ? 1.0 : 0.78, column == 2 ? 1.0 : 0.78) * 1.14;
        }
        result = min(result, vec3(1.0));
    }
    color_out = vec4(result, 1.0);
}
