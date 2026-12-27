// The VDP1 rasteriser of one row, shared by vdp1.comp (whole rows, reads the command list itself) and
// vdp1_shapes.comp (tiles, shapes prepared by the runtime).  The includer defines TILE and binds `memory`.
// Same pixels as saturn_vdp.c: tests/saturn_vdp1_gpu_test.c.

// The enlarged picture (saturn_vulkan_vdp1.h) is drawn by the same shaders with SCALE dots per VDP1 dot and per side.
layout(constant_id = 0) const int SCALE = 1;
// Its left and right margins, in VDP1 dots: every x is shifted by MARGIN and a clip that reaches a side of the screen
// lets the margin through.
layout(constant_id = 1) const int MARGIN = 0;
// The enlarged picture again: colours between those of the four nearest texels, instead of square ones.
layout(constant_id = 2) const int FILTER = 0;

int row;
int tile;                 // the first column this invocation owns, TILE columns from there
ivec2 systemClip;
ivec4 userClip;
uint scanline[TILE];
// From the top shape down (vdp1_shapes.comp): the dots a shape above already gave, and those of the current one.
uint covered = 0u, touched = 0u;

ivec2 pair(uint word) { return ivec2(bitfieldExtract(int(word), 0, 16), int(word) >> 16); }

ivec2 place(uint word) { return pair(word) + ivec2(MARGIN, 0); }

void setClips(uint system, uint first, uint last)
{
    systemClip = pair(system);
    userClip = ivec4(pair(first), pair(last));
    if (MARGIN > 0) {
        bool whole = systemClip.x >= 319;   // a narrower clip is not the screen
        if (!whole || userClip.x > 0) userClip.x += MARGIN;
        userClip.z += whole && userClip.z >= systemClip.x ? 2 * MARGIN : MARGIN;
        systemClip.x += whole ? 2 * MARGIN : MARGIN;
    }
    systemClip = systemClip * SCALE + SCALE - 1;
    userClip = ivec4(userClip.xy * SCALE, userClip.zw * SCALE + SCALE - 1);
}

uint readByte(uint address)
{
    return (memory.words[(address & 0x7ffffu) / 4u] >> ((address & 3u) * 8u)) & 255u;
}

uint readWord(uint address)
{
    uint word = memory.words[(address & 0x7ffffu) / 4u] >> ((address & 2u) * 8u);   // always on an even address
    return (word & 255u) << 8 | (word >> 8 & 255u);
}

void plot(int x, int y, uint mode, uint color)
{
    if (y != row || x < tile || x >= tile + TILE || x > systemClip.x || y > systemClip.y) return;
    if ((mode & 0x400u) != 0u) {
        bool inside = x >= userClip.x && y >= userClip.y && x <= userClip.z && y <= userClip.w;
        if (inside == ((mode & 0x200u) != 0u)) return;
    }
    if ((mode & 0x100u) != 0u && ((x ^ y) & 1) != 0) return;
    if ((covered >> uint(x - tile) & 1u) != 0u) return;
    touched |= 1u << uint(x - tile);
    uint pix = color & 0xffffu;
    // MSB ON: bit 15 of the dot already there, the part's colour is not written (saturn_vdp.c v1_plot).
    if ((mode & 0x8000u) != 0u) {
        scanline[x - tile] |= 0x8000u;
        return;
    }
    // PMOD bit 0 = half-background (read the destination), bit 1 = half-foreground.
    // Same 16-bit blend as Saturnus vdp1_common.h PlotPixel.
    if ((mode & 0x0001u) != 0u) {
        uint bg = scanline[x - tile];
        if ((bg & 0x8000u) != 0u) {
            if ((mode & 0x0002u) != 0u)
                pix = ((pix + bg) - ((pix ^ bg) & 0x8421u)) >> 1u;
            else
                pix = ((bg & 0x7bdeu) >> 1u) | (bg & 0x8000u);
        } else if ((mode & 0x0002u) == 0u) {
            pix = bg;
        }
    } else if ((mode & 0x0002u) != 0u) {
        pix = ((pix & 0x7bdeu) >> 1u) | (pix & 0x8000u);
    }
    scanline[x - tile] = pix;
}

