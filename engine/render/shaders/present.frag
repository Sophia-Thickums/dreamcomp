#version 450
// The guest's own framebuffer, decoded to RGBA and uploaded. Whatever put the pixels there, a
// render or a direct write by the title, they arrive here the same way.
//
// When the image is larger than the area it is drawn into -- which is every run with --scale above
// 1 -- each output pixel covers several source pixels, and this averages all of them. Picking one
// and discarding the rest is what a plain nearest-neighbour sampler does, and it throws away the
// entire point of drawing at a higher resolution: supersampling only becomes anti-aliasing at the
// moment the extra samples are averaged. Sparse sampling of a detailed image is also what makes
// fine detail crawl and sparkle while the camera moves.
//
// Magnification is left alone: `taps` falls to 1 and the sampler's own filter decides, so the
// guest's pixels are still shown as pixels unless Presenter::smooth asks otherwise.
layout(set = 0, binding = 0) uniform sampler2D image;

layout(push_constant) uniform Push {
    vec2 scale;
    vec2 offset;
    vec2 texel;  // one source texel in texture coordinates
    vec2 taps;   // source texels covered per output pixel, per axis; 1 when magnifying
    vec2 mode;   // x: 1 keeps the texture's (premultiplied) alpha -- an overlay layer (dreamcomp)
} push;

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 colour;

// Four per axis is sixteen samples, which covers --scale 4 into any window big enough to be worth
// looking at. Beyond that the extra taps buy less than they cost.
const int kMaxTaps = 4;

// ---- FSR 1 EASU -------------------------------------------------------------------------------
// AMD FidelityFX Super Resolution 1 — the edge-adaptive spatial upsampling pass, ported from
// ffx_fsr1.h (FidelityFX-FSR, (c) 2021 Advanced Micro Devices, Inc., MIT licence) via the GLSL
// form in cktang88/3d-fps (Fsr.js). Active when push.mode.y > 0.5 (Presenter::fsr): a magnified
// picture is rebuilt with the directional filter instead of averaged. The RCAS sharpening pass
// that normally follows EASU is not applied in this single pass.
vec3 fsrFetch(ivec2 p, ivec2 in_size) {
    return texelFetch(image, clamp(p, ivec2(0), in_size - 1), 0).rgb;
}
float fsrLuma(vec3 c) { return c.b * 0.5 + (c.r * 0.5 + c.g); }
void easuSet(inout vec2 dir, inout float len, vec2 pp, bool biS, bool biT, bool biU, bool biV,
             float lA, float lB, float lC, float lD, float lE) {
    float w = 0.0;
    if (biS) w = (1.0 - pp.x) * (1.0 - pp.y);
    if (biT) w = pp.x * (1.0 - pp.y);
    if (biU) w = (1.0 - pp.x) * pp.y;
    if (biV) w = pp.x * pp.y;
    float dc = lD - lC, cb = lC - lB;
    float lenX = max(abs(dc), abs(cb));
    lenX = 1.0 / max(lenX, 1e-8);
    float dirX = lD - lB;
    dir.x += dirX * w;
    lenX = clamp(abs(dirX) * lenX, 0.0, 1.0);
    lenX *= lenX;
    len += lenX * w;
    float ec = lE - lC, ca = lC - lA;
    float lenY = max(abs(ec), abs(ca));
    lenY = 1.0 / max(lenY, 1e-8);
    float dirY = lE - lA;
    dir.y += dirY * w;
    lenY = clamp(abs(dirY) * lenY, 0.0, 1.0);
    lenY *= lenY;
    len += lenY * w;
}
void easuTap(inout vec3 aC, inout float aW, vec2 off, vec2 dir, vec2 len, float lob, float clp,
             vec3 c) {
    vec2 v;
    v.x = off.x * dir.x + off.y * dir.y;
    v.y = off.x * (-dir.y) + off.y * dir.x;
    v *= len;
    float d2 = v.x * v.x + v.y * v.y;
    d2 = min(d2, clp);
    float wB = 2.0 / 5.0 * d2 - 1.0;
    float wA = lob * d2 - 1.0;
    wB *= wB;
    wA *= wA;
    wB = 25.0 / 16.0 * wB - (25.0 / 16.0 - 1.0);
    float w = wB * wA;
    aC += c * w;
    aW += w;
}
vec3 fsrEasu(vec2 v_uv, ivec2 in_size, vec2 taps) {
    vec2 out_size = vec2(in_size) / taps;
    vec2 ip = floor(v_uv * out_size);
    vec2 pp = (ip + 0.5) * taps - 0.5;
    vec2 fp = floor(pp);
    pp -= fp;
    ivec2 f0 = ivec2(fp);
    vec3 bC = fsrFetch(f0 + ivec2(0, -1), in_size), cC = fsrFetch(f0 + ivec2(1, -1), in_size);
    vec3 eC = fsrFetch(f0 + ivec2(-1, 0), in_size), fC = fsrFetch(f0, in_size);
    vec3 gC = fsrFetch(f0 + ivec2(1, 0), in_size), hC = fsrFetch(f0 + ivec2(2, 0), in_size);
    vec3 iC = fsrFetch(f0 + ivec2(-1, 1), in_size), jC = fsrFetch(f0 + ivec2(0, 1), in_size);
    vec3 kC = fsrFetch(f0 + ivec2(1, 1), in_size), lC = fsrFetch(f0 + ivec2(2, 1), in_size);
    vec3 nC = fsrFetch(f0 + ivec2(0, 2), in_size), oC = fsrFetch(f0 + ivec2(1, 2), in_size);
    float bL = fsrLuma(bC), cL = fsrLuma(cC), eL = fsrLuma(eC), fL = fsrLuma(fC), gL = fsrLuma(gC);
    float hL = fsrLuma(hC), iL = fsrLuma(iC), jL = fsrLuma(jC), kL = fsrLuma(kC), lL = fsrLuma(lC);
    float nL = fsrLuma(nC), oL = fsrLuma(oC);
    vec2 dir = vec2(0.0);
    float len = 0.0;
    easuSet(dir, len, pp, true, false, false, false, bL, eL, fL, gL, jL);
    easuSet(dir, len, pp, false, true, false, false, cL, fL, gL, hL, kL);
    easuSet(dir, len, pp, false, false, true, false, fL, iL, jL, kL, nL);
    easuSet(dir, len, pp, false, false, false, true, gL, jL, kL, lL, oL);
    vec2 dir2 = dir * dir;
    float dirR = dir2.x + dir2.y;
    bool zro = dirR < 1.0 / 32768.0;
    dirR = inversesqrt(max(dirR, 1e-12));
    dirR = zro ? 1.0 : dirR;
    dir.x = zro ? 1.0 : dir.x;
    dir *= vec2(dirR);
    len = len * 0.5;
    len *= len;
    float stretch = (dir.x * dir.x + dir.y * dir.y) / max(abs(dir.x), abs(dir.y));
    vec2 len2 = vec2(1.0 + (stretch - 1.0) * len, 1.0 - 0.5 * len);
    float lob = 0.5 + ((1.0 / 4.0 - 0.04) - 0.5) * len;
    float clp = 1.0 / lob;
    vec3 aC = vec3(0.0);
    float aW = 0.0;
    easuTap(aC, aW, vec2(0.0, -1.0) - pp, dir, len2, lob, clp, bC);
    easuTap(aC, aW, vec2(1.0, -1.0) - pp, dir, len2, lob, clp, cC);
    easuTap(aC, aW, vec2(-1.0, 1.0) - pp, dir, len2, lob, clp, iC);
    easuTap(aC, aW, vec2(0.0, 1.0) - pp, dir, len2, lob, clp, jC);
    easuTap(aC, aW, vec2(0.0, 0.0) - pp, dir, len2, lob, clp, fC);
    easuTap(aC, aW, vec2(-1.0, 0.0) - pp, dir, len2, lob, clp, eC);
    easuTap(aC, aW, vec2(1.0, 1.0) - pp, dir, len2, lob, clp, kC);
    easuTap(aC, aW, vec2(2.0, 1.0) - pp, dir, len2, lob, clp, lC);
    easuTap(aC, aW, vec2(2.0, 0.0) - pp, dir, len2, lob, clp, hC);
    easuTap(aC, aW, vec2(1.0, 0.0) - pp, dir, len2, lob, clp, gC);
    easuTap(aC, aW, vec2(1.0, 2.0) - pp, dir, len2, lob, clp, oC);
    easuTap(aC, aW, vec2(0.0, 2.0) - pp, dir, len2, lob, clp, nC);
    vec3 mn = min(min(fC, gC), min(jC, kC));
    vec3 mx = max(max(fC, gC), max(jC, kC));
    return min(mx, max(mn, aC / aW));
}