bool texel(uint mode, uint palette, uint source, uint width, uint x, uint y, out uint color, out bool endCode)
{
    uint format = (mode >> 3) & 7u;
    uint code;
    if (format <= 1u) {
        code = readByte(source + y * (width >> 1) + (x >> 1));
        code = (code >> ((x & 1u) != 0u ? 0u : 4u)) & 15u;
        color = format == 0u ? (palette & 0xfff0u) | code : readWord((palette << 3) + code * 2u);
    } else if (format <= 4u) {
        code = readByte(source + y * width + x);
        uint mask = (64u << (format - 2u)) - 1u;
        color = (palette & ~mask) | (code & mask);
    } else {
        code = readWord(source + (y * width + x) * 2u);
        color = code;
    }
    endCode = (mode & 128u) == 0u &&
        (format <= 1u ? code == 15u : format <= 4u ? code == 255u : (code & 0xc000u) == 0x4000u);
    return (format <= 4u ? code != 0u : code >= 0x4000u) || (mode & 64u) != 0u;
}

// The colour of a dot between texels: `near` is the texel under it, `along` where the dot is in it (0 to 1, both ways).
// Only colours mix: a palette code stays the one of its texel.  Holes and end codes weigh nothing, and the dot is a hole
// when they are most of it: the outline of a texture gets smooth too.
bool mixTexels(uint mode, uint palette, uint source, uvec2 size, ivec2 near, vec2 along, inout uint color, bool opaque)
{
    uint format = (mode >> 3) & 7u;
    if (format != 1u && format < 5u) return opaque;
    vec2 off = along - 0.5;
    ivec2 far = clamp(near + ivec2(sign(off)), ivec2(0), ivec2(size) - 1);
    off = abs(off);
    vec3 sum = vec3(0);
    float whole = 0.0;
    for (int k = 0; k < 4; ++k) {
        ivec2 at = ivec2((k & 1) != 0 ? far.x : near.x, (k & 2) != 0 ? far.y : near.y);
        float weight = ((k & 1) != 0 ? off.x : 1.0 - off.x) * ((k & 2) != 0 ? off.y : 1.0 - off.y);
        uint one;
        bool end;
        if (!texel(mode, palette, source, size.x, uint(at.x), uint(at.y), one, end) || end) continue;
        if ((one & 0x8000u) == 0u) return opaque;
        sum += weight * vec3(one & 31u, one >> 5 & 31u, one >> 10 & 31u);
        whole += weight;
    }
    if (whole < 0.5) return false;
    uvec3 mixed = uvec3(sum / whole + 0.5);
    color = 0x8000u | mixed.x | mixed.y << 5 | mixed.z << 10;
    return true;
}

// Closed forms of the VDP1 Bresenham walkers of saturn_vdp.c (Saturnus EdgeStepper and DrawLine), checked
// exhaustively against the CPU steppers: one invocation owns one scanline, so a pixel's position is computed
// from its index instead of stepped.
// Minor-axis moves after k paces of an edge stepper (a = |delta| on that axis, m = longer |delta|, e0 = start error).
int edgeCount(int k, int a, int m, int e0)
{
    if (m == 0 || k == 0) return 0;
    uint n = 2u * uint(a) * uint(k);   // unsigned: the longest enlarged edges pass 2^31
    return n <= uint(e0) ? 0 : int((n - uint(e0) + 2u * uint(m) - 1u) / (2u * uint(m)));
}

// Paces taken after i steps of a stepper of length m paced by the longer side (extent) of the quad.
int edgeSteps(int m, int i, int extent)
{
    return extent > 0 ? int((2u * uint(m) * uint(i) + uint(extent)) / (2u * uint(extent))) : 0;
}

ivec2 edgePoint(ivec2 start, ivec2 delta, int k)
{
    int ax = abs(delta.x), ay = abs(delta.y), m = max(ax, ay);
    return start + ivec2((delta.x >= 0 ? 1 : -1) * edgeCount(k, ax, m, m + int(delta.y >= 0) - 1),
                         (delta.y >= 0 ? 1 : -1) * edgeCount(k, ay, m, m + int(delta.x >= 0) - 1));
}

// Sample texel and shade ramps at cell centres when shrinking. When
// expanding, keep both endpoints. Reverse ramps resolve ties in reverse.
// The enlarged picture always samples at cell centres: a texel stays SCALE dots wide.
int ramp(int a, int b, int i, int length)
{
    int delta = abs(b - a), reverse = int(b < a);
    if (delta == 0) return a;
    int offset = length <= delta || SCALE > 1
        ? ((2 * i + 1) * (delta + 1) - reverse) / (2 * length)
        : (2 * i * delta + length - 2 + reverse) / (2 * (length - 1));
    return reverse != 0 ? a - offset : a + offset;
}

// The same ramps walked from step to step without a division: four at a time, `at` is ramp(a, b, i, length).
ivec4 walkAt, walkRest, walkStep, walkRestStep, walkSign, walkSpan;

void walkRamps(ivec4 a, ivec4 b, int i, int length)
{
    ivec4 delta = abs(b - a), reverse = ivec4(lessThan(b, a));
    bvec4 shrink = SCALE > 1 ? bvec4(true) : greaterThanEqual(delta, ivec4(length));
    ivec4 inc = mix(2 * delta, 2 * (delta + 1), shrink);
    walkSpan = mix(ivec4(max(2 * (length - 1), 1)), ivec4(2 * length), shrink);
    ivec4 value = inc * i + mix(length - 2 + reverse, delta + 1 - reverse, shrink);
    bvec4 flat4 = equal(delta, ivec4(0));
    value = mix(value, ivec4(0), flat4);
    ivec4 offset = value / walkSpan;
    walkRest = value - offset * walkSpan;
    walkSign = 1 - 2 * reverse;
    walkAt = a + walkSign * offset;
    walkStep = inc / walkSpan;
    walkRestStep = inc - walkStep * walkSpan;
    walkStep *= walkSign;
}

void walkNext()
{
    walkRest += walkRestStep;
    ivec4 carry = ivec4(greaterThanEqual(walkRest, walkSpan));
    walkRest -= carry * walkSpan;
    walkAt += walkStep + carry * walkSign;
}

uint shadeRamp(uint a, uint b, int i, int length)
{
    uint shade = 0u;
    for (uint k = 0u; k < 15u; k += 5u)
        shade |= uint(ramp(int(a >> k) & 31, int(b >> k) & 31, i, length)) << k;
    return shade;
}

// Colour calculation modes 4, 6 and 7 shade (saturn_vdp.c v1_shaded).
bool shaded(uint mode) { return (mode & 4u) != 0u && (mode & 3u) != 1u; }

uint shadeColor(uint color, uint shade)
{
    uint result = color & 0x8000u;
    for (uint k = 0u; k < 15u; k += 5u) {
        int value = int((color >> k) & 31u) + int((shade >> k) & 31u) - 16;
        result |= uint(value < 0 ? 0 : value > 31 ? 31 : value) << k;
    }
    return result;
}

// A quad and its rows of texture: row i goes from one edge (a-d) to the other (b-c).
struct Quad { ivec2 a, b, c, d; int lenL, lenR, extent; };
// stop: the column where the second end code of the texture ends the row, -1 when not looked up yet.
struct Row { ivec2 left, right; uint ty, gl, gr; bool swapped; int stop; };

// A corner of the enlarged quad.  The VDP1 draws its last row and column too: the box of the quad grows from its first
// dot to the end of its last one, so neighbours still touch.  `side`: the corner's side when the quad is one dot thin.
int enlarge(int v, int low, int high, int side)
{
    return v * SCALE + (SCALE - 1) * (high > low ? v - low : side) / max(high - low, 1);
}