void main() {
    // The covering triangle reaches past the image once it is letterboxed or pillarboxed: nothing
    // outside the image is drawn, so the bars keep the clear colour (dreamcomp; this used to smear
    // the image's last row and column across them).
    if (any(lessThan(v_uv, vec2(0.0))) || any(greaterThan(v_uv, vec2(1.0))))
        discard;
    if (push.mode.y > 0.5 && push.mode.x < 0.5 && push.taps.x <= 1.0 && push.taps.y <= 1.0) {
        // FSR 1 EASU upscaling (Presenter::fsr) — magnification only; minification keeps averaging.
        colour = vec4(fsrEasu(v_uv, ivec2(textureSize(image, 0)), push.taps), 1.0);
        return;
    }
    // Rounded up, not truncated. A footprint of 2.67 texels wants three taps; taking two leaves a
    // third of it unsampled, which is the aliasing this exists to remove. The small bias keeps a
    // 1:1 image on the single-tap path, where any averaging would only blur it -- without it a
    // footprint of 1.33, which is what --scale 2 produces in a 960x720 window, would round down to
    // one tap and get nothing.
    const ivec2 n = ivec2(clamp(ceil(push.taps - 0.05), vec2(1.0), vec2(float(kMaxTaps))));
    if (n.x == 1 && n.y == 1) {
        const vec4 t = texture(image, v_uv);
        colour = push.mode.x > 0.5 ? t : vec4(t.rgb, 1.0);
        return;
    }
    // Taps are spread one source texel apart and centred on the output pixel, so the footprint is
    // the region that pixel actually covers rather than something offset to one side of it.
    const vec2 first = v_uv - 0.5 * (vec2(n) - 1.0) * push.texel;
    vec4 sum = vec4(0.0);
    for (int y = 0; y < n.y; ++y)
        for (int x = 0; x < n.x; ++x)
            sum += texture(image, first + vec2(float(x), float(y)) * push.texel);
    sum /= float(n.x * n.y);
    colour = push.mode.x > 0.5 ? sum : vec4(sum.rgb, 1.0);
}