ivec2 corner(ivec2 v, ivec2 low, ivec2 high, ivec2 side)
{
    return ivec2(enlarge(v.x, low.x, high.x, side.x), enlarge(v.y, low.y, high.y, side.y));
}

Quad quadOf(ivec2 a, ivec2 b, ivec2 c, ivec2 d)
{
    if (SCALE > 1) {
        ivec2 low = min(min(a, b), min(c, d)), high = max(max(a, b), max(c, d));
        a = corner(a, low, high, ivec2(0, 0)); b = corner(b, low, high, ivec2(1, 0));
        c = corner(c, low, high, ivec2(1, 1)); d = corner(d, low, high, ivec2(0, 1));
    }
    int lenL = max(abs(d.x - a.x), abs(d.y - a.y)), lenR = max(abs(c.x - b.x), abs(c.y - b.y));
    return Quad(a, b, c, d, lenL, lenR, max(lenL, lenR));
}

Row makeRow(Quad q, int i, uint ctrl, uint mode, uint height, uvec4 shade)
{
    Row r;
    int sl = edgeSteps(q.lenL, i, q.extent), sr = edgeSteps(q.lenR, i, q.extent);
    r.left = edgePoint(q.a, q.d - q.a, sl);
    r.right = edgePoint(q.b, q.c - q.b, sr);
    r.gl = r.gr = 0u;
    if (shaded(mode)) {
        r.gl = shadeRamp(shade.x, shade.w, sl, q.lenL + 1);
        r.gr = shadeRamp(shade.y, shade.z, sr, q.lenR + 1);
    }
    // A horizontal row that starts outside the clip is walked from its other end (saturn_vdp.c v1_quad `swapped`).
    ivec2 clipX = (mode & 0x600u) == 0x400u ? userClip.xz : ivec2(0, systemClip.x);
    r.swapped = (mode & 0x800u) == 0u && r.left.y == r.right.y && (r.left.x < clipX.x || r.left.x > clipX.y);
    if (r.swapped) {
        ivec2 t = r.left; r.left = r.right; r.right = t;
        uint g = r.gl; r.gl = r.gr; r.gr = g;
    }
    int bottom = int(height) - 1;
    bool flipY = (ctrl & 32u) != 0u;
    r.ty = height != 0u ? uint(ramp(flipY ? bottom : 0, flipY ? 0 : bottom, i, q.extent + 1)) : 0u;
    r.stop = -1;
    return r;
}

// Row.stop, found once per row by vdp1_rows.comp: the tiles then start at their own columns.
const int NO_STOP = 0xffff;

int rowStop(Row r, uint ctrl, uint mode, uint palette, uint source, uint width)
{
    if ((mode & 0x80u) != 0u || width == 0u) return NO_STOP;
    int cols = max(abs(r.right.x - r.left.x), abs(r.right.y - r.left.y)) + 1, last = int(width) - 1;
    if ((mode & 0x1000u) != 0u && cols - 1 < last) return NO_STOP;
    bool flipX = ((ctrl & 16u) != 0u) != r.swapped;
    walkRamps(ivec4(flipX ? last : 0), ivec4(flipX ? 0 : last), 0, cols);
    uint ends = 0u, lastX = width;
    for (int j = 0; j < cols; ++j) {
        if (j > 0) walkNext();
        uint tx = uint(walkAt.x), color;
        bool endCode;
        if (tx == lastX) continue;
        lastX = tx;
        texel(mode, palette, source, width, tx, r.ty, color, endCode);
        if (endCode && ++ends == 2u) return min(j, NO_STOP);
    }
    return NO_STOP;
}

#ifndef ONLY_ROWS
// The includer gives rowAt(i): makeRow() on the spot, or what an earlier pass kept of it.
Row rowAt(Quad q, int i, uint ctrl, uint mode, uint height, uvec4 shade);

float cross2(vec2 a, vec2 b) { return a.x * b.y - a.y * b.x; }

// The rows of an enlarged quad that can touch this tile, first and last, without looking at the others: seen from a dot inside
// a convex quad, the rows pass from one side to the other once.  false: the quad is folded or too thin to tell, all may.
bool nearRows(Quad q, inout int first, inout int last)
{
    vec2 a = vec2(q.a), b = vec2(q.b), c = vec2(q.c), d = vec2(q.d);
    vec4 turns = vec4(cross2(b - a, c - b), cross2(c - b, d - c), cross2(d - c, a - d), cross2(a - d, b - a));
    float side = turns.x + turns.y + turns.z + turns.w > 0.0 ? 1.0 : -1.0;
    if (any(lessThan(turns * side, vec4(0.0))) || side * cross2(c - a, d - b) < 4.0 * float(q.extent)) return false;
    // what the quad covers of this row
    float low = 1e9, high = -1e9, y = float(row);
    vec2 from = d;
    for (int k = 0; k < 4; ++k) {
        vec2 to = k == 0 ? a : k == 1 ? b : k == 2 ? c : d;
        float y0 = min(from.y, to.y), y1 = max(from.y, to.y);
        if (y0 <= y + 1.0 && y1 >= y - 1.0) {
            vec2 at = y1 > y0 ? clamp((vec2(y - 1.0, y + 1.0) - from.y) / (to.y - from.y), 0.0, 1.0) : vec2(0.0, 1.0);
            vec2 x = from.x + (to.x - from.x) * at;
            low = min(low, min(x.x, x.y));
            high = max(high, max(x.x, x.y));
        }
        from = to;
    }
    if (high < float(tile) - 2.0 || low > float(tile + TILE) + 1.0) { last = first - 1; return true; }
    vec2 p0 = vec2(clamp(float(tile), low, high), y), p1 = vec2(clamp(float(tile + TILE - 1), low, high), y);
    vec2 downL = (d - a) / float(q.extent), downR = (c - b) / float(q.extent);
    const float NEAR = 2.0;   // half a dot for each rounding, and the anti-gap dot
    int end = last + 1, start = first;
    for (int high2 = end; start < high2;) {
        int middle = (start + high2) / 2;
        vec2 left = a + downL * float(middle), way = b + downR * float(middle) - left;
        if (min(side * cross2(way, p0 - left), side * cross2(way, p1 - left)) > NEAR * length(way)) start = middle + 1;
        else high2 = middle;
    }
    int stop = start;
    for (int high2 = end; stop < high2;) {
        int middle = (stop + high2) / 2;
        vec2 left = a + downL * float(middle), way = b + downR * float(middle) - left;
        if (max(side * cross2(way, p0 - left), side * cross2(way, p1 - left)) < -NEAR * length(way)) high2 = middle;
        else stop = middle + 1;
    }
    first = start;
    last = stop - 1;
    return true;
}

bool uncovered(int x) { return x >= tile && x < tile + TILE && (covered >> uint(x - tile) & 1u) == 0u; }

void quad(ivec2 a, ivec2 b, ivec2 c, ivec2 d, uint ctrl, uint mode, uint palette,
          uint source, uvec2 size, bool textured, uvec4 shade, uint eos)
{
    if (textured && (size.x == 0u || size.y == 0u)) return;
    Quad q = quadOf(a, b, c, d);
    a = q.a; b = q.b; c = q.c; d = q.d;
    if (row < min(min(a.y, b.y), min(c.y, d.y)) ||
        row > max(max(a.y, b.y), max(c.y, d.y)) || row > systemClip.y) return;
    bool gouraud = shaded(mode);
    uint height = textured ? size.y : 0u;
    int rows = q.extent + 1;
    // When both edges move in the same Y direction, the bounds of the
    // interpolated spans are monotone even for a slanted quadrilateral.
    int direction = d.y >= a.y && c.y >= b.y ? 1 :
                    d.y <= a.y && c.y <= b.y ? -1 : 0;
    int first = 0, lastRow = rows - 1;
    if (nearRows(q, first, lastRow)) direction = 0;
    else if (direction != 0 && (a.y != d.y || b.y != c.y)) {
        int high = rows;
        while (first < high) {
            int middle = first + (high - first) / 2;
            Row r = rowAt(q, middle, ctrl, mode, height, shade);
            if (max((r.left.y - row) * direction, (r.right.y - row) * direction) < 0)
                first = middle + 1;
            else high = middle;
        }
    }

    for (int i = first; i <= lastRow; ++i) {
        Row r = rowAt(q, i, ctrl, mode, height, shade);
        ivec2 left = r.left, right = r.right;
        int lowY = min(left.y, right.y), highY = max(left.y, right.y);
        if ((direction > 0 && lowY > row) || (direction < 0 && highY < row)) break;
        if (row < lowY || row > highY) continue;
        uint gl = r.gl, gr = r.gr, ty = r.ty;
        ivec2 delta = right - left;
        int span = max(abs(delta.x), abs(delta.y));
        int cols = span + 1;
        // DrawLine: a Bresenham row, whose diagonal steps also plot the pixel they squeezed past (anti-gap).
        bool majorY = abs(delta.y) > abs(delta.x);
        int xi = delta.x >= 0 ? 1 : -1, yi = delta.y >= 0 ? 1 : -1;
        int einc = 2 * (majorY ? abs(delta.x) : abs(delta.y));
        // A row that goes along X only meets this tile between two of its pixels (one more for the anti-gap pixel).
        int lastCol = cols - 1, tileCol = 0;
        if (!majorY) {
            tileCol = (xi > 0 ? tile - left.x : left.x - (tile + TILE - 1)) - 1;
            lastCol = min(lastCol, (xi > 0 ? tile + TILE - 1 - left.x : left.x - tile) + 1);
            if (tileCol >= cols || lastCol < 0) continue;
        } else if (max(left.x, right.x) + 1 < tile || min(left.x, right.x) - 1 >= tile + TILE) continue;
        int last = int(size.x) - 1;
        bool flipX = ((ctrl & 16u) != 0u) != r.swapped;
        // End codes before the visible portion of a span can still terminate it.
        bool skipInvisible = !textured || (mode & 0x80u) != 0u || r.stop >= 0;
        if (r.stop >= 0) lastCol = min(lastCol, r.stop - 1);
        int firstCol = 0;
        int enter = (row - left.y) * yi;   // the minor (or major) steps to this row; the anti-gap pixel never runs ahead
        if (skipInvisible && enter > 0) firstCol = majorY ? enter : int(2u * uint(span) * uint(enter - 1) / uint(einc)) + 1;
        if (skipInvisible) firstCol = max(firstCol, tileCol);
        uint ends = 0u, lastX = size.x;
        // High speed shrink (PMOD bit 12), as in saturn_vdp.c v1_quad: one column out of two, no end code stop.
        bool hss = textured && (mode & 0x1000u) != 0u && cols - 1 < last;
        ivec4 from4 = ivec4(flipX ? last : 0, int(gl) & 31, int(gl >> 5) & 31, int(gl >> 10) & 31);
        ivec4 to4 = ivec4(flipX ? 0 : last, int(gr) & 31, int(gr >> 5) & 31, int(gr >> 10) & 31);
        if (hss) { from4.x >>= 1; to4.x >>= 1; }
        walkRamps(from4, to4, firstCol, cols);
        float down = 0.5;   // where this row is in its texel
        if (FILTER != 0 && textured) {
            bool flipY = (ctrl & 32u) != 0u;
            int part = ((2 * i + 1) * int(height) - int(flipY)) % (2 * rows);
            down = float(part) / float(2 * rows);
            if (flipY) down = 1.0 - down;
        }
        // Minor steps taken before this pixel (kj) and including it (kn).
        int span2 = max(2 * span, 1);
        uint before = uint(max(firstCol - 1, 0)) * uint(einc) + uint(max(span - 1, 0));
        int kj = int(before / uint(span2)), kn = kj, rest = int(before - uint(kj) * uint(span2));
        for (int j = firstCol; j <= lastCol; ++j) {
            if (j > firstCol) walkNext();
            kj = kn;
            if (j > 0) { rest += einc; if (rest >= span2) { rest -= span2; ++kn; } }
            bool hasExtra = kn > kj;
            ivec2 point, extra = ivec2(0);
            if (majorY) {
                point = ivec2(left.x + xi * kn, left.y + yi * j);
                int cx = left.x + xi * kj;
                if (yi < 0) extra = ivec2(cx - int(xi < 0), point.y + int(xi < 0));
                else extra = ivec2(cx + int(xi > 0), point.y - int(xi > 0));
            } else {
                point = ivec2(left.x + xi * j, left.y + yi * kn);
                int cy = left.y + yi * kj;
                if (xi < 0) extra = ivec2(point.x + int(yi > 0), cy + int(yi > 0));
                else extra = ivec2(point.x - int(yi < 0), cy - int(yi < 0));
            }
            // The path is monotone in Y: once past this row (and its anti-gap neighbour) nothing more lands here.
            int past = (point.y - row) * yi;
            if (past > 1 || (past == 1 && !hasExtra)) break;
            bool visible = point.y == row || (hasExtra && extra.y == row);
            if (!visible && skipInvisible) continue;
            if (covered != 0u && skipInvisible && !(point.y == row && uncovered(point.x)) &&
                !(hasExtra && extra.y == row && uncovered(extra.x))) continue;
            uint color = palette;
            if (textured) {
                uint tx = hss ? uint(walkAt.x) * 2u + eos : uint(walkAt.x);
                bool endCode;
                bool opaque = texel(mode, palette, source, size.x, tx, ty, color, endCode);
                if (!hss && endCode && tx != lastX && r.stop < 0) ++ends;
                lastX = tx;
                if (ends == 2u) break;
                if (FILTER != 0 && !hss) {
                    float across = float(walkRest.x) / float(walkSpan.x);
                    opaque = mixTexels(mode, palette, source, size, ivec2(tx, ty), vec2(flipX ? 1.0 - across : across, down), color,
                                       opaque && !endCode);
                    if (!opaque) continue;
                } else if (endCode || !opaque) continue;
            }
            if (!visible) continue;
            if (gouraud) color = shadeColor(color, uint(walkAt.y | walkAt.z << 5 | walkAt.w << 10));
            if (hasExtra) plot(extra.x, extra.y, mode, color);
            plot(point.x, point.y, mode, color);
        }
    }
}

// `shade`: the Gouraud colours of the two ends.
void line(ivec2 a, ivec2 b, uint mode, uint color, uvec2 shade)
{
    // Enlarged: the dots of the VDP1's line, each a square.
    int dotRow = row / SCALE, firstDot = tile / SCALE, lastDot = (tile + TILE - 1) / SCALE;
    if (dotRow < min(a.y, b.y) || dotRow > max(a.y, b.y)) return;
    ivec2 d = b - a;
    int n = max(abs(d.x), abs(d.y));
    int from = 0, to = n;
    if (abs(d.x) == n && n != 0) {   // along X: only the pixels of this tile
        from = max(0, d.x > 0 ? firstDot - a.x : a.x - lastDot);
        to = min(n, d.x > 0 ? lastDot - a.x : a.x - firstDot);
    }
    for (int i = from; i <= to; ++i) {
        ivec2 p = n != 0 ? a + d * i / n : a;
        if (p.y != dotRow) continue;
        uint dot_ = shaded(mode) ? shadeColor(color, shadeRamp(shade.x, shade.y, i, n + 1)) : color;
        for (int k = 0; k < SCALE; ++k) plot(p.x * SCALE + k, row, mode, dot_);
    }
}
#endif
